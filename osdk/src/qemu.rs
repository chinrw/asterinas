// SPDX-License-Identifier: MPL-2.0

//! QEMU execution and daemon supervision for a guest.

use std::{
    io::{self, BufRead, BufReader, Write},
    os::unix::net::UnixStream,
    path::{Path, PathBuf},
    process::{self, ExitStatus},
    time::{Duration, Instant},
};

use tempfile::{NamedTempFile, TempPath};

use crate::{
    arch::Arch,
    config::scheme::Qemu,
    daemon::{DaemonSupervisor, SignalGuard},
    error::Errno,
    error_msg, util,
};

/// Bound monitor I/O so supervision can continue when QEMU stops responding.
const MONITOR_POLL_INTERVAL: Duration = Duration::from_millis(100);

/// How long to wait for the monitor to appear or for QEMU to finish teardown.
///
/// QEMU usually creates the socket within tens of milliseconds.
/// Booting several kernels at once can take a second or more.
const MONITOR_TIMEOUT: Duration = Duration::from_secs(10);

pub(crate) enum BootSource {
    Kernel {
        kernel: PathBuf,
        initramfs: Option<PathBuf>,
        cmdline: Option<String>,
    },
    Drive(String),
}

impl BootSource {
    fn configure(self, command: &mut process::Command, args: Vec<String>) {
        match self {
            Self::Kernel {
                kernel,
                initramfs,
                cmdline,
            } => {
                // Explicit inputs must override defaults from QEMU's `-readconfig`.
                command.args(args).arg("-kernel").arg(kernel);
                if let Some(initramfs) = initramfs {
                    command.arg("-initrd").arg(initramfs);
                } else {
                    info!("No initramfs specified");
                }
                if let Some(cmdline) = cmdline {
                    command.arg("-append").arg(cmdline);
                }
            }
            Self::Drive(options) => {
                command.arg("-drive").arg(options).args(args);
            }
        }
    }
}

/// A monitored guest can require one final command before `quit`.
pub(crate) struct ShutdownHook {
    pub arch: Arch,
    pub log: PathBuf,
    pub command_fn: fn(&Path) -> io::Result<Option<String>>,
}

/// Runs QEMU and supervises its daemons until the VM exits.
pub(crate) fn run(
    qemu: &Qemu,
    work_dir: &Path,
    boot: BootSource,
    shutdown: Option<ShutdownHook>,
) -> ExitStatus {
    let signal = SignalGuard::install().unwrap_or_else(|errno| process::exit(errno as _));
    let mut command = util::new_command_checked_exists(&qemu.path);
    command.current_dir(work_dir);
    boot.configure(&mut command, qemu.argv());

    let mut supervisor = DaemonSupervisor::start(&qemu.with_daemons, work_dir, &signal)
        .unwrap_or_else(|errno| process::exit(errno as _));
    let monitor = shutdown.map(|hook| {
        let socket = NamedTempFile::new()
            .unwrap_or_else(|err| {
                error_msg!("cannot create QEMU monitor socket path: {err}");
                supervisor.abort(None, Errno::ExecuteCommand);
            })
            .into_temp_path();
        command
            .arg("-monitor")
            .arg(format!("unix:{},server,nowait", socket.display()));
        (socket, hook)
    });

    info!("Running QEMU: {command:#?}");
    let mut child = match command.spawn() {
        Ok(child) => child,
        Err(err) => {
            error_msg!("failed to start QEMU: {err}");
            // `abort` exits the process without running destructors.
            drop(monitor);
            supervisor.abort(None, Errno::ExecuteCommand);
        }
    };

    let monitor = monitor.map(|(socket, hook)| {
        let stream = connect_to_qemu_monitor(socket, &mut child, &signal)
            .unwrap_or_else(|errno| supervisor.abort(Some(&mut child), errno));
        stream
            .set_read_timeout(Some(MONITOR_POLL_INTERVAL))
            .and_then(|()| stream.set_write_timeout(Some(MONITOR_POLL_INTERVAL)))
            .unwrap_or_else(|err| {
                error_msg!("failed to set QEMU monitor timeout: {err}");
                supervisor.abort(Some(&mut child), Errno::ExecuteCommand);
            });
        Monitor::new(stream, hook)
    });

    wait_for_exit(&mut supervisor, &mut child, monitor)
        .unwrap_or_else(|errno| process::exit(errno as _))
}

fn wait_for_exit(
    supervisor: &mut DaemonSupervisor,
    child: &mut process::Child,
    mut monitor: Option<Monitor>,
) -> Result<ExitStatus, Errno> {
    let status =
        supervisor.wait_for_qemu(child, || monitor.as_mut().map_or(Ok(()), Monitor::poll))?;
    // The supervisor may reap QEMU before the next monitor poll.
    if let Some(monitor) = monitor {
        monitor.check_exit()?;
    }
    Ok(status)
}

struct Monitor {
    reader: BufReader<UnixStream>,
    line: String,
    status_pending: bool,
    state: MonitorState,
}

enum MonitorState {
    Running(ShutdownHook),
    AwaitingConfirmation,
    Exiting(Instant),
}

impl Monitor {
    fn new(stream: UnixStream, hook: ShutdownHook) -> Self {
        Self {
            reader: BufReader::new(stream),
            line: String::new(),
            status_pending: false,
            state: MonitorState::Running(hook),
        }
    }

    fn poll(&mut self) -> Result<(), Errno> {
        if let MonitorState::Exiting(deadline) = self.state {
            if Instant::now() >= deadline {
                error_msg!("QEMU did not exit within {MONITOR_TIMEOUT:?} of monitor teardown");
                return Err(Errno::ExecuteCommand);
            }
            return Ok(());
        }

        if let Err(err) = self.exchange() {
            if is_timeout(&err) || err.kind() == io::ErrorKind::InvalidData {
                error_msg!("QEMU monitor: {err}");
                return Err(Errno::ExecuteCommand);
            }
            self.check_exit()?;
            // QEMU may close the monitor just before it exits.
            info!("lost the QEMU monitor: {err}");
            self.state = MonitorState::Exiting(Instant::now() + MONITOR_TIMEOUT);
        }
        Ok(())
    }

    fn check_exit(&self) -> Result<(), Errno> {
        if matches!(self.state, MonitorState::AwaitingConfirmation) {
            error_msg!("lost confirmation of the final QEMU monitor command");
            return Err(Errno::ExecuteCommand);
        }
        Ok(())
    }

    fn exchange(&mut self) -> io::Result<()> {
        if !self.status_pending {
            self.reader.get_mut().write_all(b"info status\n")?;
            self.status_pending = true;
        }
        // Only an incomplete read can be resumed. A failed write may have
        // left part of a command in the monitor's input buffer.
        let paused = match read_shutdown_status(&mut self.reader, &mut self.line) {
            Err(err) if is_timeout(&err) => return Ok(()),
            result => result?,
        };
        self.status_pending = false;

        if let MonitorState::Running(hook) = &self.state {
            if !paused && !(hook.arch == Arch::RiscV64 && sbi_shutdown_failed(&hook.log)) {
                return Ok(());
            }
            if let Some(command) = (hook.command_fn)(&hook.log)? {
                // HMP processes commands in order. The next status reply confirms
                // completion without charging a slow dump to the exit deadline.
                self.state = MonitorState::AwaitingConfirmation;
                return self.reader.get_mut().write_all(command.as_bytes());
            }
        }

        self.state = MonitorState::Exiting(Instant::now() + MONITOR_TIMEOUT);
        self.reader.get_mut().write_all(b"quit\n")
    }
}

// A failed SBI shutdown leaves the VM running instead of pausing it.
fn sbi_shutdown_failed(path: &Path) -> bool {
    util::qemu_log_lines(path)
        .and_then(|mut lines| lines.next())
        .and_then(|bytes| String::from_utf8(bytes).ok())
        .is_some_and(|line| {
            line.contains("SBI system_reset cannot shut down the underlying machine")
        })
}

// Retain an incomplete response across read timeouts.
fn read_shutdown_status(reader: &mut BufReader<UnixStream>, line: &mut String) -> io::Result<bool> {
    loop {
        if reader.read_line(line)? == 0 {
            return Err(io::ErrorKind::UnexpectedEof.into());
        }
        if line.starts_with("Error:") {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                line.trim_end().to_owned(),
            ));
        }
        let status = line
            .starts_with("VM status:")
            .then(|| line.trim_end() == "VM status: paused (shutdown)");
        line.clear();
        if let Some(paused) = status {
            return Ok(paused);
        }
    }
}

fn is_timeout(err: &io::Error) -> bool {
    matches!(
        err.kind(),
        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut
    )
}

/// Connects to the QEMU monitor socket at `socket_path`.
///
/// QEMU creates the socket while it starts up,
/// so this function keeps retrying until a connection succeeds.
/// If QEMU exits or the socket is still not ready after `MONITOR_TIMEOUT`,
/// it prints which one happened and returns `Errno::ExecuteCommand`.
/// If a termination signal is received while waiting,
/// it returns `Errno::Interrupted` so the caller can clean up.
fn connect_to_qemu_monitor(
    socket_path: TempPath,
    qemu_child: &mut process::Child,
    signal: &SignalGuard,
) -> Result<UnixStream, Errno> {
    let deadline = Instant::now() + MONITOR_TIMEOUT;
    while Instant::now() < deadline {
        if signal.received_signal().is_some() {
            return Err(Errno::Interrupted);
        }
        if let Ok(stream) = UnixStream::connect(&socket_path) {
            return Ok(stream);
        }
        if let Ok(Some(status)) = qemu_child.try_wait() {
            error_msg!("QEMU exited ({status}) before its monitor socket was ready");
            return Err(Errno::ExecuteCommand);
        }
        std::thread::sleep(MONITOR_POLL_INTERVAL);
    }
    error_msg!(
        "QEMU monitor socket {} is not ready after {MONITOR_TIMEOUT:?}",
        socket_path.display()
    );
    Err(Errno::ExecuteCommand)
}
#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn boot_argument_order() {
        let mut direct = process::Command::new("qemu");
        BootSource::Kernel {
            kernel: "guest".into(),
            initramfs: None,
            cmdline: None,
        }
        .configure(&mut direct, vec!["-readconfig".into(), "vm.cfg".into()]);
        assert!(
            direct
                .get_args()
                .eq(["-readconfig", "vm.cfg", "-kernel", "guest"])
        );

        let mut drive = process::Command::new("qemu");
        BootSource::Drive("file=boot.iso".into())
            .configure(&mut drive, vec!["-drive".into(), "file=data".into()]);
        assert!(
            drive
                .get_args()
                .eq(["-drive", "file=boot.iso", "-drive", "file=data"])
        );
    }

    fn coverage_monitor(stream: UnixStream) -> Monitor {
        Monitor::new(
            stream,
            ShutdownHook {
                arch: Arch::RiscV64,
                log: PathBuf::new(),
                command_fn: |_| Ok(Some("memsave 0x100 16 coverage.profraw\n".to_owned())),
            },
        )
    }

    fn pending_save() -> (Monitor, UnixStream) {
        let (stream, mut peer) = UnixStream::pair().unwrap();
        let mut monitor = coverage_monitor(stream);
        peer.write_all(b"VM status: paused (shutdown)\r\n").unwrap();
        monitor.poll().unwrap();
        (monitor, peer)
    }

    #[test]
    fn monitor_teardown_after_quit() {
        use std::io::Read;

        let (mut monitor, mut peer) = pending_save();
        peer.write_all(b"VM status: running\r\n").unwrap();
        monitor.poll().unwrap();
        let expected = b"info status\nmemsave 0x100 16 coverage.profraw\ninfo status\nquit\n";
        let mut commands = vec![0; expected.len()];
        peer.set_read_timeout(Some(Duration::from_secs(1))).unwrap();
        peer.read_exact(&mut commands).unwrap();
        assert_eq!(commands, expected);

        monitor.check_exit().unwrap();

        // A stalled peer can keep its socket open after reading `quit`.
        monitor.poll().unwrap();
        let MonitorState::Exiting(deadline) = &mut monitor.state else {
            panic!("expected an exit deadline after quit");
        };
        *deadline = Instant::now();
        assert!(matches!(monitor.poll(), Err(Errno::ExecuteCommand)));
    }

    #[test]
    fn monitor_disconnect_during_save_fails_the_run() {
        let (mut monitor, peer) = pending_save();
        drop(peer);
        assert_eq!(monitor.poll(), Err(Errno::ExecuteCommand));
    }

    #[test]
    fn qemu_exit_before_save_confirmation_fails_the_run() {
        let (monitor, _peer) = pending_save();
        let signal = SignalGuard::install().unwrap();
        let mut supervisor = DaemonSupervisor::start(&[], Path::new("."), &signal).unwrap();
        let mut child = process::Command::new("sh")
            .args(["-c", "exit 33"])
            .spawn()
            .unwrap();
        // Make the exit visible to the supervisor before it polls the monitor.
        child.wait().unwrap();
        assert_eq!(
            wait_for_exit(&mut supervisor, &mut child, Some(monitor)),
            Err(Errno::ExecuteCommand)
        );
    }

    #[test]
    fn malformed_coverage_record_fails_the_run() {
        let mut log = NamedTempFile::new().unwrap();
        writeln!(log, "#### Coverage: 0x100 16").unwrap();
        writeln!(log, "#### Coverage: 0x100 invalid").unwrap();
        let (stream, mut peer) = UnixStream::pair().unwrap();
        let mut monitor = Monitor::new(
            stream,
            ShutdownHook {
                arch: Arch::X86_64,
                log: log.path().to_owned(),
                command_fn: util::coverage_command,
            },
        );
        peer.write_all(b"VM status: paused (shutdown)\r\n").unwrap();
        assert_eq!(monitor.poll(), Err(Errno::ExecuteCommand));
    }

    #[test]
    fn incomplete_monitor_write_fails_the_run() {
        let (mut stream, mut peer) = UnixStream::pair().unwrap();
        stream.set_nonblocking(true).unwrap();
        // Fill the outgoing buffer before the pending status reply triggers a save.
        while stream.write_all(&[0; 4096]).is_ok() {}
        peer.write_all(b"VM status: paused (shutdown)\r\n").unwrap();
        let mut monitor = coverage_monitor(stream);
        monitor.status_pending = true;
        assert!(matches!(monitor.poll(), Err(Errno::ExecuteCommand)));
    }

    #[test]
    fn report_monitor_command_errors_before_status() {
        let (stream, mut peer) = UnixStream::pair().unwrap();
        let mut reader = BufReader::new(stream);
        peer.write_all(
            b"Error: Could not open 'coverage.profraw'\r\nVM status: paused (shutdown)\r\n",
        )
        .unwrap();
        let err = super::read_shutdown_status(&mut reader, &mut String::new()).unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::InvalidData);
    }

    #[test]
    fn monitor_disconnect_is_not_guest_shutdown() {
        let (stream, mut peer) = UnixStream::pair().unwrap();
        let mut reader = BufReader::new(stream);
        let mut line = String::new();
        peer.write_all(b"VM status: running\r\nVM status: paused (shutdown)\r\n")
            .unwrap();
        assert!(!super::read_shutdown_status(&mut reader, &mut line).unwrap());
        assert!(super::read_shutdown_status(&mut reader, &mut line).unwrap());
        drop(peer);
        assert!(super::read_shutdown_status(&mut reader, &mut line).is_err());
    }
}

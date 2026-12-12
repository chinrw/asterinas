// SPDX-License-Identifier: MPL-2.0

//! Runs QEMU and its managed daemons for the lifetime of a guest.

use std::{
    io::{BufRead, BufReader, Write},
    os::unix::net::UnixStream,
    path::{Path, PathBuf},
    process::{self, ExitStatus},
    time::{Duration, Instant},
};

use tempfile::NamedTempFile;

use crate::{
    arch::Arch,
    config::scheme::Qemu,
    daemon::{DaemonSupervisor, SignalGuard},
    error::Errno,
    error_msg, util,
};

/// Timeout for monitor reads; this is intentionally longer than the daemon
/// supervision poll interval because monitor responses are socket-based.
const MONITOR_POLL_INTERVAL: Duration = Duration::from_millis(100);

/// How long to wait for QEMU to create its monitor socket after it is spawned.
///
/// QEMU usually creates the socket within tens of milliseconds, but it can take
/// a second or more on a busy machine, e.g., when several kernels are being
/// built and booted at the same time.
const MONITOR_CONNECT_TIMEOUT: Duration = Duration::from_secs(10);

pub(crate) enum BootSource {
    Kernel {
        kernel: PathBuf,
        initramfs: Option<PathBuf>,
        cmdline: Option<String>,
    },
    Drive(String),
}

/// Runs the shutdown hook before quitting a paused VM, or after a normal exit.
pub(crate) fn run(
    qemu: &Qemu,
    work_dir: &Path,
    arch: Arch,
    boot: BootSource,
    on_shutdown: impl FnOnce(Option<&mut UnixStream>),
) -> ExitStatus {
    let signal = SignalGuard::install().unwrap_or_else(|errno| process::exit(errno as _));
    let mut command = util::new_command_checked_exists(&qemu.path);
    command.current_dir(work_dir);
    match boot {
        BootSource::Kernel {
            kernel,
            initramfs,
            cmdline,
        } => {
            command.arg("-kernel").arg(kernel);
            if let Some(initramfs) = initramfs {
                command.arg("-initrd").arg(initramfs);
            } else {
                info!("No initramfs specified");
            }
            if let Some(cmdline) = cmdline {
                command.arg("-append").arg(cmdline);
            }
        }
        BootSource::Drive(options) => {
            command.arg("-drive").arg(options);
        }
    }
    command.args(shlex::split(&qemu.args).unwrap_or_else(|| {
        error_msg!("Failed to parse qemu args: {:?}", qemu.args);
        process::exit(Errno::ParseMetadata as _);
    }));

    let mut supervisor = DaemonSupervisor::start(&qemu.with_daemons, work_dir, &signal)
        .unwrap_or_else(|errno| process::exit(errno as _));
    let monitor = if qemu.with_monitor
        && let Some(log) = &qemu.log_file
    {
        let socket = NamedTempFile::new()
            .unwrap_or_else(|err| {
                error_msg!("Cannot create QEMU monitor socket path: {err}");
                supervisor.abort(None, Errno::ExecuteCommand);
            })
            .into_temp_path();
        command
            .arg("-monitor")
            .arg(format!("unix:{},server,nowait", socket.display()));
        Some((socket, work_dir.join(log)))
    } else {
        None
    };

    info!("Running QEMU: {command:#?}");
    let mut child = command.spawn().unwrap_or_else(|err| {
        error_msg!("Failed to start QEMU: {err}");
        supervisor.abort(None, Errno::ExecuteCommand);
    });

    if let Some((socket, log)) = monitor {
        let mut stream = connect_to_qemu_monitor(&socket, &mut child, &signal)
            .unwrap_or_else(|errno| supervisor.abort(Some(&mut child), errno));
        wait_until_guest_kernel_shutdown(
            arch,
            &log,
            &mut stream,
            &mut child,
            &signal,
            &mut supervisor,
        );
        info!("VM is paused (shutdown)");
        on_shutdown(Some(&mut stream));
        let _ = stream.write_all(b"quit\n");
        supervisor.wait_for_qemu(&mut child)
    } else {
        let status = supervisor.wait_for_qemu(&mut child);
        if status.is_ok() {
            on_shutdown(None);
        }
        status
    }
    .unwrap_or_else(|errno| supervisor.abort(Some(&mut child), errno))
}

fn wait_until_guest_kernel_shutdown(
    arch: Arch,
    qemu_log_path: &Path,
    qemu_monitor_stream: &mut UnixStream,
    qemu_child: &mut process::Child,
    signal: &SignalGuard,
    daemon_supervisor: &mut DaemonSupervisor<'_>,
) {
    qemu_monitor_stream
        .set_read_timeout(Some(MONITOR_POLL_INTERVAL))
        .unwrap_or_else(|err| {
            error_msg!("Failed to set read timeout: {:?}", err);
            daemon_supervisor.abort(Some(qemu_child), Errno::ExecuteCommand);
        });
    let mut monitor_reader = BufReader::new(&mut *qemu_monitor_stream);
    let mut line = String::new();

    // Check VM status every 0.1 seconds and break the loop if the VM is stopped or hanging.
    while monitor_reader.get_mut().write_all(b"info status\n").is_ok() {
        if signal.received_signal().is_some() {
            daemon_supervisor.abort(Some(qemu_child), Errno::Interrupted);
        }
        if let Err(errno) = daemon_supervisor.reap_exited_daemons() {
            daemon_supervisor.abort(Some(qemu_child), errno);
        }
        let Ok(qemu_status) = qemu_child.try_wait() else {
            daemon_supervisor.abort(Some(qemu_child), Errno::ExecuteCommand);
        };
        if qemu_status.is_some() {
            break;
        }

        let guest_shutdown = loop {
            line.clear();
            let Ok(bytes_read) = monitor_reader.read_line(&mut line) else {
                break false;
            };
            if bytes_read == 0 {
                break false;
            }
            if line.starts_with("VM status:") {
                break line.trim_end() == "VM status: paused (shutdown)";
            }
        };

        if guest_shutdown {
            break;
        }

        if arch == Arch::RiscV64
            && let Ok(log_file) = std::fs::File::open(qemu_log_path)
        {
            let log = rev_buf_reader::RevBufReader::new(&log_file);
            if log.lines().next().is_some_and(|line| {
                line.as_ref().is_ok_and(|s| {
                    s.contains("SBI system_reset cannot shut down the underlying machine")
                })
            }) {
                break;
            }
        }
        std::thread::sleep(MONITOR_POLL_INTERVAL);
    }
}

/// Connects to the QEMU monitor socket at `socket_path`.
///
/// QEMU creates the socket while it starts up, so this function keeps
/// retrying until a connection succeeds. If QEMU exits or the socket is still
/// not ready after `MONITOR_CONNECT_TIMEOUT`, it prints which one happened and
/// returns `Errno::ExecuteCommand`. If a termination signal is received while
/// waiting, it returns `Errno::Interrupted` so the caller can clean up.
fn connect_to_qemu_monitor(
    socket_path: &Path,
    qemu_child: &mut process::Child,
    signal: &SignalGuard,
) -> Result<UnixStream, Errno> {
    let deadline = Instant::now() + MONITOR_CONNECT_TIMEOUT;
    while Instant::now() < deadline {
        if signal.received_signal().is_some() {
            return Err(Errno::Interrupted);
        }
        if let Ok(stream) = UnixStream::connect(socket_path) {
            return Ok(stream);
        }
        if let Ok(Some(status)) = qemu_child.try_wait() {
            error_msg!("QEMU exited ({status}) before its monitor socket was ready");
            return Err(Errno::ExecuteCommand);
        }
        std::thread::sleep(MONITOR_POLL_INTERVAL);
    }
    error_msg!(
        "QEMU monitor socket {} is not ready after {MONITOR_CONNECT_TIMEOUT:?}",
        socket_path.display()
    );
    Err(Errno::ExecuteCommand)
}

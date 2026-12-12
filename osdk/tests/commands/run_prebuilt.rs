// SPDX-License-Identifier: MPL-2.0

//! Tests the prebuilt kernel command without a Cargo project.

use std::{
    fs,
    os::unix::fs::{PermissionsExt, symlink},
    path::Path,
    time::Duration,
};

use assert_cmd::Command;

use crate::util;

fn script(path: &Path, body: &str) {
    fs::write(path, format!("#!/bin/sh\n{body}\n")).unwrap();
    fs::set_permissions(path, fs::Permissions::from_mode(0o755)).unwrap();
}

fn prebuilt(dir: &Path) -> Command {
    let mut cmd = util::cargo_osdk(["run-prebuilt"]);
    cmd.current_dir(dir)
        .args(["--kernel", "guest kernel"])
        .timeout(Duration::from_secs(15));
    cmd
}

#[test]
fn standalone_kernel() {
    let tmp = tempfile::tempdir().unwrap();
    let dir = tmp.path();
    fs::write(dir.join("guest kernel"), "kernel").unwrap();
    for tool in ["cargo", "rustc", "addr2line"] {
        script(&dir.join(tool), ": > unexpected; exit 1");
    }
    let qemu = dir.join("qemu-system-x86_64");
    script(&qemu, r#"printf '%s\n' "$@"; exit 33"#);

    for args in [
        ["--target-arch", "x86_64"],
        ["--qemu-exe", "qemu-system-x86_64"],
    ] {
        prebuilt(dir)
            .env("PATH", dir)
            .env("OSDK_TARGET_ARCH", "aarch64")
            .args(args)
            .assert()
            .code(33)
            .stdout(format!("-kernel\n{}\n", dir.join("guest kernel").display()));
    }
    prebuilt(dir)
        .env("PATH", dir)
        .env("OSDK_TARGET_ARCH", "x86_64")
        .arg("--qemu-args=-name -kernel")
        .assert()
        .code(33)
        .stdout(format!(
            "-kernel\n{}\n-name\n-kernel\n",
            dir.join("guest kernel").display(),
        ));
    assert!(!dir.join("unexpected").exists());
}

#[test]
fn expand_only_the_selected_run_arguments() {
    let tmp = tempfile::tempdir().unwrap();
    let dir = tmp.path();
    fs::write(dir.join("guest kernel"), "kernel").unwrap();
    script(&dir.join("fake"), r#"shift 2; printf '%s\n' "$@""#);
    fs::write(
        dir.join("OSDK.toml"),
        r#"[qemu]
with_monitor = "unused"
log_file = false
bootdev_append_options = 0
[run.qemu]
args = '-name "$GUEST" $(echo -m $(echo 1G)) $(echo -smp 2)'
"#,
    )
    .unwrap();
    fake_qemu(dir)
        .env("GUEST", "my kernel")
        .assert()
        .success()
        .stdout("-name\nmy kernel\n-m\n1G\n-smp\n2\n");
}

#[test]
fn run_settings_and_boot_inputs() {
    let tmp = tempfile::tempdir().unwrap();
    let dir = tmp.path();
    let config = dir.join("config");
    fs::create_dir(&config).unwrap();
    fs::write(dir.join("guest kernel"), "kernel").unwrap();
    fs::write(dir.join("initial ramdisk"), "initrd").unwrap();
    script(&config.join("fake qemu"), r#"pwd; printf '%s\n' "$@""#);
    fs::write(
        config.join("OSDK.toml"),
        r#"
[boot]
method = "grub-rescue-iso"
initramfs = "missing"
[run.boot]
init_args = ["sh", "-l"]
[grub]
grub_mkrescue = "missing"
[qemu]
path = "fake qemu"
args = "$(touch unexpected)"
with_daemons = [{ path = "missing" }]
[run.qemu]
args = "-m 4G"
with_monitor = true
log_file = "missing"
[test.qemu]
args = "$(touch unexpected)"
[scheme.vm.qemu]
args = "-m 8G"
[scheme.vm.run.qemu]
args = "$(cat args)"
with_daemons = []
"#,
    )
    .unwrap();
    fs::write(config.join("args"), "-m 1G -serial stdio -serial file:log").unwrap();
    let append = "console=ttyS0  console=tty0 init=/bin/sh $HOME";
    prebuilt(dir)
        .args(["--manifest-path", "config/OSDK.toml", "--scheme", "vm"])
        .args(["--initramfs", "initial ramdisk", "--append", append])
        .arg("--qemu-args=-m 2G")
        .assert()
        .success()
        .stdout(format!(
            "{}\n-kernel\n{}\n-initrd\n{}\n-append\n{append}\n-m\n2G\n-serial\nstdio\n-serial\nfile:log\n",
            config.display(),
            dir.join("guest kernel").display(),
            dir.join("initial ramdisk").display(),
        ));
    assert!(!config.join("unexpected").exists());
}

fn fake_qemu(dir: &Path) -> Command {
    let mut cmd = prebuilt(dir);
    cmd.args(["--qemu-exe", "fake"]);
    cmd
}

#[test]
fn invalid_inputs_do_not_start_qemu() {
    let tmp = tempfile::tempdir().unwrap();
    let dir = tmp.path();
    script(&dir.join("fake"), "touch started");
    fake_qemu(dir).assert().code(3);
    fs::write(dir.join("guest kernel"), "kernel").unwrap();
    for (option, code) in [("--initramfs", 3), ("--manifest-path", 3), ("--scheme", 5)] {
        fake_qemu(dir).args([option, "missing"]).assert().code(code);
    }
    prebuilt(dir)
        .args(["--qemu-exe", "missing"])
        .assert()
        .code(12);
    for arg in [
        "-kernel other",
        "-m 1G --initrd hidden",
        "-append=conflict",
        "-daemonize",
    ] {
        fake_qemu(dir)
            .arg(format!("--qemu-args={arg}"))
            .assert()
            .code(5);
    }
    for args in [
        "-append hidden",
        "$(exit 1)",
        "$(exec /bin/false)",
        "$(<missing)",
        "$(exit 7) $(echo -m 1G)",
        "$(/bin/false) $(echo -m 1G)",
    ] {
        fs::write(dir.join("OSDK.toml"), format!("qemu.args = '{args}'")).unwrap();
        fake_qemu(dir).assert().code(5);
    }
    fs::remove_file(dir.join("OSDK.toml")).unwrap();
    fake_qemu(dir)
        .args(["--manifest-path", "/dev/null"])
        .assert()
        .code(3);
    symlink("missing", dir.join("OSDK.toml")).unwrap();
    fake_qemu(dir).assert().code(3);
    assert!(!dir.join("started").exists());
}

#[test]
fn qemu_status_and_cleanup() {
    let tmp = tempfile::tempdir().unwrap();
    let dir = tmp.path();
    fs::write(dir.join("guest kernel"), "kernel").unwrap();
    let qemu = dir.join("fake");
    script(&qemu, "kill -TERM $$");
    fake_qemu(dir).assert().code(143);

    let daemon = dir.join("daemon");
    let with_daemon_fn = || {
        let mut cmd = fake_qemu(dir);
        cmd.arg("--qemu-with-daemon=daemon");
        cmd
    };
    script(&daemon, r#"trap 'touch stopped; exit' TERM; sleep 10"#);
    script(&qemu, "exit 65");
    with_daemon_fn().assert().code(65);
    assert!(dir.join("stopped").exists());
    fs::remove_file(dir.join("stopped")).unwrap();

    script(&qemu, "kill -TERM $PPID; exec sleep 10");
    with_daemon_fn().assert().code(13);
    assert!(dir.join("stopped").exists());

    script(&daemon, "while [ ! -f pid ]; do sleep 0.05; done; exit 1");
    script(&qemu, "echo $$ > pid; exec sleep 10");
    with_daemon_fn().assert().code(6);
    let pid: u32 = fs::read_to_string(dir.join("pid"))
        .unwrap()
        .trim()
        .parse()
        .unwrap();
    assert!(!Path::new("/proc").join(pid.to_string()).exists());
}

#[test]
fn boot_read_only_kernel_without_toolchain() {
    if util::is_tdx_enabled() {
        eprintln!("Skipping direct kernel boot under Intel TDX");
        return;
    }

    let build = tempfile::tempdir().unwrap();
    util::cargo_osdk(["new", "--kernel", "hello"])
        .current_dir(build.path())
        .assert()
        .success();
    let project = build.path().join("hello");
    util::edit_config_files(&project);
    util::cargo_osdk([
        "build",
        "--boot-method",
        "vmm-direct",
        "--target-arch",
        "x86_64",
    ])
    .current_dir(&project)
    .env_remove("CARGO_TARGET_DIR")
    .assert()
    .success();

    // Only the QEMU-ready ELF crosses from the build directory into the VM launch directory.
    fs::write(project.join("src/lib.rs"), r#"compile_error!("rebuilt");"#).unwrap();
    let run = tempfile::tempdir().unwrap();
    let dir = run.path();
    let kernel = dir.join("guest kernel");
    let elf = project.join("target/osdk/hello/hello-osdk-bin.elf");
    fs::copy(&elf, &kernel).unwrap();
    fs::set_permissions(&kernel, fs::Permissions::from_mode(0o444)).unwrap();
    fs::write(
        dir.join("OSDK.toml"),
        r#"[run.qemu]
args = "-machine q35,kernel-irqchip=split -cpu Icelake-Server,+x2apic -m 512M -nographic -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=0x04"
"#,
    )
    .unwrap();
    for program in ["bash", "qemu-system-x86_64"] {
        symlink(which::which(program).unwrap(), dir.join(program)).unwrap();
    }

    let output = prebuilt(dir)
        .env("PATH", dir)
        .arg("--target-arch=x86_64")
        .timeout(Duration::from_secs(120))
        .assert()
        .code(33);
    util::assert_stdout_contains_msg(output.get_output(), "Hello world from guest kernel!");
    assert!(fs::read(&elf).unwrap() == fs::read(&kernel).unwrap());
    assert!(!dir.join("target").exists());
}

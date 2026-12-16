// SPDX-License-Identifier: MPL-2.0

//! Prebuilt kernel command tests outside a Cargo project.

use std::{
    fs,
    os::unix::fs::{self as unix_fs, PermissionsExt},
    path::Path,
};

use assert_cmd::Command;

use crate::util;

const KERNEL: &str = "guest kernel";

fn kernel_dir() -> tempfile::TempDir {
    let tmp = tempfile::tempdir().unwrap();
    fs::write(tmp.path().join(KERNEL), "kernel").unwrap();
    tmp
}

fn script(path: &Path, body: &str) {
    fs::write(path, format!("#!/bin/sh\n{body}\n")).unwrap();
    fs::set_permissions(path, fs::Permissions::from_mode(0o755)).unwrap();
}

fn prebuilt(dir: &Path) -> Command {
    prebuilt_with_timeout(dir, "15s")
}

fn prebuilt_with_timeout(dir: &Path, limit: &str) -> Command {
    // Signal only OSDK. A second TERM sent to the whole process group
    // can interrupt cleanup before OSDK reaps QEMU.
    let mut cmd = Command::new(which::which("timeout").unwrap());
    cmd.current_dir(dir)
        .args([
            "--foreground",
            "--kill-after=5s",
            limit,
            env!("CARGO_BIN_EXE_cargo-osdk"),
        ])
        .args(["osdk", "run-prebuilt", "--kernel", KERNEL]);
    cmd
}

fn record_args(dir: &Path) {
    script(&dir.join("fake"), r#"printf '%s\n' "$@""#);
}

fn with_kernel(dir: &Path, args: &str) -> String {
    format!("{args}-kernel\n{}\n", dir.join(KERNEL).display())
}

#[test]
fn standalone_kernel() {
    let tmp = kernel_dir();
    let dir = tmp.path();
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
            .env("OSDK_TARGET_ARCH", "unsupported")
            .args(args)
            .assert()
            .code(33)
            .stdout(with_kernel(dir, ""));
    }
    prebuilt(dir)
        .env("PATH", dir)
        .env("OSDK_TARGET_ARCH", "x86_64")
        .arg("--qemu-args=-name -kernel")
        .assert()
        .code(33)
        .stdout(with_kernel(dir, "-name\n-kernel\n"));
    prebuilt(dir)
        .env("OSDK_TARGET_ARCH", "unsupported")
        .assert()
        .code(5);
    fs::write(dir.join("OSDK.toml"), "qemu.path = 'qemu-system-x86_64'").unwrap();
    prebuilt(dir)
        .env("PATH", dir)
        .env("OSDK_TARGET_ARCH", "")
        .assert()
        .code(33)
        .stdout(with_kernel(dir, ""));
    assert!(!dir.join("unexpected").exists());
}

#[test]
fn resolve_tools_in_caller_dir_and_run_in_manifest_dir() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    fs::create_dir(dir.join("vm")).unwrap();
    fs::write(dir.join("vm/OSDK.toml"), r#"qemu.args = '-name "$(pwd)"'"#).unwrap();
    script(
        &dir.join("qemu-system-x86_64"),
        r#"pwd; printf '%s\n' "$@""#,
    );
    let mut cmd = prebuilt(dir);
    cmd.env("PATH", ".")
        .args(["--target-arch", "x86_64", "--manifest-path", "vm/OSDK.toml"]);
    cmd.assert().code(12);

    unix_fs::symlink(which::which("bash").unwrap(), dir.join("bash")).unwrap();
    let vm = dir.join("vm");
    cmd.assert().success().stdout(with_kernel(
        dir,
        &format!("{0}\n-name\n{0}\n", vm.display()),
    ));
}

#[test]
fn expand_only_the_selected_run_arguments() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    record_args(dir);
    fs::write(
        dir.join("OSDK.toml"),
        r#"[qemu]
args = "$(touch unexpected)"
[run.qemu]
args = '-m 1G -smp 2 -name "${GUEST:-$(touch fallback; exit 7)}"'
[test.qemu]
args = "$(touch unexpected)"
"#,
    )
    .unwrap();
    fake_qemu(dir)
        .env("GUEST", "my kernel")
        .assert()
        .success()
        .stdout(with_kernel(dir, "-m\n1G\n-smp\n2\n-name\nmy kernel\n"));
    assert!(!dir.join("fallback").exists());
    assert!(!dir.join("unexpected").exists());

    fake_qemu(dir).env_remove("GUEST").assert().code(5);
    assert!(dir.join("fallback").exists());

    // The status is Bash's overall result, not an OSDK policy for every command.
    fs::write(
        dir.join("OSDK.toml"),
        "qemu.args = '$(false) $(echo -m 2G)'",
    )
    .unwrap();
    fake_qemu(dir)
        .assert()
        .success()
        .stdout(with_kernel(dir, "-m\n2G\n"));
}

#[test]
fn expansion_preserves_quoted_values_and_commands() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    record_args(dir);
    for (template, expected) in [
        (r#"-name "guest \"$NAME\"""#, r#"guest "with spaces""#),
        (r#"$(printf '%s' "-name \"my guest\"")"#, "my guest"),
        (r"-name 'guest\\path'", r"guest\path"),
        (r"-name '$NAME\\path'", r"with spaces\path"),
    ] {
        fs::write(
            dir.join("OSDK.toml"),
            format!("qemu.args = '''{template}'''"),
        )
        .unwrap();
        fake_qemu(dir)
            .env("NAME", "with spaces")
            .assert()
            .success()
            .stdout(with_kernel(dir, &format!("-name\n{expected}\n")));
    }
}

#[test]
fn tdx_template_keeps_json_and_line_continuations() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    record_args(dir);
    let template = include_str!("../util/scheme.tdx.template");
    for (manifest, memory) in [
        (template.to_owned(), "8G"),
        (template.replace("-m 8G", "-m $MEM"), "5G"),
    ] {
        fs::write(dir.join("OSDK.toml"), manifest).unwrap();
        let output = fake_qemu(dir)
            .args(["--scheme", "tdx"])
            .env("MEM", "5G")
            .assert()
            .success();
        let stdout = String::from_utf8_lossy(&output.get_output().stdout);
        let words: Vec<_> = stdout.lines().collect();
        assert!(!words.contains(&""));
        assert!(words.windows(2).any(|pair| pair == ["-m", memory]));
        let index = words.iter().position(|word| *word == "-object").unwrap();
        let object: serde_json::Value = serde_json::from_str(words[index + 1]).unwrap();
        assert_eq!(object["qom-type"], "tdx-guest");
        assert_eq!(object["id"], "tdx0");
    }
}

#[test]
fn explicit_initramfs_and_complete_command_line() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    let config = dir.join("config");
    fs::create_dir(&config).unwrap();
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
    let append = "console=ttyS0  rdinit=/benchmark/common/bench_runner.sh fio linux mitigations=off quiet $HOME";
    prebuilt(dir)
        .args(["--manifest-path", "config/OSDK.toml", "--scheme", "vm"])
        .args(["--initramfs", "initial ramdisk", "--append", append])
        .arg("--qemu-args=-m 2G")
        .assert()
        .success()
        .stdout(format!(
            "{}\n-serial\nstdio\n-serial\nfile:log\n-m\n2G\n-kernel\n{}\n-initrd\n{}\n-append\n{append}\n",
            config.display(),
            dir.join(KERNEL).display(),
            dir.join("initial ramdisk").display(),
        ));
    assert!(!config.join("unexpected").exists());
}

#[test]
fn disk_root_without_an_initramfs() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    record_args(dir);
    fs::write(
        dir.join("OSDK.toml"),
        r#"
[boot]
method = "grub-rescue-iso"
initramfs = "unused"
[run.boot]
kcmd_args = ["SHELL=/bin/sh"]
init_args = ["sh", "-l"]
[qemu]
args = "-cpu max -serial stdio"
[run.qemu]
args = "-cpu host -serial file:kernel.log -serial stdio -drive file=root.ext4,snapshot=on"
"#,
    )
    .unwrap();
    let append =
        "root=/dev/vdd rootfstype=ext4 rw rootwait init=/init console=ttyS0,115200 panic=-1";
    let hardware = "-cpu\nhost\n-serial\nfile:kernel.log\n-serial\nstdio\n-drive\nfile=root.ext4,snapshot=on\n";
    fake_qemu(dir)
        .args(["--append", append])
        .assert()
        .success()
        .stdout(format!("{}-append\n{append}\n", with_kernel(dir, hardware)));
    fake_qemu(dir)
        .assert()
        .success()
        .stdout(with_kernel(dir, hardware));
}

fn fake_qemu(dir: &Path) -> Command {
    let mut cmd = prebuilt(dir);
    cmd.args(["--qemu-exe", "fake"]);
    cmd
}

#[test]
fn merge_individual_qemu_options() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    record_args(dir);
    fake_qemu(dir)
        .args(["--qemu-args=-m 2G -smp 2", "--qemu-args=-m 3G"])
        .assert()
        .success()
        .stdout(with_kernel(dir, "-smp\n2\n-m\n3G\n"));

    fs::write(
        dir.join("OSDK.toml"),
        "qemu.args = '-name -kernel -m 1G -smp 1 -serial file:old'",
    )
    .unwrap();
    fake_qemu(dir)
        .arg("--qemu-args=-m 2G -smp 3 -machine 'q35,firmware=a b,,kernel=file'")
        .arg("--qemu-args=-serial file:kernel.log -serial stdio")
        .assert()
        .success()
        .stdout(with_kernel(
            dir,
            "-name\n-kernel\n-m\n2G\n-smp\n3\n-machine\nq35,firmware=a b,,kernel=file\n\
             -serial\nfile:kernel.log\n-serial\nstdio\n",
        ));
}

#[test]
fn preserve_grouped_options_and_values() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    record_args(dir);
    for (group, expected) in [
        (
            "-serial stdio -serial file:log",
            "-serial\nstdio\n-serial\nfile:log\n",
        ),
        (
            "-trace -device -nographic -m 1G",
            "-trace\n-device\n-nographic\n-m\n1G\n",
        ),
        (
            "-no-user-config -name -kernel",
            "-no-user-config\n-name\n-kernel\n",
        ),
        ("-trace -kernel", "-trace\n-kernel\n"),
        ("-hda -kernel", "-hda\n-kernel\n"),
        ("-no-hpet", "-no-hpet\n"),
        ("-future-switch", "-future-switch\n"),
        ("'guest disk.img' -m 2G", "guest disk.img\n-m\n2G\n"),
        (
            "disk.img -readconfig vm.cfg",
            "disk.img\n-readconfig\nvm.cfg\n",
        ),
        (
            "-drive if=none,id=disk -set drive.disk.readonly=on",
            "-drive\nif=none,id=disk\n-set\ndrive.disk.readonly=on\n",
        ),
    ] {
        fake_qemu(dir)
            .arg(format!("--qemu-args={group}"))
            .assert()
            .success()
            .stdout(with_kernel(dir, expected));
    }
    fake_qemu(dir)
        .args([
            "--qemu-args=--m 1G --device a --device b -cdrom -m",
            "--qemu-args=-m 2G",
        ])
        .assert()
        .success()
        .stdout(with_kernel(
            dir,
            "--device\na\n--device\nb\n-cdrom\n-m\n-m\n2G\n",
        ));
}

#[test]
fn keep_independent_drive_settings() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    record_args(dir);
    fs::write(
        dir.join("OSDK.toml"),
        "qemu.args = '-blockdev driver=null-co,node-name=A -set drive.disk.readonly=on'",
    )
    .unwrap();
    fake_qemu(dir)
        .arg("--qemu-args=-blockdev driver=null-co,node-name=B -set drive.disk.cache=writeback")
        .assert()
        .success()
        .stdout(with_kernel(
            dir,
            "-blockdev\ndriver=null-co,node-name=A\n-set\ndrive.disk.readonly=on\n\
             -blockdev\ndriver=null-co,node-name=B\n-set\ndrive.disk.cache=writeback\n",
        ));
}

#[test]
fn reject_incomplete_or_conflicting_qemu_options() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    script(&dir.join("fake"), "touch started");
    let manifest = dir.join("OSDK.toml");
    for option in [
        "-cdrom",
        "-hda",
        "--drive",
        "-device",
        "-chardev",
        "-netdev",
        "disk.img -kernel other",
        "disk.img -daemonize",
        "-L -name -kernel other",
        "-trace -name -kernel other",
        "-L -name -daemonize",
        "-pidfile -name -daemonize",
        "-D -name -kernel other",
        "-no-hpet -daemonize",
        "-no-acpi --initrd other",
        "-machine q35,kernel=other",
        "-M initrd=other",
        "--machine q35,append=quiet",
    ] {
        fake_qemu(dir)
            .arg(format!("--qemu-args={option}"))
            .assert()
            .code(5);
        fs::write(&manifest, format!("qemu.args = '{option}'")).unwrap();
        fake_qemu(dir).assert().code(5);
        fs::remove_file(&manifest).unwrap();
    }
    assert!(!dir.join("started").exists());
}

#[test]
fn invalid_inputs_do_not_start_qemu() {
    let tmp = tempfile::tempdir().unwrap();
    let dir = tmp.path();
    script(&dir.join("fake"), "touch started");
    let missing = fake_qemu(dir).assert().code(3);
    assert!(String::from_utf8_lossy(&missing.get_output().stderr).contains("cannot resolve"));
    fs::write(dir.join(KERNEL), "kernel").unwrap();
    let directory = fake_qemu(dir).args(["--initramfs", "."]).assert().code(3);
    assert!(String::from_utf8_lossy(&directory.get_output().stderr).contains("not a regular file"));
    for (option, code) in [("--initramfs", 3), ("--manifest-path", 3), ("--scheme", 5)] {
        fake_qemu(dir).args([option, "missing"]).assert().code(code);
    }
    prebuilt(dir)
        .args(["--qemu-exe", "missing"])
        .assert()
        .code(12);
    for arg in [
        "-name",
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
    assert!(!dir.join("started").exists());
}

#[test]
fn invalid_manifest_does_not_start_qemu() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    script(&dir.join("fake"), "touch started");
    fs::write(dir.join("invalid-args"), b"-name guest-\xff").unwrap();
    for args in [
        "$(cat invalid-args)",
        "-append hidden",
        "-m 512M -smp $((8 / 0))",
        "-m 2G \\",
        "-m $MEM \\",
        "$(exit 1)",
        "$(set -e; false; echo -m 2G)",
        "$(echo -m 1G) $(exit 7)",
    ] {
        fs::write(dir.join("OSDK.toml"), format!("qemu.args = '{args}'")).unwrap();
        fake_qemu(dir).env("MEM", "2G").assert().code(5);
    }
    // All entry points use the same manifest schema, even for an unused field.
    fs::write(dir.join("OSDK.toml"), "test.qemu.with_monitor = 'invalid'").unwrap();
    fake_qemu(dir).assert().code(5);
    fs::remove_file(dir.join("OSDK.toml")).unwrap();
    fake_qemu(dir)
        .args(["--manifest-path", "/dev/null"])
        .assert()
        .code(3);
    unix_fs::symlink("missing", dir.join("OSDK.toml")).unwrap();
    fake_qemu(dir).assert().code(3);
    assert!(!dir.join("started").exists());
}

#[test]
fn qemu_status_and_cleanup() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    let qemu = dir.join("fake");
    script(&qemu, "kill -TERM $$");
    fake_qemu(dir).assert().code(143);

    let vm = dir.join("vm");
    fs::create_dir(&vm).unwrap();
    fs::write(
        vm.join("OSDK.toml"),
        r#"qemu.with_daemons = [{ path = "unused" }]"#,
    )
    .unwrap();
    let daemon = dir.join("daemon");
    let with_daemon_fn = || {
        let mut cmd = fake_qemu(dir);
        cmd.args([
            "--manifest-path",
            "vm/OSDK.toml",
            "--qemu-with-daemon=daemon",
        ]);
        cmd
    };
    script(&daemon, r#"trap 'touch stopped; exit' TERM; sleep 10"#);
    script(&qemu, "exit 65");
    with_daemon_fn().assert().code(65);
    assert!(vm.join("stopped").exists());
    fs::remove_file(vm.join("stopped")).unwrap();

    script(&qemu, "kill -TERM $PPID; exec sleep 10");
    with_daemon_fn().assert().code(13);
    assert!(vm.join("stopped").exists());

    script(&daemon, "while [ ! -f pid ]; do sleep 0.05; done; exit 1");
    script(&qemu, "echo $$ > pid; exec sleep 10");
    with_daemon_fn().assert().code(6);
    assert_qemu_stopped(&vm);
}

fn assert_qemu_stopped(dir: &Path) {
    let pid: u32 = fs::read_to_string(dir.join("pid"))
        .unwrap()
        .trim()
        .parse()
        .unwrap();
    assert!(!Path::new("/proc").join(pid.to_string()).exists());
}

#[test]
fn timeout_stops_qemu() {
    let tmp = kernel_dir();
    let dir = tmp.path();
    // Do not keep the output pipes open: a leaked child must still be
    // observable when the parent returns, not after the sleep has completed.
    script(
        &dir.join("fake"),
        "trap '' TERM; echo $$ > pid; exec sleep 10 >/dev/null 2>&1",
    );
    prebuilt_with_timeout(dir, "1s")
        .args(["--qemu-exe", "fake"])
        .assert()
        .code(124);
    assert_qemu_stopped(dir);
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
    let kernel = dir.join(KERNEL);
    let elf = project.join("target/osdk/hello/hello-osdk-bin.elf");
    fs::copy(&elf, &kernel).unwrap();
    fs::set_permissions(&kernel, fs::Permissions::from_mode(0o444)).unwrap();
    // The explicit kernel must win over a machine default from a QEMU config.
    fs::write(dir.join("vm.cfg"), "[machine]\nkernel = \"missing\"\n").unwrap();
    fs::write(
        dir.join("OSDK.toml"),
        r#"[run.qemu]
args = "-readconfig vm.cfg -machine q35,kernel-irqchip=split -cpu Icelake-Server,+x2apic -m 512M -nographic -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=0x04"
"#,
    )
    .unwrap();
    let qemu = "qemu-system-x86_64";
    unix_fs::symlink(which::which(qemu).unwrap(), dir.join(qemu)).unwrap();

    let output = prebuilt_with_timeout(dir, "120s")
        .env("PATH", dir)
        .arg("--target-arch=x86_64")
        .assert()
        .code(33);
    util::assert_stdout_contains_msg(output.get_output(), "Hello world from guest kernel!");
    assert!(fs::read(&elf).unwrap() == fs::read(&kernel).unwrap());
    assert!(!dir.join("target").exists());
}

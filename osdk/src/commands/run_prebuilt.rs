// SPDX-License-Identifier: MPL-2.0

use std::{
    env,
    fs::File,
    os::unix::process::ExitStatusExt,
    path::{Path, PathBuf},
    process,
};

use crate::{
    arch::{self, Arch},
    cli::RunPrebuiltArgs,
    config::{manifest::TomlManifest, scheme::KernelSource},
    error::Errno,
    error_msg,
    qemu::{self, BootSource},
    util,
};

pub(crate) fn execute_run_prebuilt_command(args: &RunPrebuiltArgs) {
    let boot = BootSource::Kernel {
        kernel: input_file(&args.kernel),
        initramfs: args.initramfs.as_deref().map(input_file),
        cmdline: args.append.clone(),
    };
    let manifest = TomlManifest::load_standalone(args.manifest_path.as_deref());
    let scheme = manifest.get_scheme(args.scheme.as_ref());
    let work_dir = scheme.work_dir.as_deref().unwrap_or_else(|| Path::new("."));
    let mut settings = scheme
        .run
        .as_ref()
        .and_then(|run| run.qemu.clone())
        .unwrap_or_default();
    settings.apply_args(&args.qemu, work_dir, KernelSource::Prebuilt);
    let qemu = settings.finalize(|| args.target_arch.unwrap_or_else(default_arch));
    let status = qemu::run(&qemu, work_dir, boot, None);
    if let Some(code) = status.code() {
        process::exit(code);
    }
    let signal = status.signal().unwrap();
    error_msg!("QEMU terminated by signal {signal}");
    const SHELL_SIGNAL_BASE: i32 = 128;
    process::exit(SHELL_SIGNAL_BASE + signal);
}

// Standalone boot must not query rustc for the host architecture.
fn default_arch() -> Arch {
    arch::default_arch_with(|| env::consts::ARCH.to_owned())
}

fn input_file(path: &Path) -> PathBuf {
    let path = util::resolve_regular_file(path);
    File::open(&path).unwrap_or_else(|err| {
        error_msg!("cannot read {}: {err}", path.display());
        process::exit(Errno::GetMetadata as _);
    });
    path
}

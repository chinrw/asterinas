// SPDX-License-Identifier: MPL-2.0

use std::{
    fs::File,
    os::unix::process::ExitStatusExt,
    path::{Path, PathBuf},
    process,
};

use crate::{
    cli::RunPrebuiltArgs,
    config::prebuilt,
    error::Errno,
    error_msg,
    qemu::{self, BootSource},
};

pub(crate) fn execute_run_prebuilt_command(args: &RunPrebuiltArgs) {
    let boot = BootSource::Kernel {
        kernel: input_file(&args.kernel),
        initramfs: args.initramfs.as_deref().map(input_file),
        cmdline: args.append.clone(),
    };
    let (qemu, work_dir, arch) = prebuilt::load(args);
    let status = qemu::run(&qemu, &work_dir, arch, boot, |_| {});
    if let Some(code) = status.code() {
        process::exit(code);
    }
    let signal = status.signal().unwrap();
    error_msg!("QEMU terminated by signal {signal}");
    process::exit(128 + signal);
}

fn input_file(path: &Path) -> PathBuf {
    if !path.is_file() {
        error_msg!("Not a regular file: {}", path.display());
        process::exit(Errno::GetMetadata as _);
    }
    File::open(path)
        .and_then(|_| path.canonicalize())
        .unwrap_or_else(|err| {
            error_msg!("Cannot read {}: {err}", path.display());
            process::exit(Errno::GetMetadata as _);
        })
}

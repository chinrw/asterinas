// SPDX-License-Identifier: MPL-2.0

use std::{env, path::Path};

use crate::{
    arch::{self, Arch},
    bundle,
    cli::RunPrebuiltArgs,
    config::{manifest::TomlManifest, scheme::KernelSource},
    qemu::{self, BootSource, EmptyCmdline},
    util,
};

/// Boots a prebuilt kernel file directly with QEMU without loading a Cargo project.
///
/// Reuses the manifest's `run` boot and QEMU settings (ignoring GRUB settings)
/// without creating or reusing a project bundle;
/// use [`super::execute_run_command`] to build and run a Cargo project instead.
/// Interprets QEMU's exit status via [`bundle::check_qemu_exit_status`]
/// and exits OSDK on guest failure, unknown exit status, or launch errors,
/// without inspecting guest logs for panics or coverage.
pub(crate) fn execute_run_prebuilt_command(args: &RunPrebuiltArgs) {
    let kernel = util::resolve_readable_file(&args.kernel);
    let manifest = TomlManifest::load_standalone(args.manifest_path.as_deref());
    // With no arguments, inheriting from an empty manifest still emits
    // `-append "--"` to match `run`. Without a manifest or with
    // `--no-default-boot-args`, omit `-append` to preserve the command line
    // from `-readconfig`.
    let should_inherit_args = manifest.is_some() && !args.no_default_boot_args;
    let manifest = manifest.unwrap_or_default();
    let scheme = manifest.get_scheme(args.scheme.as_ref());
    let work_dir = scheme.work_dir.as_deref().unwrap_or_else(|| Path::new("."));
    let run = scheme.run.clone().unwrap_or_default();
    let mut inputs = run.boot.unwrap_or_default();
    if !should_inherit_args {
        inputs.kcmd_args.clear();
        inputs.init_args.clear();
    }
    if args.no_initramfs {
        inputs.initramfs = None;
    }
    inputs.apply_args(&args.boot, work_dir);
    let inputs = inputs.finalize();
    let empty_cmdline = if should_inherit_args {
        EmptyCmdline::EmitSeparator
    } else {
        EmptyCmdline::OmitAppend
    };
    let boot = BootSource::kernel(kernel, &inputs, empty_cmdline);

    let mut settings = run.qemu.unwrap_or_default();
    settings.apply_args(&args.qemu, work_dir, KernelSource::Prebuilt);
    let qemu = settings.finalize(|| args.target_arch.unwrap_or_else(default_arch));
    bundle::check_qemu_exit_status(qemu::run(&qemu, work_dir, boot, None));
}

// Use the architecture of the OSDK binary so this command works without rustc.
fn default_arch() -> Arch {
    arch::default_arch_with(|| env::consts::ARCH.to_owned())
}

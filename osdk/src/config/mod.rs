// SPDX-License-Identifier: MPL-2.0

//! Resolves project settings and command-line overrides for OSDK.

pub mod manifest;
pub mod scheme;
pub mod unix_args;

#[cfg(test)]
mod test;

use std::{
    env,
    path::{Path, PathBuf},
    process,
};

use linux_bzimage_builder::PayloadEncoding;
use scheme::{
    Action, ActionChoice, ActionScheme, BootMethod, BootProtocol, Build, KernelSource, Scheme,
};

use crate::{
    arch::{self, Arch},
    cli::CommonArgs,
    error::Errno,
    error_msg,
};

/// Both operations select a build configuration, but only a launch needs a VM.
pub(crate) enum Operation {
    Build(ActionChoice),
    Launch(ActionChoice),
}

/// The global configuration for the OSDK actions.
#[derive(Clone, Debug, Deserialize, Eq, PartialEq, Serialize)]
pub struct Config {
    pub work_dir: PathBuf,
    pub target_arch: Arch,
    pub build: Build,
    pub run: Action,
    pub test: Action,
}

impl Config {
    pub(crate) fn new(scheme: &Scheme, common_args: &CommonArgs, operation: Operation) -> Self {
        let (selected, launch) = match operation {
            Operation::Build(action) => (action, false),
            Operation::Launch(action) => (action, true),
        };
        let target_arch = common_args
            .target_arch
            .unwrap_or_else(arch::get_default_arch);
        let build = {
            let mut build = scheme.build.clone().unwrap_or_default().finalize();
            build.apply_common_args(common_args);
            build
        };
        let work_dir = scheme
            .work_dir
            .clone()
            .unwrap_or_else(|| env::current_dir().unwrap());
        // The manifest already applied inheritance. Keep both actions in the
        // bundle format, but only evaluate paths and scripts for the selected one.
        let resolve_action_fn = |action: &Option<ActionScheme>, choice| {
            let mut settings = action.clone().unwrap_or_default();
            if choice != selected {
                return settings.finalize(target_arch);
            }
            apply_boot_args(&mut settings, common_args, &work_dir);
            if launch {
                prepare_qemu(&mut settings, common_args, &work_dir);
            }
            let mut action = settings.finalize(target_arch);
            apply_args_after_finalize(&mut action, common_args);
            action
        };
        Self {
            run: resolve_action_fn(&scheme.run, ActionChoice::Run),
            test: resolve_action_fn(&scheme.test, ActionChoice::Test),
            work_dir,
            target_arch,
            build,
        }
    }
}

fn apply_boot_args(action: &mut ActionScheme, args: &CommonArgs, work_dir: &Path) {
    let resolve_fn = |path: &Path| {
        work_dir.join(path).canonicalize().unwrap_or_else(|err| {
            error_msg!("cannot resolve {}: {err}", path.display());
            process::exit(Errno::GetMetadata as _);
        })
    };
    let boot = action.boot.get_or_insert_default();
    unix_args::apply_kv_array(&mut boot.kcmd_args, &args.kcmd_args, "=", &[]);
    for arg in &args.init_args {
        boot.init_args.extend(arg.split(' ').map(str::to_owned));
    }
    if let Some(path) = &args.initramfs {
        boot.initramfs = Some(path.canonicalize().unwrap_or_else(|err| {
            error_msg!("cannot resolve initramfs {}: {err}", path.display());
            process::exit(Errno::GetMetadata as _);
        }));
    } else if let Some(path) = &boot.initramfs {
        boot.initramfs = Some(resolve_fn(path));
    }
    if let Some(method) = args.boot_method {
        boot.method = Some(method);
    }

    let grub = action.grub.get_or_insert_default();
    if boot.method.unwrap_or_default() != BootMethod::VmmDirect
        && let Some(path) = args.grub_mkrescue.as_ref().or(grub.grub_mkrescue.as_ref())
    {
        grub.grub_mkrescue = Some(resolve_fn(path));
    }
    if let Some(protocol) = args.grub_boot_protocol {
        grub.boot_protocol = Some(protocol);
    }
}

fn prepare_qemu(action: &mut ActionScheme, args: &CommonArgs, work_dir: &Path) {
    let qemu = action.qemu.get_or_insert_default();
    qemu.apply_args(&args.qemu, work_dir, KernelSource::Project);
    if let Some(options) = &args.bootdev_append_options {
        qemu.bootdev_append_options = Some(options.clone());
    }
    if args.coverage && qemu.log_file.is_some() {
        qemu.args.get_or_insert_default().push_str(" --no-shutdown");
        qemu.with_monitor = Some(true);
    }
}

fn apply_args_after_finalize(action: &mut Action, args: &CommonArgs) {
    action.build.apply_common_args(args);
    if action.grub.boot_protocol != BootProtocol::Linux
        && action.build.encoding != PayloadEncoding::Raw
    {
        panic!(
            "The encoding format is not allowed to be specified if the boot protocol is not {:#?}",
            BootProtocol::Linux
        );
    }
    if args.display_grub_menu {
        action.grub.display_grub_menu = true;
    }
}

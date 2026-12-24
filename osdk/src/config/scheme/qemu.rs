// SPDX-License-Identifier: MPL-2.0

//! QEMU configuration, argument expansion, and command-line override merging.
//!
//! This module defines [`QemuScheme`], [`Qemu`], [`KernelSource`], and [`DaemonScheme`],
//! feeding resolved settings to [`crate::qemu::run`] and host daemon specs
//! to [`crate::daemon::DaemonSupervisor`].
//! For an active launch, start from an inherited [`QemuScheme`],
//! call [`QemuScheme::apply_args`] once, and finish with [`QemuScheme::finalize`].
//!
//! `qemu.args` templates are evaluated with Bash under unquoted here-document rules
//! (see bash(1)), so command substitutions run even inside single quotes;
//! use only trusted manifests and skip [`QemuScheme::apply_args`] for builds or unselected actions.
//! Passing `-kernel`, `-initrd`, or `-append` (including as `-machine` / `-M` properties)
//! conflicts with [`crate::qemu::BootSource`] and exits OSDK.

use std::{
    borrow::Cow,
    collections::HashSet,
    path::{Path, PathBuf},
    process,
};

use crate::{
    arch::{Arch, get_default_arch},
    cli::QemuArgs,
    error::Errno,
    error_msg, util,
};

#[derive(Clone, Debug, Default, Deserialize, Eq, PartialEq, Serialize)]
pub struct QemuScheme {
    /// The additional arguments for running QEMU, in the form of raw
    /// command line arguments.
    pub args: Option<String>,
    /// The additional qemu argument after the `-drive` option for the
    /// boot device, in the form of raw command line arguments, comma
    /// included. For example, `",if=virtio,media=disk,index=2"`.
    /// The `format` and the `file` options are not allowed to set.
    ///
    /// This option only works with [`super::BootMethod::GrubQcow2`] and
    /// [`super::BootMethod::GrubRescueIso`].
    ///
    /// This option exist because different firmwares may need
    /// different interface types for the boot drive.
    ///
    /// See <https://www.qemu.org/docs/master/system/invocation.html>
    /// for details about `-drive` option.
    pub bootdev_append_options: Option<String>,
    /// The path of qemu
    pub path: Option<PathBuf>,
    /// Whether to run QEMU as daemon and connect to it in monitor mode.
    pub with_monitor: Option<bool>,
    /// The QEMU output log used for panic translation and coverage collection.
    /// Relative paths are resolved from the OSDK working directory.
    pub log_file: Option<PathBuf>,
    /// Host daemons and their arguments to run for the duration of QEMU.
    pub with_daemons: Option<Vec<DaemonScheme>>,
}

#[derive(Clone, Debug, Deserialize, Eq, PartialEq, Serialize)]
pub struct Qemu {
    pub args: String,
    /// This finalized config has a unorthodox `Option` because
    /// we cannot provide a default value for it. The default
    /// value is determined by the final running routine
    /// [`crate::bundle::Bundle::run`].
    pub bootdev_append_options: Option<String>,
    pub path: PathBuf,
    /// Whether to run QEMU as daemon and connect to it in monitor mode.
    pub with_monitor: bool,
    /// The QEMU output log used for panic translation and coverage collection.
    pub log_file: Option<PathBuf>,
    /// Host daemons and their arguments to run for the duration of QEMU.
    #[serde(default)]
    pub with_daemons: Vec<DaemonScheme>,
}

impl Default for Qemu {
    fn default() -> Self {
        QemuScheme::default().finalize(get_default_arch)
    }
}

/// Launch context selecting preflight path checks and forbidden QEMU flags.
#[derive(Clone, Copy, Eq, PartialEq)]
pub(crate) enum KernelSource {
    /// A Cargo project kernel, checking explicit QEMU and daemon paths before the build starts.
    Project,
    /// A prebuilt kernel file, deferring missing-executable checks to launch
    /// and rejecting `-daemonize` so OSDK can wait for QEMU to exit.
    Prebuilt,
}

impl Qemu {
    /// Splits the finalized QEMU argument string into individual words without running Bash.
    ///
    /// Exits OSDK if `self.args` contains invalid shell quoting.
    pub(crate) fn argv(&self) -> Vec<String> {
        split_args(&self.args)
    }
}

impl QemuScheme {
    /// Resolves executable paths, evaluates `qemu.args`, and merges command-line overrides.
    ///
    /// Pass the manifest directory as `work_dir` (or the caller's directory without a manifest).
    /// Relative paths are asymmetric:
    /// `--qemu-exe` resolves from the caller's directory,
    /// whereas manifest `qemu.path`, manifest daemons, and `--qemu-with-daemon`
    /// resolve from `work_dir` so workspace-relative daemon scripts still resolve
    /// when OSDK is invoked from a member crate directory.
    ///
    /// Evaluates `self.args` in `work_dir` (see the [module docs](self) for shell-expansion
    /// and boot-option rules), while each `--qemu-args` group is merged verbatim as a unit
    /// so options in the same group do not replace each other.
    /// See [`KernelSource`] for `source`-specific path checks and forbidden flags.
    /// Unresolvable paths, invalid or conflicting options, missing `bash`,
    /// or failed expansion exit OSDK.
    pub(crate) fn apply_args(&mut self, args: &QemuArgs, work_dir: &Path, source: KernelSource) {
        let resolve_fn = |path: &Path| {
            // Following symlinks would change `argv[0]` for programs that
            // select their behavior by the name used to invoke them.
            std::path::absolute(path)
                .and_then(|path| {
                    if source == KernelSource::Project {
                        path.metadata()?;
                    }
                    Ok(path)
                })
                .unwrap_or_else(|err| {
                    error_msg!("cannot resolve {}: {err}", path.display());
                    process::exit(Errno::GetMetadata as _);
                })
        };
        self.path = match &args.exe {
            Some(path) => Some(resolve_fn(path)),
            None => self
                .path
                .take()
                .map(|path| resolve_fn(&work_dir.join(path))),
        };
        if !args.daemons.is_empty() {
            self.with_daemons = Some(parse_daemons(&args.daemons));
        }
        if let Some(daemons) = &mut self.with_daemons {
            for daemon in daemons {
                daemon.path = resolve_fn(&work_dir.join(&daemon.path));
            }
        }
        let manifest_args = self
            .args
            .as_deref()
            .map(|args| eval_args(work_dir, args))
            .unwrap_or_default();
        self.args = Some(merge_args(&manifest_args, &args.args, source));
    }

    /// Fills in unset launch settings from `from`.
    ///
    /// An explicit `args` string replaces the parent string,
    /// an empty `with_daemons` list (`Some([])`) clears inherited daemons,
    /// and `bootdev_append_options` is not inherited.
    pub fn inherit(&mut self, from: &Self) {
        if self.args.is_none() {
            self.args.clone_from(&from.args);
        }
        if self.path.is_none() {
            self.path.clone_from(&from.path);
        }
        if self.with_monitor.is_none() {
            self.with_monitor.clone_from(&from.with_monitor);
        }
        if self.log_file.is_none() {
            self.log_file.clone_from(&from.log_file);
        }
        if self.with_daemons.is_none() {
            self.with_daemons.clone_from(&from.with_daemons);
        }
    }

    /// Fills in defaults and returns finalized [`Qemu`] settings.
    ///
    /// Calls `default_arch_fn` only when no QEMU executable path was configured.
    /// Does not expand `args` or resolve relative paths on its own;
    /// see the [module docs](self) for the active-launch sequence.
    pub fn finalize(self, default_arch_fn: impl FnOnce() -> Arch) -> Qemu {
        Qemu {
            args: self.args.unwrap_or_default(),
            bootdev_append_options: self.bootdev_append_options,
            path: self
                .path
                .unwrap_or_else(|| default_arch_fn().system_qemu().into()),
            with_monitor: self.with_monitor.unwrap_or(false),
            log_file: self.log_file,
            with_daemons: self.with_daemons.unwrap_or_default(),
        }
    }
}

/// A foreground host process managed by [`crate::daemon::DaemonSupervisor`] for a QEMU run.
///
/// The executable must stay in the foreground (without forking into the background)
/// and keep its descendants in its process group so shutdown signals reach them.
#[derive(Clone, Debug, Deserialize, Eq, PartialEq, Serialize)]
pub(crate) struct DaemonScheme {
    pub(crate) path: PathBuf,
    #[serde(default)]
    pub(crate) args: Vec<String>,
}

// In `-name -kernel`, the second word is a value, not a boot option.
// This list determines argument boundaries, not which options can be overridden.
const VALUE_OPTIONS: &[&str] = &[
    "-cpu", "-machine", "-m", "-smp", "-serial", "-monitor", "-display", "-name", "-bios",
    "-accel", "-nic", "-hda", "-hdb", "-hdc", "-hdd", "-fda", "-fdb", "-L", "-trace", "-pidfile",
    "-D",
];

// Adding another device or backend must not discard the first one.
const MULTI_VALUE_OPTIONS: &[&str] = &[
    "-object",
    "-drive",
    "-device",
    "-chardev",
    "-netdev",
    "-cdrom",
    "-blockdev",
    "-set",
    "-readconfig",
];

fn merge_args(manifest: &str, groups: &[String], source: KernelSource) -> String {
    let mut options = parse_options(manifest, source);
    // Older manifests escaped the JSON delimiters in `-object '{ \"id\": ... }'`.
    // Decode only that extra layer, never quotes in Bash commands or valid JSON.
    for opt in &mut options {
        if opt.name() == "-object"
            && let Some(value) = &mut opt.value
            && let Some(fields) = value.strip_prefix('{')
            && fields.trim_start().starts_with("\\\"")
        {
            *value = value.replace("\\\"", "\"");
        }
    }
    // A later CLI group can replace both serial ports added by an earlier group.
    // If the manifest itself repeats `-serial`, keep its ports and append new ones.
    let mut seen = HashSet::new();
    let mut repeated = HashSet::new();
    for key in options.iter().filter_map(QemuArg::override_key) {
        if let Some(previous) = seen.replace(key) {
            repeated.insert(previous.into_owned());
        }
    }
    for group in groups {
        let mut extra = parse_options(group, source);
        // The parser can pair a switch with the positional disk that follows it.
        // Replacing `-nographic` in `-nographic root.img` would drop the disk too.
        extra.retain(|opt| {
            opt.value.is_some()
                || !opt.key.starts_with('-')
                || !options.iter().any(|old| old.name() == opt.name())
        });
        // Apply each CLI group as a unit so two serial ports in it never replace each other.
        let replaced: HashSet<_> = extra
            .iter()
            .filter_map(QemuArg::override_key)
            .filter(|key| !repeated.contains(key.as_ref()))
            .collect();
        options.retain(|opt| {
            opt.override_key()
                .is_none_or(|key| !replaced.contains(&key))
        });
        options.extend(extra);
    }

    // The bundle stores a single string. Quote each word so paths containing
    // spaces stay intact when we split the string again at launch.
    let words = options
        .iter()
        .flat_map(|opt| std::iter::once(opt.key.as_str()).chain(opt.value.as_deref()));
    shlex::try_join(words).unwrap_or_else(|err| {
        error_msg!("invalid QEMU arguments: {err}");
        process::exit(Errno::ParseMetadata as _);
    })
}

struct QemuArg {
    key: String,
    value: Option<String>,
}

impl QemuArg {
    fn name(&self) -> &str {
        // Normalize aliases for comparison only. Forward the original spelling to QEMU.
        let key = if self.key.starts_with("--") {
            &self.key[1..]
        } else {
            &self.key
        };
        match key {
            "-M" => "-machine",
            key => key,
        }
    }

    fn override_key(&self) -> Option<Cow<'_, str>> {
        let name = self.name();
        if !name.starts_with('-') || MULTI_VALUE_OPTIONS.contains(&name) {
            return None;
        }
        // QEMU accepts `-fw_cfg [name=]<name>,...`. Keep the prefix in the
        // comparison key so an entry named `-m` cannot replace the memory size.
        if name == "-fw_cfg" {
            let value = self.value.as_deref()?;
            let first = value.split(',').next()?;
            if !first.contains('=') {
                return Some(format!("name={first}").into());
            }
            return value
                .split(',')
                .find(|field| field.starts_with("name="))
                .map(Cow::Borrowed);
        }
        Some(Cow::Borrowed(name))
    }

    fn check(&self, source: KernelSource) {
        let name = self.name().split('=').next().unwrap();
        if matches!(name, "-kernel" | "-initrd" | "-append") {
            error_msg!(
                "QEMU option `{}` conflicts with the kernel arguments",
                self.key
            );
            process::exit(Errno::ParseMetadata as _);
        }
        if name == "-daemonize" && source == KernelSource::Prebuilt {
            error_msg!("QEMU must stay in the foreground");
            process::exit(Errno::ParseMetadata as _);
        }
        if name == "-machine"
            && let Some(machine) = &self.value
        {
            // A doubled comma belongs to the value of the preceding property.
            for property in machine.replace(",,", " ").split(',') {
                if let Some(("kernel" | "append" | "initrd", _)) = property.split_once('=') {
                    error_msg!("conflicting machine property `{property}`");
                    process::exit(Errno::ParseMetadata as _);
                }
            }
        }
    }
}

fn split_args(args: &str) -> Vec<String> {
    shlex::split(args).unwrap_or_else(|| {
        error_msg!("failed to parse QEMU arguments: {args:?}");
        process::exit(Errno::ParseMetadata as _);
    })
}

fn parse_options(args: &str, source: KernelSource) -> Vec<QemuArg> {
    let mut words = split_args(args).into_iter().peekable();
    let mut options = Vec::new();
    while let Some(key) = words.next() {
        let mut option = QemuArg { key, value: None };
        let name = option.name();
        if VALUE_OPTIONS.contains(&name) || MULTI_VALUE_OPTIONS.contains(&name) {
            option.value = Some(words.next().unwrap_or_else(|| {
                error_msg!("missing value for QEMU option `{}`", option.key);
                process::exit(Errno::ParseMetadata as _);
            }));
        } else if name.starts_with('-') {
            option.value = words.next_if(|word| !word.starts_with('-'));
        }
        option.check(source);
        options.push(option);
    }
    options
}

fn parse_daemons(commands: &[String]) -> Vec<DaemonScheme> {
    commands
        .iter()
        .map(|command| {
            let mut parts = shlex::split(command).unwrap_or_else(|| {
                error_msg!("failed to parse QEMU daemon command `{command}`");
                process::exit(Errno::ParseMetadata as _);
            });
            if parts.is_empty() {
                error_msg!("QEMU daemon command cannot be empty");
                process::exit(Errno::ParseMetadata as _);
            }
            DaemonScheme {
                path: PathBuf::from(parts.remove(0)),
                args: parts,
            }
        })
        .collect()
}

fn eval_args(work_dir: &Path, template: &str) -> String {
    let needs_expansion =
        template.contains(['$', '`']) || template.contains("\\\n") || template.contains(r"\\");
    if !needs_expansion {
        return template.to_owned();
    }

    // In an unquoted here-document, even single quotes allow command substitution.
    // They reach shlex intact and group words only after expansion.
    // See bash(1), "Here Documents".
    let mut end = String::from("OSDK_QEMU_ARGS");
    while template.contains(&end) {
        end.push('_');
    }
    // The final dot prevents a trailing backslash from consuming the newline.
    // Save the last substitution's status before mapfile or printf can mask it.
    let script = format!(
        r#"{{ rc=$?; mapfile lines; printf '%s' "${{lines[@]}}"; exit "$rc"; }} <<{end}
{template}.
{end}"#
    );
    let output = util::new_command_checked_exists("bash")
        .current_dir(work_dir)
        .args(["-c", &script])
        .stderr(process::Stdio::inherit())
        .output()
        .unwrap_or_else(|err| {
            error_msg!("cannot evaluate QEMU arguments: {err}");
            process::exit(Errno::ExecuteCommand as _);
        });
    if !output.status.success() {
        error_msg!("failed to evaluate QEMU arguments: {}", output.status);
        process::exit(Errno::ParseMetadata as _);
    }
    let expanded = String::from_utf8(output.stdout).unwrap_or_else(|err| {
        error_msg!("invalid UTF-8 in QEMU arguments: {err}");
        process::exit(Errno::ParseMetadata as _);
    });
    expanded.strip_suffix(".\n").unwrap_or(&expanded).to_owned()
}

#[cfg(test)]
mod tests {
    use super::KernelSource;

    #[test]
    fn recognize_aliases_without_rewriting_argv() {
        let options = super::parse_options(
            "--no-reboot ---daemonize -display none",
            KernelSource::Prebuilt,
        );
        assert_eq!(options[0].name(), "-no-reboot");
        assert_eq!(options[0].key, "--no-reboot");
        assert_eq!(options[1].key, "---daemonize");
    }

    #[test]
    fn replace_one_nic_but_keep_multiple_nics() {
        for (manifest, extra, expected) in [
            ("-nic user", "-nic none", "-nic none"),
            ("-nic user", "-nic tap -nic user", "-nic tap -nic user"),
            (
                "-nic user -nic tap",
                "-nic user",
                "-nic user -nic tap -nic user",
            ),
        ] {
            let args = super::merge_args(manifest, &[extra.into()], KernelSource::Project);
            assert_eq!(args, expected);
        }
    }

    #[test]
    fn replace_single_values_without_regrouping_devices() {
        let manifest = "-net nic -drive file=a -vga std -device x -fw_cfg name=opt/a,string=old";
        let extra = ["-net none -vga none -fw_cfg name=opt/a,string=new -drive file=b".into()];
        for source in [KernelSource::Project, KernelSource::Prebuilt] {
            let args = super::merge_args(manifest, &extra, source);
            assert_eq!(
                super::split_args(&args),
                [
                    "-drive",
                    "file=a",
                    "-device",
                    "x",
                    "-net",
                    "none",
                    "-vga",
                    "none",
                    "-fw_cfg",
                    "name=opt/a,string=new",
                    "-drive",
                    "file=b"
                ]
            );
        }
    }

    #[test]
    fn repeating_a_switch_preserves_a_positional_disk() {
        let args = super::merge_args(
            "-nographic root.img -net nic",
            &["-nographic -net none".into()],
            KernelSource::Project,
        );
        assert_eq!(args, "-nographic root.img -net none");
    }

    #[test]
    fn only_replace_the_named_firmware_entry() {
        for (old, new) in [
            ("name=opt/a", "name=opt/a"),
            ("opt/a", "opt/a"),
            ("opt/a", "name=opt/a"),
            ("name=opt/a", "opt/a"),
        ] {
            let manifest = format!("-fw_cfg {old},string=old -fw_cfg name=opt/b,string=keep");
            let value = format!("{new},string=new");
            let extra = [format!("-fw_cfg {value}")];
            for source in [KernelSource::Project, KernelSource::Prebuilt] {
                let args = super::merge_args(&manifest, &extra, source);
                assert_eq!(
                    super::split_args(&args),
                    ["-fw_cfg", "name=opt/b,string=keep", "-fw_cfg", &value]
                );
            }
        }
    }

    #[test]
    fn fixed_disk_slots_replace_instead_of_appending() {
        for slot in ["-hda", "-hdb", "-hdc", "-hdd", "-fda", "-fdb"] {
            let args = super::merge_args(
                &format!("{slot} old.img -drive file=one.img"),
                &[format!("{slot} -m -drive file=two.img")],
                KernelSource::Project,
            );
            assert_eq!(
                super::split_args(&args),
                [
                    "-drive",
                    "file=one.img",
                    slot,
                    "-m",
                    "-drive",
                    "file=two.img"
                ]
            );
        }
    }

    #[test]
    fn bundle_preserves_quoted_values_and_option_order() {
        let object = r#"{ "qom-type": "tdx-guest", "id": "tdx0", "sept-ve-disable": true, "quote-generation-socket": { "type": "vsock", "cid": "1", "port": "4050" } }"#;
        let args = super::merge_args(
            &format!("-enable-kvm -object '{object}'"),
            &["-drive if=none,id=disk -set drive.disk.readonly=on".into()],
            KernelSource::Project,
        );
        assert_eq!(
            super::split_args(&args),
            [
                "-enable-kvm",
                "-object",
                object,
                "-drive",
                "if=none,id=disk",
                "-set",
                "drive.disk.readonly=on",
            ]
        );
    }
}

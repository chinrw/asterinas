// SPDX-License-Identifier: MPL-2.0

//! A module about QEMU settings and arguments.

use std::{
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
    /// Whether OSDK should use the QEMU monitor to handle guest shutdown.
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
    /// Whether OSDK should use the QEMU monitor to handle guest shutdown.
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

/// The kernel source determines which project services are available.
#[derive(Clone, Copy, Eq, PartialEq)]
pub(crate) enum KernelSource {
    Project,
    Prebuilt,
}

impl Qemu {
    pub(crate) fn argv(&self) -> Vec<String> {
        split_args(&self.args)
    }
}

impl QemuScheme {
    pub(crate) fn apply_args(&mut self, args: &QemuArgs, work_dir: &Path, source: KernelSource) {
        let resolve_fn = |path: &Path| {
            let result = match source {
                KernelSource::Project => path.canonicalize(),
                KernelSource::Prebuilt => std::path::absolute(path),
            };
            result.unwrap_or_else(|err| {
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
        let mut daemon_dir = work_dir;
        if !args.daemons.is_empty() {
            self.with_daemons = Some(parse_daemons(&args.daemons));
            // Project Makefiles pass daemon paths relative to the workspace.
            if source == KernelSource::Prebuilt {
                daemon_dir = Path::new(".");
            }
        }
        if let Some(daemons) = &mut self.with_daemons {
            for daemon in daemons {
                daemon.path = resolve_fn(&daemon_dir.join(&daemon.path));
            }
        }
        let manifest_args = self
            .args
            .as_deref()
            .map(|args| eval_args(work_dir, args))
            .unwrap_or_default();
        self.args = Some(merge_args(&manifest_args, &args.args, source));
    }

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

#[derive(Clone, Debug, Deserialize, Eq, PartialEq, Serialize)]
pub(crate) struct DaemonScheme {
    pub(crate) path: PathBuf,
    #[serde(default)]
    pub(crate) args: Vec<String>,
}

// A fixed drive slot accepts one disk. In contrast, repeated `-drive`
// options describe separate disks and must stay in order.
const OVERRIDABLE: &[&str] = &[
    "-cpu", "-machine", "-m", "-smp", "-serial", "-monitor", "-display", "-name", "-bios",
    "-accel", "-hda", "-hdb", "-hdc", "-hdd", "-fda", "-fdb",
];

// Keep these operands with their options without overriding earlier entries.
// For example, `-cdrom -m` names a file rather than setting the VM's memory.
const APPENDED_WITH_VALUE: &[&str] = &[
    "-L",
    "-trace",
    "-readconfig",
    "-object",
    "-pidfile",
    "-D",
    "-drive",
    "-device",
    "-chardev",
    "-netdev",
    "-cdrom",
];

fn merge_args(manifest: &str, groups: &[String], source: KernelSource) -> String {
    let mut options = parse_options(manifest);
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
    let overrides: HashSet<_> = OVERRIDABLE
        .iter()
        .copied()
        .filter(|key| options.iter().filter(|opt| opt.name() == *key).count() <= 1)
        .collect();

    for group in groups {
        let extra = parse_options(group);
        // A single group can supply both serial ports. Do not remove one
        // while applying its sibling.
        options.retain(|opt| {
            !overrides.contains(opt.name()) || !extra.iter().any(|new| new.name() == opt.name())
        });
        options.extend(extra);
    }

    for option in &options {
        option.check(source);
    }
    // Keep the existing bundle format and quote each argument exactly once.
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
        // QEMU accepts both single and double dashes. Preserve the original
        // spelling in argv, including any unrecognized option.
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

fn parse_options(args: &str) -> Vec<QemuArg> {
    let mut words = split_args(args).into_iter();
    let mut options = Vec::new();
    while let Some(key) = words.next() {
        let mut option = QemuArg { key, value: None };
        let name = option.name();
        if OVERRIDABLE.contains(&name) || APPENDED_WITH_VALUE.contains(&name) {
            option.value = Some(words.next().unwrap_or_else(|| {
                error_msg!("missing value for QEMU option `{}`", option.key);
                process::exit(Errno::ParseMetadata as _);
            }));
        }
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

    // A here-document lets Bash expand the template without consuming the
    // grouping quotes needed by shlex. Save the expansion status before
    // printing the result, otherwise a failed argument generator looks successful.
    let mut end = String::from("OSDK_QEMU_ARGS");
    while template.contains(&end) {
        end.push('_');
    }
    // Separate the template from the heredoc newline. Otherwise Bash would
    // turn a trailing backslash into a line continuation before shlex sees it.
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
        let options = super::parse_options("--no-reboot ---daemonize -display none");
        assert_eq!(options[0].name(), "-no-reboot");
        assert_eq!(options[0].key, "--no-reboot");
        assert_eq!(options[1].key, "---daemonize");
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

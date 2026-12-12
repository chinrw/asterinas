// SPDX-License-Identifier: MPL-2.0

//! Resolves the run-time QEMU settings without inspecting a Cargo project.

use std::{
    collections::HashMap,
    env, fs, io,
    path::{Path, PathBuf},
    process,
};

use clap::ValueEnum;

use super::scheme::{Qemu, QemuScheme};
use crate::{arch::Arch, cli::RunPrebuiltArgs, error::Errno, error_msg, util};

pub(crate) fn load(args: &RunPrebuiltArgs) -> (Qemu, PathBuf, Arch) {
    let arch = args.target_arch.unwrap_or_else(|| {
        let arch = env::var("OSDK_TARGET_ARCH").unwrap_or_else(|_| env::consts::ARCH.to_owned());
        Arch::from_str(&arch, false).unwrap_or_else(|err| {
            error_msg!("Unsupported target architecture: {err}");
            process::exit(Errno::ParseMetadata as _);
        })
    });
    let (manifest, work_dir) = read_manifest(args.manifest_path.as_deref());
    let mut settings = manifest.resolve(args.scheme.as_deref());
    let cwd = env::current_dir().unwrap_or_else(|err| {
        error_msg!("Cannot locate the current directory: {err}");
        process::exit(Errno::GetMetadata as _);
    });
    settings.path = match &args.qemu.exe {
        Some(exe) => Some(cwd.join(exe)),
        None => settings.path.map(|path| work_dir.join(path)),
    };
    let daemon_dir = if args.qemu.daemons.is_empty() {
        &work_dir
    } else {
        settings.with_daemons = Some(super::parse_daemons(&args.qemu.daemons));
        &cwd
    };
    if let Some(daemons) = &mut settings.with_daemons {
        for daemon in daemons {
            daemon.path = daemon_dir.join(&daemon.path);
        }
    }

    if let Some(argv) = &mut settings.args {
        *argv = eval_args(&work_dir, argv);
    }
    let mut qemu = settings.finalize(arch);
    qemu.apply_qemu_args(&args.qemu.args);
    qemu.check_prebuilt_args();
    (qemu, work_dir, arch)
}

// Deserialize only the sections used for running a prebuilt kernel.
#[derive(Default, Deserialize)]
#[serde(default)]
struct Manifest {
    #[serde(flatten)]
    defaults: Settings,
    scheme: HashMap<String, Settings>,
}

#[derive(Default, Deserialize)]
#[serde(default)]
struct Settings {
    qemu: toml::Table,
    run: Run,
}

#[derive(Default, Deserialize)]
#[serde(default)]
struct Run {
    qemu: toml::Table,
}

impl Settings {
    fn run_qemu(self) -> QemuScheme {
        let mut qemu = QemuScheme::default();
        for mut layer in [self.run.qemu, self.qemu] {
            layer.retain(|k, _| matches!(k, "path" | "args" | "with_daemons"));
            let parent = layer.try_into().unwrap_or_else(|err| {
                error_msg!("Invalid QEMU configuration: {err}");
                process::exit(Errno::ParseMetadata as _);
            });
            qemu.inherit(&parent);
        }
        qemu
    }
}

impl Manifest {
    fn resolve(mut self, scheme: Option<&str>) -> QemuScheme {
        let defaults = self.defaults.run_qemu();
        let Some(name) = scheme else {
            return defaults;
        };
        let Some(settings) = self.scheme.remove(name) else {
            error_msg!("Scheme `{name}` not found in OSDK manifest");
            process::exit(Errno::ParseMetadata as _);
        };
        let mut qemu = settings.run_qemu();
        qemu.inherit(&defaults);
        qemu
    }
}

fn read_manifest(path: Option<&Path>) -> (Manifest, PathBuf) {
    let file = path.unwrap_or_else(|| Path::new("OSDK.toml"));
    if path.is_none()
        && file
            .symlink_metadata()
            .is_err_and(|err| err.kind() == io::ErrorKind::NotFound)
    {
        return (Manifest::default(), PathBuf::from("."));
    }
    let file = file.canonicalize().unwrap_or_else(|err| {
        error_msg!("Cannot resolve {}: {err}", file.display());
        process::exit(Errno::GetMetadata as _);
    });
    if !file.is_file() {
        error_msg!("Not a regular file: {}", file.display());
        process::exit(Errno::GetMetadata as _);
    }
    let contents = fs::read_to_string(&file).unwrap_or_else(|err| {
        error_msg!("Cannot read {}: {err}", file.display());
        process::exit(Errno::GetMetadata as _);
    });
    let manifest = toml::from_str(&contents).unwrap_or_else(|err| {
        error_msg!("Cannot parse {}: {err}", file.display());
        process::exit(Errno::ParseMetadata as _);
    });
    (manifest, file.parent().unwrap().to_path_buf())
}

fn eval_args(work_dir: &Path, args: &str) -> String {
    let output = util::new_command_checked_exists("bash")
        .current_dir(work_dir)
        .arg("-ec")
        .arg(expansion_script(args))
        .stderr(process::Stdio::inherit())
        .output()
        .unwrap_or_else(|err| {
            error_msg!("Cannot evaluate QEMU arguments: {err}");
            process::exit(Errno::ExecuteCommand as _);
        });
    if !output.status.success() {
        error_msg!("Failed to evaluate QEMU arguments: {}", output.status);
        process::exit(Errno::ParseMetadata as _);
    }
    String::from_utf8_lossy(&output.stdout)
        .trim_end_matches('\n')
        .to_owned()
}

// Bash reports only the last substitution's status in a single assignment.
// Give each generator its own assignment so that `-e` catches every failure.
fn expansion_script(args: &str) -> String {
    let mut script = String::new();
    let mut template = String::new();
    let mut offset = 0;
    for (start, _) in args.match_indices("$(") {
        if start < offset || args[..start].ends_with('\\') {
            continue;
        }
        let rest = &args[start..];
        let mut ends = rest.match_indices(')').peekable();
        let end = loop {
            let Some((i, _)) = ends.next() else {
                error_msg!("Unclosed command substitution in QEMU arguments");
                process::exit(Errno::ParseMetadata as _);
            };
            // Let Bash match nested or quoted parentheses without running the command.
            if ends.peek().is_none() || complete_substitution(&rest[..=i]) {
                break i;
            }
        };
        script.push_str(&format!("osdk_{start}={}\n", &rest[..=end]));
        template.push_str(&args[offset..start]);
        template.push_str(&format!("${{osdk_{start}}}"));
        offset = start + end + 1;
    }
    template.push_str(&args[offset..]);

    // Preserve quotes for `shlex` while expanding environment variables.
    format!(
        r#"{script}mapfile -t args <<OSDK_QEMU_ARGS
{template}
OSDK_QEMU_ARGS
printf '%s\n' "${{args[@]}}""#
    )
}

fn complete_substitution(text: &str) -> bool {
    util::new_command_checked_exists("bash")
        .args(["-nc", &format!("value={text}")])
        .output()
        .unwrap_or_else(|err| {
            error_msg!("Cannot parse QEMU arguments: {err}");
            process::exit(Errno::ExecuteCommand as _);
        })
        .status
        .success()
}

#[cfg(test)]
mod tests {
    use super::Manifest;
    use crate::config::manifest::TomlManifest;

    #[test]
    fn run_prebuilt_follows_run_but_not_test_overrides() {
        let common = "-m 1G -serial stdio -serial file:log";
        let mut input = format!(
            r#"
qemu.path = "qemu"
qemu.with_daemons = [{{ path = "daemon" }}]
qemu.args = "{common}"
"#,
        );
        for (extra, name, expected_run, expected_test) in [
            ("", None, common, common),
            (
                "run.qemu.args = '-m 2G'\ntest.qemu.args = '-m 3G'",
                None,
                "-m 2G",
                "-m 3G",
            ),
            (
                "scheme.vm.qemu.args = '-m 4G'",
                Some("vm"),
                "-m 4G",
                "-m 4G",
            ),
            (
                "scheme.vm.run.qemu.args = '-m 5G'",
                Some("vm"),
                "-m 5G",
                "-m 4G",
            ),
        ] {
            input.push_str(extra);
            input.push('\n');
            let mut project: TomlManifest = toml::from_str(&input).unwrap();
            project.apply_inheritance();
            let scheme = project.get_scheme(name);
            let run = scheme.run.as_ref().unwrap().qemu.as_ref().unwrap();
            let test = scheme.test.as_ref().unwrap().qemu.as_ref().unwrap();
            let prebuilt = toml::from_str::<Manifest>(&input).unwrap().resolve(name);
            assert_eq!(&prebuilt, run);
            assert_eq!(run.args.as_deref(), Some(expected_run));
            assert_eq!(test.args.as_deref(), Some(expected_test));
            assert_eq!(test.path, run.path);
            assert_eq!(test.with_daemons, run.with_daemons);
        }
    }
}

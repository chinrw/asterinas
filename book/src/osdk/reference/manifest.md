# Manifest

## Overview

For `build`, `run` and `test`, OSDK looks for `OSDK.toml` in the current directory.
It uses `OSDK.toml` in the Cargo workspace root only if the local entry is absent.
If the local entry is invalid, such as a dangling symlink,
OSDK reports an error instead of using the workspace configuration.

For prebuilt kernels, see
[how `run-prebuilt` selects a manifest](commands/run-prebuilt.md#qemu-options).

OSDK resolves relative paths in `OSDK.toml` from the directory containing the file.
It uses that directory to expand `qemu.args` and to run QEMU and its daemons.

## Configurations

Below, you will find a comprehensive version of
the available configurations in the manifest.

```toml
project_type = "kernel"                     # <1>

# --------------------------- the default scheme settings -------------------------------
supported_archs = ["x86_64", "riscv64"]     # <2>

# The common options for all build, run and test subcommands
[build]                                     # <3>
features = ["no_std", "alloc"]              # <4>
profile = "dev"                             # <5>
strip_elf = false                           # <6>
encoding = "raw"                            # <7>
[boot]                                      # <8>
method = "vmm-direct"                       # <9>
kcmd_args = ["SHELL=/bin/sh", "HOME=/"]     # <10>
init_args = ["sh", "-l"]                    # <11>
initramfs = "path/to/it"                    # <12>
[grub]                                      # <13>
mkrescue_path = "path/to/it"                # <14>
boot_protocol = "multiboot2"                # <15>
display_grub_menu = false                   # <16>
[qemu]                                      # <17>
path = "path/to/it"                         # <18>
args = "-machine q35 -m 2G"                 # <19>
log_file = "qemu.log"                       # <20>
with_daemons = [{ path = "path/to/daemon", args = [] }] # <21>

# Options for run and build
[run]                                       # <22>
[run.build]                                 # <3>
[run.boot]                                  # <8>
[run.grub]                                  # <13>
[run.qemu]                                  # <17>

# Options for test and build --for-test
[test]                                      # <23>
[test.build]                                # <3>
[test.boot]                                 # <8>
[test.grub]                                 # <13>
[test.qemu]                                 # <17>
# ----------------------- end of the default scheme settings ----------------------------

# A customized scheme settings
[scheme."custom"]                           # <24>
[scheme."custom".build]                     # <3>
[scheme."custom".run]                       # <22>
[scheme."custom".test]                      # <23>
```

Here are some additional notes for the fields:

1. The type of current crate.

    Optional. If not specified,
    the default value is inferred from the usage of the macro `#[ostd::main]`.
    if the macro is used, the default value is `kernel`.
    Otherwise, the default value is `library`.

    Possible values are `library` or `kernel`.

2. The architectures that can be supported.

    Optional. By default OSDK supports all architectures.
    Use `--target-arch` to override the [default architecture](environment-variables.md).

    Possible values are `aarch64`, `loongarch64`, `riscv64` and `x86_64`.

3. Options for compilation stage.

4. Cargo features to activate.

    Optional. The default value is empty.

    Only features defined in `Cargo.toml` can be added to this array.

5. Build artifacts with the specified Cargo profile.

    Optional. The default value is `dev`.

    Possible values are `dev`, `release`, `test`, and `bench`
    and other profiles defined in `Cargo.toml`.

6. Whether to strip the built kernel ELF using `rust-strip`.

    Optional. The default value is `false`.

7. Denote the encoding format for kernel self-decompression

    Optional. The default value is `raw`.

    Possible values are `raw`, `gzip` and `zlib`.

    If the boot protocol is not `linux`, it is not allowed to specipy the econding format.

8. Options for booting the kernel.

9. The boot method.

    Optional. The default value is `vmm-direct`.

    Possible values are `vmm-direct`, `grub-rescue-iso`, and `grub-qcow2`.

10. The arguments provided will be passed to the guest kernel.

    Optional. The default value is empty.

    Each argument should be in one of the following two forms:
    `KEY=VALUE` or `KEY` if no value is required.
    Each `KEY` can appear at most once.

11. The arguments provided will be passed to the init process,
usually, the init shell.

    Optional. The default value is empty.

12. The path to the initramfs.

    Optional. The default value is empty.

13. Grub options. Only take effect if boot method is `grub-rescue-iso` or `grub-qcow2`.

14. The path to the `grub-mkrescue` executable.

    Optional. The default value is the executable in the system path, if any.

15. The protocol GRUB used.

    Optional. The default value is `multiboot2`.

    Possible values are `linux`, `multiboot`, and `multiboot2`.

16. Whether to display the GRUB menu when booting with GRUB.

    Optional. The default value is `false`.

17. Settings for finding and starting QEMU.
    See [QEMU overrides](#qemu-overrides) for command-line options.

18. The path to the QEMU executable.

    Optional. The default value is the executable in the system path, if any.

19. `args` is a single string of additional QEMU arguments.
    It replaces the entire inherited string and defaults to an empty string.
    Separate arguments with whitespace and quote values that contain spaces.

    Use only trusted manifests: templates can run commands through Bash.
    Only commands that launch QEMU expand the selected action's template.
    Neither `build` nor `build --for-test` runs argument generators
    or looks up QEMU and its daemons.
    Bash treats the template as an unquoted here-document.
    It turns `\\` into `\` and joins lines at a backslash followed by a newline.
    OSDK then splits the result into words.
    Quotes group words after expansion, so even single quotes do not
    suppress command substitution.
    For example, `$(cat path/to/args)` loads options from a file.
    If several substitutions run, Bash reports the status of the last one.
    For more complex error handling, use a single script
    that exits with a nonzero status on failure.
    OSDK does not launch QEMU if the expansion fails.

20. The path to the file where QEMU writes the guest output.

    Optional.
    If this field is absent,
    OSDK does not inspect QEMU output for kernel panics or coverage data.

    This field only tells OSDK where to read the log;
    it does not cause QEMU to create the file.
    QEMU must be configured through `args` to write guest output to the same path.
    For example:

    ```toml
    [qemu]
    args = "-serial file:qemu-serial.log"
    log_file = "qemu-serial.log"
    ```

21. The `with_daemons` host processes to run for the duration of QEMU.

    Optional. Use an empty array (`[]`) to clear an inherited daemon list.

    Each daemon has a `path` and an optional list of `args` passed to it.

    OSDK stops each daemon after QEMU exits
    if it has not already terminated.
    If a daemon exits unsuccessfully while QEMU is running,
    OSDK terminates QEMU and reports an execution error.
    A daemon that exits successfully is reaped and does not abort the run.
    During shutdown, OSDK sends `SIGTERM` to each daemon's process group
    and sends `SIGKILL` after five seconds if it is still running.
    OSDK waits one second after starting each daemon before continuing QEMU setup.
    A managed daemon must remain in the foreground for its entire lifetime;
    it must not fork into the background after startup.
    These daemons are intended for processes tied to QEMU's lifecycle.
    For one-shot processes, manage them in your own scripts instead.

22. Settings for `cargo osdk run` and `cargo osdk build`.
    Values set here override the common settings.

23. Settings for `cargo osdk test` and `cargo osdk build --for-test`.
    Values set here override the common settings independently of `[run]`.

24. A named [scheme](#scheme) can override settings for one or both actions.

### Example

Here is a sound, self-explanatory example which is used by OSDK
in the Asterinas project.

In the script `./tools/qemu_args.sh`, the environment variables will be
used to determine the actual set of qemu arguments.

```toml
{{#include ../../../../OSDK.toml}}
```

### Scheme

Use `--scheme <NAME>` to select a named configuration.
A scheme can provide common settings and overrides for each action.

For QEMU, OSDK looks up `path`, `args` and `with_daemons` independently.
For each field, it uses the first value it finds in this order:

| Priority | Run settings | Test settings |
| --- | --- | --- |
| 1 | `[scheme.<name>.run.qemu]` | `[scheme.<name>.test.qemu]` |
| 2 | `[scheme.<name>.qemu]` | `[scheme.<name>.qemu]` |
| 3 | `[run.qemu]` | `[test.qemu]` |
| 4 | `[qemu]` | `[qemu]` |

Without `--scheme`, start at row 3.
If no section defines the field, OSDK uses its default.

### QEMU overrides

See [Manifest options](commands/build.md#manifest-options) for the command-line syntax.
When launching QEMU, an explicit executable overrides `path`
and a list of daemons supplied on the command line replaces `with_daemons`.

OSDK applies `--qemu-args` groups in order after expanding the manifest's `args`.
It does not expand the command-line groups in Bash.
Keep an option and its value in the same group.
A group replaces earlier values of `-cpu`, `-machine` (or `-M`), `-m`,
`-smp`, `-serial`, `-monitor`, `-display`, `-name`, `-bios`, `-accel`
and fixed drive slots (`-hda` through `-hdd`, `-fda` and `-fdb`).
If an option already occurs more than once in the manifest,
OSDK appends new values instead.
It also keeps repeated options within a group.
For example, to specify two serial ports, use
`--qemu-args="-serial file:kernel.log -serial stdio"`.
Other options, including `-drive`, `-device` and `-chardev`, retain their order.
QEMU checks device compatibility.

OSDK supplies the boot inputs.
Do not specify `-kernel`, `-initrd` or `-append` in `args` or `--qemu-args`,
including as properties of `-machine` or `-M`.
For direct boot, explicit inputs take precedence over defaults from `-readconfig`.

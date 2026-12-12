# cargo osdk run-prebuilt

`cargo osdk run-prebuilt` boots a kernel file that QEMU can load directly.
Unlike [`cargo osdk run`](run.md), it does not build a project,
modify the kernel or create a bundle.

```bash
cargo osdk run-prebuilt [OPTIONS] --kernel <PATH>
```

For example, to boot a Linux kernel with a serial console
from a directory without an OSDK manifest:

```bash
cargo osdk run-prebuilt --kernel ./vmlinuz --initramfs ./initramfs.cpio.gz \
    --append "console=ttyS0 rdinit=/init" --qemu-args="-nographic"
```

If Cargo is not installed, invoke the binary as
`cargo-osdk osdk run-prebuilt` with the same options.
Neither form requires a Cargo project or a Rust compiler.

## Boot inputs

- `--kernel <PATH>` (required): Pass this file to QEMU as `-kernel`.
- `--initramfs <PATH>`: Pass this file as `-initrd`.
- `--append <STRING>`: Pass the entire kernel command line as one argument to `-append`.

OSDK omits `-initrd` and `-append` unless you supply them.
It does not add kernel or init arguments from the manifest.

## QEMU configuration

- `--manifest-path <PATH>`: Read this [OSDK manifest](../manifest.md).
  By default, OSDK uses `OSDK.toml` in the current directory if present.
- `--scheme <SCHEME>`: Select a named scheme in the manifest.
  An explicitly requested file or scheme must exist.
- `--target-arch <ARCH>`: Select the default `qemu-system-<ARCH>` executable.
  The default architecture is `OSDK_TARGET_ARCH` if set, otherwise the host architecture.
- `--qemu-exe <FILE>`: Use this QEMU executable.
- `--qemu-args=<ARGS>`: Override a single-valued QEMU option or append a repeatable one.
  OSDK appends `-device`, `-chardev`, `-object`, `-netdev`, `-drive`, `-cdrom`
  and options already repeated in the manifest.
  For example, to keep two serial ports, specify both in the manifest.
- `--qemu-with-daemon=<COMMAND>`: Run a host daemon alongside QEMU.
  Repeat this flag to specify several daemons.
  Together they replace the manifest's daemon list.

For each of `path`, `args` and `with_daemons`, OSDK takes the first value it finds in
`[scheme.<name>.run.qemu]`, `[scheme.<name>.qemu]`, `[run.qemu]`, then `[qemu]`.
It skips the first two sections if you omit `--scheme`.
Each `args` value replaces the entire lower-priority string.
OSDK evaluates the selected string with Bash before applying command-line overrides,
so use only trusted manifests.

Command-line file and executable paths are relative to your current directory.
OSDK resolves manifest paths and evaluates `args` in the manifest directory.
QEMU and its daemons run there, or in the current directory without a manifest.
Keep QEMU in the foreground and use the boot options above:
`-daemonize`, `-kernel`, `-initrd` and `-append` are not allowed in QEMU arguments.

## Exit status

OSDK returns QEMU's exit code without decoding it.
For example, a guest that signals success through `isa-debug-exit`
may produce exit code 33 instead of 0.
OSDK does not inspect guest logs for panics or coverage.

If a signal terminates QEMU, OSDK returns 128 plus the signal number.
If OSDK itself handles an interrupt, it stops QEMU and its daemons and returns 13.
OSDK reports its own errors on standard error:
2 for command-line usage errors, 3 for inaccessible inputs,
5 for invalid configuration,
6 for process execution or supervision failures
and 12 if OSDK cannot find QEMU or Bash.
These codes can also occur as ordinary QEMU exit codes.

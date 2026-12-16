# cargo osdk run-prebuilt

## Overview

`cargo osdk run-prebuilt` boots a kernel file that QEMU can load directly.
Unlike [`cargo osdk run`](run.md), it does not build a project,
modify the kernel or create a bundle.

```bash
cargo osdk run-prebuilt [OPTIONS] --kernel <PATH>
```

Without Cargo, use `cargo-osdk osdk run-prebuilt` with the same options.
Neither form requires a Cargo project or a Rust compiler.

## Options

### Boot inputs

- `--kernel <PATH>` (required): Pass this file to QEMU as `-kernel`.
- `--initramfs <PATH>`: Pass this file as `-initrd`.
- `--append <STRING>`: Pass the entire kernel command line, including init arguments,
  as a single value to `-append`.
  OSDK does not insert a `--` separator.

The kernel and initramfs must be readable regular files.
OSDK ignores the project's boot and GRUB settings.
If you omit `--initramfs` or `--append`, OSDK omits the corresponding QEMU option.
QEMU can still use defaults from `-readconfig`.

### QEMU options

- `--manifest-path <PATH>`: Read the specified [manifest](../manifest.md).
  An explicit path must exist.
  With no path, OSDK reads `OSDK.toml` in the current directory if present.
  OSDK does not search for a Cargo workspace.
- `--scheme <SCHEME>`: Select an existing [scheme](../manifest.md#scheme).
- `--target-arch <ARCH>`: Select the default `qemu-system-<ARCH>` executable.
  If omitted, OSDK uses the [default architecture](../environment-variables.md).
  Setting `--qemu-exe` or `qemu.path` bypasses this lookup.

`run-prebuilt` uses `path`, `args` and `with_daemons` from the `run` configuration.
It accepts the same [QEMU overrides](../manifest.md#qemu-overrides) as `run`,
but rejects `-daemonize` so it can wait for QEMU to exit.
Unused project files and build tools need not exist.

OSDK resolves `--kernel`, `--initramfs`, `--manifest-path`, `--qemu-exe` and the
executable in `--qemu-with-daemon` relative to the directory where you invoke it.
It looks up Bash and the default QEMU executable on `PATH` in that directory.
Without a manifest, QEMU and its daemons also run there.

## Exit status

OSDK returns QEMU's exit code without decoding it.
For example, a guest that signals success through `isa-debug-exit`
may produce exit code 33 instead of 0.
OSDK does not start its own monitor or inspect guest logs for panics or coverage.

If a signal terminates QEMU, OSDK returns 128 plus the signal number.
If OSDK itself handles an interrupt, it stops QEMU and its daemons and returns 13.
A second termination signal can interrupt this cleanup.
With GNU `timeout`, use `--foreground` to signal OSDK alone
and let it stop its children.

OSDK reports its own errors on standard error:
2 for command-line usage errors, 3 for inaccessible inputs,
5 for invalid configuration,
6 for process execution or supervision failures
and 12 if OSDK cannot find QEMU or Bash.
These codes can also occur as ordinary QEMU exit codes.

## Examples

Boot a Linux kernel with a serial console from a directory without a manifest:

```bash
cargo osdk run-prebuilt --kernel ./vmlinuz --initramfs ./initramfs.cpio.gz \
    --append "console=ttyS0 rdinit=/init" --qemu-args="-nographic"
```

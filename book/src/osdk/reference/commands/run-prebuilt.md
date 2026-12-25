# cargo osdk run-prebuilt

## Overview

`cargo osdk run-prebuilt` boots a prebuilt kernel file directly with QEMU (`-kernel`),
without building a project or requiring Cargo or Rust.
To build and run a Cargo project, use [`cargo osdk run`](run.md).

```bash
cargo osdk run-prebuilt [OPTIONS] --kernel <PATH>
```

Without Cargo, invoke `cargo-osdk osdk run-prebuilt` with the same options.
When a manifest is present,
OSDK reuses its `run` boot and QEMU settings and ignores GRUB settings.

## Options

`--kcmd-args`, `--init-args`, `--qemu-args`, and `--qemu-with-daemon` may be repeated and require `=`
so values starting with `-` (such as `--init-args="-l"`) are not parsed as flags.

- `--kernel <PATH>` (required): Prebuilt kernel file for QEMU `-kernel` (not a GRUB ISO or disk image).
- `--kcmd-args=<ARGS>`: Add or override a guest kernel argument
  (replaces a single inherited value, or appends if that key is already repeated in the manifest).
- `--init-args=<ARGS>`: Append space-separated arguments for the guest init process.
- `--initramfs <PATH>`: Replace the manifest's initramfs for this boot.
- `--no-default-boot-args`: Ignore inherited kernel and init arguments from the manifest.
- `--no-initramfs`: Omit the manifest's initramfs (conflicts with `--initramfs`).
- `--manifest-path <PATH>`: Use a specific [manifest](../manifest.md);
  if omitted, OSDK checks only `./OSDK.toml` and boots without a manifest if absent.
- `--scheme <SCHEME>`: Select a [scheme](../manifest.md#scheme) from the manifest.
- `--target-arch <ARCH>`: Choose the default `qemu-system-<ARCH>` executable when neither `--qemu-exe` nor `qemu.path` is set
  (defaults to [`OSDK_TARGET_ARCH`](../environment-variables.md), then the host architecture).
- `--qemu-exe <FILE>`: Override the QEMU executable.
- `--qemu-args=<ARGS>`: Merge extra or overriding QEMU arguments
  (see [QEMU overrides](../manifest.md#qemu-overrides); `-daemonize` is rejected).
- `--qemu-with-daemon=<COMMAND>`: Replace the manifest's host daemons.

QEMU and its daemons run in the manifest directory (or the invocation directory without a manifest).
Relative paths in `--kernel`, `--initramfs`, `--manifest-path`, and `--qemu-exe` resolve from the invocation directory;
manifest paths and `--qemu-with-daemon` executables resolve from QEMU's working directory.

## Exit status

Like [`cargo osdk run`](run.md),
OSDK exits with `0` on normal shutdown (`0`) or Asterinas `isa-debug-exit` success (`33`),
`1` on guest failure (`65`),
and `2` when QEMU exits with an unrecognized status or is terminated by a signal.
`run-prebuilt` does not inspect guest logs for panic traces or coverage data.

## Examples

Boot a Linux kernel using the current directory's `OSDK.toml`:

```bash
cargo osdk run-prebuilt --kernel ./vmlinuz
```

Boot with an initramfs while dropping inherited manifest boot arguments:

```bash
cargo osdk run-prebuilt --kernel ./vmlinuz --initramfs ./initramfs.cpio.gz \
    --no-default-boot-args --kcmd-args="console=ttyS0" --kcmd-args="rdinit=/init" \
    --qemu-args="-nographic"
```

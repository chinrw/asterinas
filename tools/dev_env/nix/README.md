# Maintaining the Nix Development Environment

Use this guide to update the development shell and the packages it shares with Docker.
If you only want to use the shell, read
[Using Nix for Development](../../../book/src/kernel/nix-development.md) instead.

## File organization

- The root [`flake.nix`](../../../flake.nix) declares the inputs
  and exports the development shells, custom and pinned packages
  (such as the boot stack, vDSO files, and `typos`),
  and the overlaid `nixpkgs` (`legacyPackages`) for `x86_64-linux` and `aarch64-linux`.
- [`overlay.nix`](overlay.nix) assembles the Rust toolchain, the vDSO source,
  and the project-specific packages into a nixpkgs overlay.
- [`devshell.nix`](devshell.nix) selects the host tools
  and sets the environment variables of the shell.
- [`packages/`](packages/) contains the definitions of QEMU, GRUB, OVMF, and RustSBI.
- The test suites are packaged under [`test/initramfs/nix`](../../../test/initramfs/nix), not here.
  The shell only provides the `nix` command that the existing Make targets use to build them.

The definitions under `packages/` select the QEMU, GRUB, OVMF, and RustSBI versions used for development
and adjust nixpkgs' patches and build settings where needed.
Comments in each package definition explain its deviations from nixpkgs.

The shell sets `GRUB_MKRESCUE` to its packaged GRUB executable
so that the `iso` and `nixos` targets do not depend on `/usr/bin/grub-mkrescue`.
It also sets `RUSTSBI_DIR` to the directory containing `rustsbi-prototyper-dynamic.bin`,
unless the caller already set it.

The host-side clients of the network benchmarks come from
[`test/initramfs/nix`](../../../test/initramfs/nix/default.nix),
the definitions that the Docker image installs with `make install_host_pkgs`.

## Dependency versions

### Shared development tools

Docker and the development shell choose their tools independently.
By default, both use the locked `nixpkgs` with the project overlay.
[`flake.nix`](../../../flake.nix) exposes these defaults as `legacyPackages`
so Docker can build tools by name.
An entry in `packages` overrides the default for both `nix build`
and the matching argument to [`devshell.nix`](devshell.nix).

The main `nixpkgs` input sets the versions of `cargo-binutils`, `cargo-expand`,
`cargo-udeps`, `lychee`, `mdbook`, and `mdbook-mermaid`.
To pin one of them separately, add an entry under the same package name in `packages`
and rebuild the Docker images.
Remove the entry and rebuild the images to follow the main input again.

Both environments pin `typos` to 1.39.0 through a separate `nixpkgs-typos` input.
The version in the main input flags the valid field name `msg_controllen` as a spelling error.
To update `typos`, change the `nixpkgs-typos` revision in [`flake.nix`](../../../flake.nix),
run `nix flake update nixpkgs-typos`, and rebuild the Docker images.
Once the main input no longer reports that false positive,
remove `nixpkgs-typos` and `packages.typos` to follow it again.

### Rust and boot tools

The Rust toolchain is read from [`rust-toolchain.toml`](../../../rust-toolchain.toml),
and the shell adds `rust-analyzer` from the same nightly.
RustSBI uses the `rust-toolchain.toml` in its pinned upstream source.
Read each toolchain from its source file rather than duplicating the version in Nix expressions.

The GRUB version and the edk2 release used to build OVMF follow the
[OSDK Dockerfile](../../../osdk/tools/docker/Dockerfile).
When you bump one of these dependencies in that Dockerfile,
bump its Nix counterpart in the same change.
Nothing in CI compares the two yet, so a Dockerfile-only bump passes unnoticed.
Until such a check exists, verify the pins by hand.
If you do not have Nix installed,
update the version or revision, set the `hash` to an empty string,
and let the [Test Nix flake workflow](../../../.github/workflows/test_nix_flake.yml) run.
That first run is expected to fail with a hash mismatch.
The error prints the real hash after `got:`, so copy that value into the file.
The workflow then rebuilds the packages and boots the kernel from them.

QEMU ([`packages/qemu.nix`](packages/qemu.nix)), RustSBI ([`packages/rustsbi.nix`](packages/rustsbi.nix)), and the vDSO files (`asterinas-vdso` in [`overlay.nix`](overlay.nix)) are shared with the Docker images.
Update the version or revision and hash in Nix, verify with `nix build .#qemu`, `nix build .#rustsbi`, or `nix build .#vdso`,
and rebuild the Docker image chain.

The shell omits `klint` because no build or check target invokes it.

### Updating nixpkgs

To update the main nixpkgs source, run `nix flake update nixpkgs` from the repository root,
either on a host with Nix installed or inside the project development container.
The development shell and Make-based builds both read this source from `flake.lock`.
Review the lock diff, then run the validation commands below.
If Nix reports that `nix-command` or `flakes` is disabled,
add `--extra-experimental-features 'nix-command flakes'` to the command.

The development Docker images bake in the `flake.lock` revision of `nixpkgs` at build time
instead of configuring `nix-channel` subscriptions.
Updating `flake.lock` does not change the revision pinned in published Docker images,
so rebuild the Docker image chain to pick up the new revision.
The "Check nixpkgs source" step in the
[Test Nix flake workflow](../../../.github/workflows/test_nix_flake.yml)
fails if [`distro/nixpkgs.nix`](../../../distro/nixpkgs.nix) resolves to a different source than the flake.

`--override-input` changes only what the flake sees.
Make-based builds read `flake.lock` directly,
so update the lock itself to test a nixpkgs change across all entry points.

## Docker builds

In a downstream Dockerfile or container shell,
use [`install-aster-nix-pkg`](../install-aster-nix-pkg) to install a package such as `qemu` or `vdso`.
The [OSDK Dockerfile](../../../osdk/tools/docker/Dockerfile) puts the installer in `/usr/local/bin`
and copies the flake to `/usr/local/share/aster-nix`.
The installer uses that copy, not a mounted checkout.
Packages that require files outside the copied source tree are unavailable.

In `install-aster-nix-pkg [--gc] <package> <dest>`,
use the same package name as in `nix build .#<package>`.
For example, `cargo-binutils` provides both `cargo-objcopy` and `rust-objcopy`.
The installer replaces any file or symlink at `<dest>` with a link to the package.
It does not change `PATH`, so the OSDK Dockerfile links each command into `/usr/local/bin`.

The installer creates a named garbage collection root for each package under `/nix/var/nix/gcroots/`.
The optional `--gc` collects unused paths across the entire Nix store.
The OSDK Dockerfile runs it on the last install to remove unused paths before Docker saves the layer.

The [prebuilt Nix packages Docker image](../docker/prebuilt-nix-packages/Dockerfile)
pins the locked `nixpkgs` source at `/nix/var/nix/gcroots/aster-nixpkgs`
and configures `nix-path` in `/etc/nix/nix.conf` for `<nixpkgs>` lookups.

Preserve those named roots under `/nix/var/nix/gcroots/`
when changing cleanup steps in the prebuilt Nix packages Docker image,
which removes automatic roots before building the test packages.
Do not run garbage collection after the final `initramfs_pkgs` build
or in downstream Dockerfiles.
That build leaves unrooted dependencies such as `stdenvNoCC` in the store for CI.

## Validation

From the repository root, evaluate every exported system without touching the lock file:

```bash
nix flake check --no-build --all-systems --no-update-lock-file
```

When you change a package definition, build the boot-stack packages:

```bash
nix build .#qemu .#grub .#ovmf .#rustsbi
```

Then reproduce the CI checks, which run the shell with a stripped-down host environment:

```bash
nix develop --ignore-environment --keep HOME --command make check
nix develop --ignore-environment --keep HOME --command make run_kernel AUTO_TEST=boot
```

CI runs the two commands above on an ARM64 runner as well,
with `ENABLE_KVM=0` because the x86-64 kernel runs under TCG there.

To check the formatting of the Nix files alone, pass their paths to the shared formatter script:

```bash
./tools/nixfmt.sh --check flake.nix tools/dev_env/nix
```

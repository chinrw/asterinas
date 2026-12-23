# Development environments

Use Docker or the Nix development shell to work on Asterinas.
Both environments get QEMU, RustSBI, the vDSO files, and shared host tools
(such as `cargo-binutils`, `mdbook`, and `typos`) from the same Nix flake.

- See [`docker/`](docker/) to build and publish the development images.
- See [`nix/`](nix/) to maintain the shell and update shared packages.
- Use [`install-aster-nix-pkg`](install-aster-nix-pkg) inside a development container
  to install a package from the image's copy of the flake.

The Docker images build on `asterinas/osdk-dev`.
That image also serves other OSDK-based kernels,
so its configuration stays in [osdk/tools/docker](../../osdk/tools/docker/README.md).

Docker and Nix still pin GRUB and edk2 separately.
When you update either in a Dockerfile, update the matching Nix package as well.

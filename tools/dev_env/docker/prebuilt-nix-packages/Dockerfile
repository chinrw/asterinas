# SPDX-License-Identifier: MPL-2.0

# This Docker image adds Nix utilities and prebuilt test packages on top of
# the OSDK development Docker image.

ARG BASE_VERSION
FROM asterinas/osdk-dev:${BASE_VERSION} AS build-base

SHELL ["/bin/bash", "-c"]

ARG DEBIAN_FRONTEND=noninteractive

COPY flake.lock /tmp/asterinas/
COPY distro/nixpkgs.nix /tmp/asterinas/distro/nixpkgs.nix

# Install Nix utilities and pin the `nixpkgs` source locked by `flake.lock`.
#
# - The named nixpkgs root keeps the source alive across per-architecture GCs and for `<nixpkgs>` lookups.
# - `/usr/local/bin` symlinks keep Nix and these utilities reachable under login shells and `sudo`.
# - Turning off `keep-derivations` for this single GC drops build-only `.drv` files from the layer.
RUN --mount=type=cache,target=/root/.cache/nix \
    nixpkgs_path="$(nix-instantiate --eval --strict --raw --expr \
        'toString (import /tmp/asterinas/distro/nixpkgs.nix {}).path')" \
    && ln -sfn "${nixpkgs_path}" /nix/var/nix/gcroots/aster-nixpkgs \
    && printf 'nix-path = nixpkgs=%s\n' "${nixpkgs_path}" >> /etc/nix/nix.conf \
    && nix-env -f /tmp/asterinas/distro/nixpkgs.nix -iA nixfmt nixos-install-tools cachix \
    && ln -s /nix/var/nix/profiles/default/bin/nix* /nix/var/nix/profiles/default/bin/cachix /usr/local/bin/ \
    && rm -f /nix/var/nix/gcroots/auto/* \
    && nix-collect-garbage -d --option keep-derivations false

#= Build Nix packages ======================================================

COPY test/initramfs /tmp/asterinas/test/initramfs
COPY flake.nix /tmp/asterinas/
WORKDIR /tmp/asterinas/test/initramfs

# Build aarch64 packages
RUN make aarch64_pkgs VERBOSE=0 \
    && make nix_gc

# Build riscv64 packages
RUN make riscv64_pkgs VERBOSE=0 \
    && make nix_gc

# Build x86_64 packages
RUN make x86_64_pkgs VERBOSE=0 \
    && make nix_gc

# Install host required packages
RUN make install_host_pkgs \
    && make nix_gc

# Build initramfs packages to accelerate CI workflows
#
# It could also cache `stdenvNoCC`, a fundamental and predefined build environment.
# Therefore, `make nix_gc` MUST NOT be run after this.
RUN make initramfs_pkgs VERBOSE=0

# Clean source files
RUN rm -rf /tmp/asterinas

VOLUME [ "/root/asterinas" ]

WORKDIR /root/asterinas

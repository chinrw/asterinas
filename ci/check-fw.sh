#!/bin/bash
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail
dir=/usr/local/share/rustsbi
fw=$dir/rustsbi-prototyper-dynamic.bin
echo "image=$1 host=$(uname -m)"
qemu-system-riscv64 --version | head -1
if [[ $1 == default-gc || $1 == after ]]; then
    sources=$(find /nix/store -maxdepth 1 -name '*-source' -exec test -f '{}/firmware/prototyper/Cargo.toml' \; -print)
    echo "$1 RustSBI sources: ${sources:-none}"
    if [[ $1 == after ]]; then
        test -z "$sources"
    fi
fi
for phase in installed collected; do
    if [[ $phase == collected ]]; then
        rm -f /nix/var/nix/gcroots/auto/*
        nix-collect-garbage -d > /tmp/gc.log 2>&1 || { tail -40 /tmp/gc.log; exit 1; }
        tail -2 /tmp/gc.log
    fi
    test -s "$fw"
    if [[ $1 != before ]]; then
        pkg=$(realpath /nix/var/nix/gcroots/rustsbi)
        test "$(realpath "$dir")" = "$pkg/share/rustsbi"
        test -z "$(nix-store -q --references "$pkg")"
        nix path-info --offline -S "$pkg"
        test -z "$(find /nix/store -maxdepth 1 -type d -name '*-rust-minimal-*' -print -quit)"
    fi
    bash /test/boot-fw.sh "$fw" "$1-$phase"
done

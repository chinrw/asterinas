#!/bin/bash
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail
dir=/usr/local/share/rustsbi
fw=$dir/rustsbi-prototyper-dynamic.bin
echo "image=$1 host=$(uname -m)"
qemu-system-riscv64 --version | head -1
for phase in installed collected; do
    if [[ $phase == collected ]]; then
        rm -f /nix/var/nix/gcroots/auto/*
        nix-collect-garbage -d > /tmp/gc.log 2>&1 || { tail -40 /tmp/gc.log; exit 1; }
        tail -2 /tmp/gc.log
    fi
    test -s "$fw"
    echo "$phase: $(realpath "$fw")"
    sha256sum "$fw"
    if [[ $1 != before ]]; then
        pkg=$(realpath /nix/var/nix/gcroots/rustsbi)
        test "$(realpath "$dir")" = "$pkg/share/rustsbi"
        test -z "$(nix-store -q --references "$pkg")"
        nix path-info --offline -S "$pkg"
        test -z "$(find /nix/store -maxdepth 1 -type d -name '*-rust-minimal-*' -print -quit)"
        cmp "$fw" /test/devshell.bin
    fi
    for cpu in 1 4; do
        for format in elf bin; do
            qlog=/tmp/console.log
            timeout 30 qemu-system-riscv64 -machine virt -accel tcg -smp "$cpu" -m 256M -nographic \
                -bios "$fw" -kernel "/test/console.$format" >"$qlog" 2>&1 || { cat "$qlog"; exit 1; }
            grep -q NIX_SBI_HANDOFF_OK "$qlog" || { cat "$qlog"; exit 1; }
            echo "PASS $phase smp=$cpu $format handoff and shutdown"
        done
    done
done

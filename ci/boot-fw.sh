#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail
fw=$1
label=$2
input=$(dirname "$0")
echo "$label: $(realpath "$fw")"
for cpu in 1 4; do
    for format in elf bin; do
        output=$(timeout 30 qemu-system-riscv64 -machine virt -accel tcg -smp "$cpu" -m 256M -nographic \
            -bios "$fw" -kernel "$input/console.$format" 2>&1) || { echo "$output"; exit 1; }
        grep -q NIX_SBI_HANDOFF_OK <<< "$output" || { echo "$output"; exit 1; }
        echo "PASS $label smp=$cpu $format handoff and shutdown"
    done
done

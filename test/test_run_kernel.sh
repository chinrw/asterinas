#!/bin/bash

# SPDX-License-Identifier: MPL-2.0

set -euo pipefail

repo=$(cd "$(dirname "$0")/.." && pwd)
source "$repo/test/initramfs/src/benchmark/bench_linux_and_aster.sh"

# Record the arguments after Make and the shell have expanded them.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cat > cargo <<'EOF'
#!/bin/bash
printf '%s\n' "$@" > "$work/$2"
EOF
chmod +x cargo
export work PATH="$work:$PATH"

run_kernel() {
    make -C "$repo" --no-print-directory -o initramfs -o unused run_kernel \
        CARGO_OSDK=unused LINUX_KERNEL=unused KVM_AVAILABLE=yes INITRAMFS=on "$@"
}

run_kernel RUN_LINUX_INSTEAD=1 BENCHMARK=none CONSOLE=ttyS0 CMDLINE="root=/dev/vda rw"
grep -Fx -- '--kcmd-args=console=ttyS0' run-prebuilt
grep -Fx -- '--kcmd-args=root=/dev/vda' run-prebuilt
grep -Fx -- '--kcmd-args=rw' run-prebuilt

# Keep the driver's guest selection, but skip disk preparation and workload collection.
prepare_linux_guest() { :; }
run_guest() {
    shift 3
    run_kernel "$@"
}

check_schemes() (
    local platform=$1 config=$2
    shift 2
    rm -f run run-prebuilt
    export SCHEME=microvm INTEL_TDX=1 CMDLINE=debug
    ASTER_OUTPUT=/dev/null LINUX_OUTPUT=/dev/null run_benchmark test/sample "$platform" guest_only "$config"
    awk '/^--scheme$/ {getline; print FILENAME, $0}' run run-prebuilt > schemes
    diff -u <(printf '%s\n' "$@") schemes
    grep -Fx -- '--kcmd-args=console=ttyS0' run-prebuilt
    if grep -Fx -- '--kcmd-args=debug' run-prebuilt; then exit 1; fi
)

check_schemes x86-64 '' 'run iommu' 'run-prebuilt bench-linux'
check_schemes tdx '' 'run tdx' 'run-prebuilt bench-linux-tdx'
check_schemes x86-64 aster_scheme=null 'run-prebuilt bench-linux'

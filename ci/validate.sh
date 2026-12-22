#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
set -euo pipefail

input=$PWD/ci
cd product
test "$(git rev-parse HEAD)" = "$CANDIDATE"
git diff --stat "$BASE" HEAD
git diff --exit-code "$BASE" HEAD -- flake.nix flake.lock rust-toolchain.toml
pin=$(git show "$BASE:osdk/tools/docker/Dockerfile" | awk '/git -C rustsbi checkout/ {print $NF}')
test -n "$pin"
grep -F "/$pin.tar.gz" tools/dev_env/nix/packages/rustsbi.nix
channel=$(awk -F '"' '/^channel =/ {print $2}' rust-toolchain.toml)

clang --target=riscv64-unknown-elf -march=rv64gc -mabi=lp64d -c "$input/console.S" -o "$input/console.o"
ld.lld -T "$input/console.ld" -o "$input/console.elf" "$input/console.o"
llvm-objcopy -O binary "$input/console.elf" "$input/console.bin"

for variant in before after; do
    if [[ $variant == before ]]; then
        spec=$BASE
    else
        spec=$CANDIDATE
    fi
    ctx="$RUNNER_TEMP/osdk-$variant"
    mkdir -p "$ctx"
    git archive "$spec" | tar -C "$ctx" -xf -
    image="asterinas/osdk-dev:rustsbi-$variant"
    for attempt in 1 2; do
        docker build --progress=plain --build-arg ASTER_RUST_VERSION="$channel" \
            -f "$ctx/osdk/tools/docker/Dockerfile" -t "$image" "$ctx" && break
        test "$attempt" = 1
    done
    size=$(docker image inspect -f '{{.Size}}' "$image")
    layers=$(docker history --human=false --format '{{.Size}}' "$image" | awk '{n+=$1}END{printf "%.0f",n}')
    echo "$variant inspect=$size history=$layers"
    if [[ $variant == before ]]; then
        original=$size
        previous=$layers
    else
        echo "delta inspect=$((size-original)) history=$((layers-previous))"
    fi
done

# Reclaim intermediate stages on this disposable runner, not the loaded images.
docker builder prune --all --force
df -h /
nix develop --accept-flake-config --no-update-lock-file -c bash -ec '
    echo "$RUSTSBI_DIR"
    cp "$RUSTSBI_DIR/rustsbi-prototyper-dynamic.bin" "$1"
' bash "$input/devshell.bin"
sha256sum "$input/devshell.bin"
RUSTSBI_DIR=/tmp/custom nix develop --accept-flake-config --no-update-lock-file \
    -c bash -ec 'test "$RUSTSBI_DIR" = /tmp/custom'
for variant in before after; do
    docker run --pull never --rm --network none -v "$input:/test:ro" \
        "asterinas/osdk-dev:rustsbi-$variant" bash /test/check-fw.sh "$variant"
done

# Build the actual downstream utility installation and GC layer.
sed '/^#= Build Nix packages/,$d' tools/dev_env/docker/prebuilt-nix-packages/Dockerfile > "$RUNNER_TEMP/Dockerfile.gc"
docker build --progress=plain --build-arg BASE_VERSION=rustsbi-after \
    -t local/after-gc -f "$RUNNER_TEMP/Dockerfile.gc" .
docker run --pull never --rm --network none -v "$input:/test:ro" \
    local/after-gc bash /test/check-fw.sh downstream

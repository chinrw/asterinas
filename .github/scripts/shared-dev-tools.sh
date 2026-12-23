#!/usr/bin/env bash
set -euo pipefail
roots=$1
work=$(mktemp -d)
echo "host=$(uname -m) roots=$roots"
sha256sum "$RUSTSBI_DIR/rustsbi-prototyper-dynamic.bin"
for name in cargo-objcopy rust-objcopy cargo-udeps cargo-expand mdbook mdbook-mermaid lychee typos; do
    actual=$(command -v "$name")
    echo "$name: $actual -> $(realpath "$actual")"
    case "$name" in
        cargo-objcopy|rust-objcopy) pkg=cargo-binutils ;;
        *) pkg=$name ;;
    esac
    test "$(realpath "$actual")" = "$(realpath "$roots/$pkg/bin/$name")"
done
cargo --version
cargo expand --version
cargo udeps --version
mdbook --version
mdbook-mermaid --version
lychee --version
typos --version | grep -F '1.39.0'
typos
echo '// An exampel comment' > "$work/mistake.rs"
ret=0
typos "$work/mistake.rs" > "$work/report" || ret=$?
test "$ret" -eq 2
grep exampel "$work/report"
echo TYPOS_PASS
(
    cd "$work"
    cargo new --quiet --vcs none demo
    cd demo
    cargo objcopy -- --only-section=.text -O binary "$work/section.bin"
    test -s "$work/section.bin"
    cargo udeps
)
echo BINUTILS_UDEPS_PASS
cargo test --locked -p short-vis-path --test integration_test
echo EXPAND_PASS
make -C book build
grep -q 'class="mermaid"' book/book/ostd/soundness/safe-memory-management.html
echo BOOK_PASS
cp book/{lychee.toml,check_invalid_or_broken_links.sh} "$work"
cd "$work"
mkdir -p book/test
echo ok > ok
: > server.log
python3 -u -m http.server 0 --bind 127.0.0.1 >server.log 2>&1 &
server=$!
trap 'kill "$server"' EXIT
for i in {1..50}; do grep -q 'Serving HTTP' server.log && break; sleep .1; done
port=$(awk '/Serving HTTP/{print $6;exit}' server.log)
test -n "$port"
echo "<a href=\"http://127.0.0.1:$port/ok\">valid</a> <a href=\"http://127.0.0.1:1/missing\">broken</a>" > book/test/index.html
export NO_PROXY=127.0.0.1 no_proxy=127.0.0.1
ret=0
bash ./check_invalid_or_broken_links.sh | tee result || ret=$?
test "$ret" -eq 1
grep -q 'lychee failed links: 1$' result
grep -q "http://127.0.0.1:1/missing" result
grep -q 'successful\.\+1$' result
echo LYCHEE_PASS

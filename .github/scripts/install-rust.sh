#!/usr/bin/env bash
# Install the Rust release the Cargo-built libraries are pinned to
# (RUST_LIBRARY_TOOLCHAIN in scripts/buildgen/toolchains.py) through rustup,
# with what their build and quality gates need: rust-src (cargo -Zbuild-std
# rebuilds core and alloc position-independent from it), the wasm32 target
# (clippy checks against its prebuilt core), clippy and rustfmt. configure
# finds the release among rustup's toolchains; the runner's default toolchain,
# which wasmos-rustc modules use, is left as it is.
#
# The release is read from toolchains.py, so the pin is written down once. The
# step's outputs are `release` and `vendor-key`, the key of the vendor set the
# build reads (scripts/fetch_cargo_vendor.py --print-key): a cache of
# .cache/cargo-vendor named by it changes exactly when the set does.
set -euo pipefail

root="$(cd "$(dirname "$0")/../.." && pwd)"
release="$(sed -n 's/^RUST_LIBRARY_TOOLCHAIN = "\([0-9.]*\)"$/\1/p' \
    "$root/scripts/buildgen/toolchains.py")"
if [[ -z "$release" ]]; then
    echo "install-rust: no RUST_LIBRARY_TOOLCHAIN line in scripts/buildgen/toolchains.py" >&2
    exit 1
fi
rustup toolchain install "$release" --profile minimal \
    --component rust-src,clippy,rustfmt --target wasm32-unknown-unknown
"$(rustup which --toolchain "$release" rustc)" --version
key="$(python3 "$root/scripts/fetch_cargo_vendor.py" --print-key \
    --cargo "$(rustup which --toolchain "$release" cargo)")"
echo "vendor set key: $key"
{
    echo "release=$release"
    echo "vendor-key=$key"
} >> "${GITHUB_OUTPUT:-/dev/null}"

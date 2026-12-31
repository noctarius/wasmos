#!/usr/bin/env python3
"""Vendor the crates.io sources of the tree's Cargo crates for offline builds.

The Rust libraries (cargo_wasm_module, scripts/buildgen/wasmos_rules.py) build
with `cargo --offline --locked` and read crates.io from one vendor directory
only. It holds every crate the Cargo.lock of each crate named on the command
line pins, and the crates.io dependencies of the toolchain's standard library
(rust-src's library/Cargo.lock): with crates.io replaced by the vendor
directory, -Zbuild-std resolves those from it too. The directory is therefore
tied to the toolchain release as well as to the lockfiles, and lives in
<checkout>/.cache/cargo-vendor/rust-<release> (gitignored), shared by the
build directories and worktrees of a checkout.

The directory records a key: the SHA-256 of `rustc --version` (release,
commit and date, not the host, so the directory serves every host), of each
crate's Cargo.toml and Cargo.lock and of the standard library's Cargo.lock. A
directory whose key matches is used as it is and nothing is downloaded, so a
directory restored from a cache (CI) or filled once costs no network access;
any other state is vendored anew with `cargo vendor`, which needs network
access. Without it the script fails and says so. No vendored crate is patched.

The build runs it as one edge whose output is --stamp, written with the key,
and rewritten only when the key changes, so the cargo edges after it rebuild
exactly when the vendored set does.

Usage: fetch_cargo_vendor.py --cargo CARGO --dir DIR --stamp FILE CRATE_DIR...
       (`ninja -C <build-dir> cargo-vendor` runs it with the tree's values)
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
from pathlib import Path

KEY_FILE = ".wasmos-vendor-key"


def sysroot_library(rustc: Path) -> Path:
    """rust-src's library/Cargo.toml in the sysroot of `rustc`."""
    sysroot = subprocess.run(
        [str(rustc), "--print", "sysroot"], capture_output=True, text=True, check=True
    ).stdout.strip()
    toml = Path(sysroot) / "lib/rustlib/src/rust/library/Cargo.toml"
    if not toml.is_file():
        raise SystemExit(
            f"fetch_cargo_vendor: {rustc} has no rust-src component ({toml} is "
            f"missing); install it with: rustup component add rust-src "
            f"--toolchain <release>"
        )
    return toml


def vendor_key(rustc: Path, crates: list[Path], library: Path) -> str:
    h = hashlib.sha256()
    h.update(
        subprocess.run(
            [str(rustc), "--version"], capture_output=True, check=True
        ).stdout
    )
    for path in [
        *(p for c in crates for p in (c / "Cargo.toml", c / "Cargo.lock")),
        library.with_name("Cargo.lock"),
    ]:
        h.update(str(path.name).encode())
        h.update(path.read_bytes())
    return h.hexdigest()


def vendor(cargo: Path, rustc: Path, crates: list[Path], library: Path, out: Path):
    """Fill `out` with `cargo vendor`, through a sibling directory renamed over
    it once complete, so an interrupted run leaves no partial set behind."""
    tmp = out.with_name(out.name + ".tmp")
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.parent.mkdir(parents=True, exist_ok=True)
    argv = [str(cargo), "vendor", "--locked", "--versioned-dirs", "--quiet"]
    argv += ["--manifest-path", str(crates[0] / "Cargo.toml")]
    for c in crates[1:]:
        argv += ["--sync", str(c / "Cargo.toml")]
    argv += ["--sync", str(library), str(tmp)]
    # The standard library's manifest uses unstable Cargo features; the same
    # stable release that builds it reads it with RUSTC_BOOTSTRAP=1.
    env = dict(os.environ, RUSTC=str(rustc), RUSTC_BOOTSTRAP="1")
    print(
        f"fetch_cargo_vendor: vendoring crates.io sources into {out}", file=sys.stderr
    )
    result = subprocess.run(argv, env=env, stdout=subprocess.DEVNULL)
    if result.returncode != 0:
        shutil.rmtree(tmp, ignore_errors=True)
        raise SystemExit(
            f"fetch_cargo_vendor: `cargo vendor` failed (exit {result.returncode}); "
            f"it needs network access to crates.io once per lockfile and toolchain "
            f"change, after which {out} serves offline builds"
        )
    shutil.rmtree(out, ignore_errors=True)
    tmp.rename(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--cargo", type=Path, required=True)
    ap.add_argument("--dir", type=Path, required=True)
    ap.add_argument("--stamp", type=Path, required=True)
    ap.add_argument("crates", type=Path, nargs="+", help="directories of Cargo crates")
    args = ap.parse_args()

    rustc = args.cargo.parent / "rustc"
    crates = [c.resolve() for c in args.crates]
    library = sysroot_library(rustc)
    key = vendor_key(rustc, crates, library)
    key_file = args.dir / KEY_FILE
    if not key_file.is_file() or key_file.read_text().strip() != key:
        vendor(args.cargo, rustc, crates, library, args.dir)
        key_file.write_text(key + "\n")
    if not args.stamp.is_file() or args.stamp.read_text().strip() != key:
        args.stamp.parent.mkdir(parents=True, exist_ok=True)
        args.stamp.write_text(key + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())

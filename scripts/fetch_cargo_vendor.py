#!/usr/bin/env python3
"""Vendor the crates.io sources of the tree's Cargo crates for offline builds.

The Rust libraries (cargo_wasm_module, scripts/buildgen/wasmos_rules.py) build
with `cargo --offline --locked` and read crates.io from one vendor set only.
It holds every crate the Cargo.lock of each crate pins, and the crates.io
dependencies of the toolchain's standard library (rust-src's
library/Cargo.lock): with crates.io replaced by the set, -Zbuild-std resolves
those from it too. A set is therefore tied to the toolchain release as well as
to the lockfiles.

A set's key is the SHA-256 of `rustc --version` (release, commit and date,
not the host, so a set serves every host), of each crate's Cargo.toml and
Cargo.lock and of the standard library's Cargo.lock. Sets live in the cache
directory (<checkout>/.cache/cargo-vendor, gitignored, shared by the build
directories and worktrees of a checkout), each in a directory named by its
release and key, rust-<release>-<first 16 hex digits of the key>, holding the
full key in KEY_FILE. A set is filled once: `cargo vendor` writes into a
directory of its own beside it (mkdtemp), which is renamed to the set's name
once complete. A set is never changed or removed afterwards, so worktrees with
different lockfiles keep their own sets side by side, and concurrent fills of
one set both succeed: the first rename wins and the other discards its copy.
Sets no build directory links any more stay until removed by hand.

The build directory's --link (<build-dir>/cargo/vendor), a symlink replaced
atomically, names the set the build reads; the cargo edges and clippy read
crates.io through it. --stamp holds the key and the set's path and is
rewritten only when either changes. The build runs this script on every
invocation (its edge depends on an always-dirty phony, with restat): a set
whose key matches is used as it is, so the check costs two rustc queries and
the hashing, and a missing set (a deleted cache, a new checkout, a restored
cache without it) is vendored anew. Vendoring needs network access; without
it the script fails and says so. No vendored crate is patched.

--print-key prints the key and does nothing else: CI names its cache of the
cache directory with it (.github/scripts/install-rust.sh), so the cache key
covers exactly the inputs a set's key does. With no crate named, the crates
are CARGO_CRATES (scripts/buildgen/toolchains.py).

Usage: fetch_cargo_vendor.py --cargo CARGO --cache DIR --link LINK
                             --stamp FILE [CRATE_DIR...]
       fetch_cargo_vendor.py --cargo CARGO --print-key [CRATE_DIR...]
       (`ninja -C <build-dir> cargo-vendor` runs it with the tree's values)
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts/buildgen"))

from toolchains import CARGO_CRATES  # noqa: E402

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


def rustc_version(rustc: Path) -> bytes:
    return subprocess.run(
        [str(rustc), "--version"], capture_output=True, check=True
    ).stdout


def vendor_key(version: bytes, crates: list[Path], library: Path) -> str:
    h = hashlib.sha256()
    h.update(version)
    for path in [
        *(p for c in crates for p in (c / "Cargo.toml", c / "Cargo.lock")),
        library.with_name("Cargo.lock"),
    ]:
        h.update(str(path.name).encode())
        h.update(path.read_bytes())
    return h.hexdigest()


def set_is_complete(path: Path, key: str) -> bool:
    key_file = path / KEY_FILE
    return key_file.is_file() and key_file.read_text().strip() == key


def vendor(cargo: Path, rustc: Path, crates, library: Path, out: Path, key: str):
    """Fill the set `out` with `cargo vendor` in a directory of its own beside
    it, renamed to `out` once complete; when another process completed `out`
    first, its set is kept and this copy discarded."""
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix=f".{out.name}.", dir=out.parent))
    try:
        argv = [str(cargo), "vendor", "--locked", "--versioned-dirs", "--quiet"]
        argv += ["--manifest-path", str(crates[0] / "Cargo.toml")]
        for c in crates[1:]:
            argv += ["--sync", str(c / "Cargo.toml")]
        argv += ["--sync", str(library), str(tmp)]
        # The standard library's manifest uses unstable Cargo features; the
        # same stable release that builds it reads it with RUSTC_BOOTSTRAP=1.
        env = dict(os.environ, RUSTC=str(rustc), RUSTC_BOOTSTRAP="1")
        print(
            f"fetch_cargo_vendor: vendoring crates.io sources into {out}",
            file=sys.stderr,
        )
        result = subprocess.run(argv, env=env, stdout=subprocess.DEVNULL)
        if result.returncode != 0:
            raise SystemExit(
                f"fetch_cargo_vendor: `cargo vendor` failed (exit "
                f"{result.returncode}); it needs network access to crates.io once "
                f"per lockfile and toolchain change, after which {out} serves "
                f"offline builds"
            )
        (tmp / KEY_FILE).write_text(key + "\n")
        try:
            tmp.rename(out)
        except OSError as e:
            if not set_is_complete(out, key):
                raise SystemExit(
                    f"fetch_cargo_vendor: {out} exists but holds no complete set "
                    f"({e.strerror}); remove it and build again"
                ) from e
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def point_link(link: Path, target: Path):
    """Make `link` a symlink to `target`, replacing what it named atomically."""
    if link.is_symlink() and Path(os.readlink(link)) == target:
        return
    link.parent.mkdir(parents=True, exist_ok=True)
    tmp = link.with_name(f".{link.name}.{os.getpid()}")
    tmp.unlink(missing_ok=True)
    tmp.symlink_to(target, target_is_directory=True)
    os.replace(tmp, link)


def write_if_changed(path: Path, text: str):
    if path.is_file() and path.read_text() == text:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--cargo", type=Path, required=True)
    ap.add_argument("--cache", type=Path)
    ap.add_argument("--link", type=Path)
    ap.add_argument("--stamp", type=Path)
    ap.add_argument("--print-key", action="store_true")
    ap.add_argument("crates", type=Path, nargs="*", help="directories of Cargo crates")
    args = ap.parse_args()

    rustc = args.cargo.parent / "rustc"
    crates = [c.resolve() for c in args.crates] or [ROOT / c for c in CARGO_CRATES]
    library = sysroot_library(rustc)
    version = rustc_version(rustc)
    key = vendor_key(version, crates, library)
    if args.print_key:
        print(key)
        return 0
    if not (args.cache and args.link and args.stamp):
        ap.error("--cache, --link and --stamp are required unless --print-key")

    release = version.split()[1].decode()
    vendor_set = args.cache.resolve() / f"rust-{release}-{key[:16]}"
    if not set_is_complete(vendor_set, key):
        vendor(args.cargo, rustc, crates, library, vendor_set, key)
    point_link(args.link, vendor_set)
    write_if_changed(args.stamp, f"{key}\n{vendor_set}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())

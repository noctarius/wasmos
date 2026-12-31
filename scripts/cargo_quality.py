#!/usr/bin/env python3
"""Format or lint the tree's Cargo crates with cargo of the pinned release.

scripts/quality.sh runs this for the crates it found (a .rs file's nearest
ancestor holding a Cargo.toml): `fmt` formats them in place, `fmt-check`
fails on a formatting difference, `clippy` lints each for wasm32 offline and
--locked against the vendored crates.io sources, every warning an error. The
check build uses rustup's prebuilt wasm32 core; position independence is a
matter of the real build (cargo_wasm_module, scripts/buildgen/wasmos_rules.py),
not of the lint.

cargo runs with RUSTC and RUSTFMT naming the rustc and rustfmt beside it,
whatever the caller set: quality.sh exports those of the configured toolchain
for the standalone Rust sources, and cargo would otherwise compile the
vendored crates with that release (and fail on the pinned release's
metadata) or format with another rustfmt.

A build directory whose .config switches RUST_ENABLE off builds no Cargo
crate, so its gates neither need cargo nor touch the crates; a missing .config
counts as on.

Usage: cargo_quality.py {fmt,fmt-check,clippy} --build-dir DIR [--cargo CARGO]
                        [--vendor DIR] CRATE_DIR...
"""

import argparse
import os
import subprocess
import sys
from pathlib import Path

INSTALL = (
    "rustup toolchain install <release> --profile minimal "
    "--component rust-src,clippy,rustfmt --target wasm32-unknown-unknown"
)


def rust_enabled(build_dir: Path) -> bool:
    """Whether the build directory's .config builds the Rust libraries."""
    config = build_dir / ".config"
    if not config.is_file():
        return True
    lines = config.read_text().splitlines()
    return "CONFIG_RUST_ENABLE=y" in (line.strip() for line in lines)


def cargo_env(cargo: Path) -> dict:
    """The environment cargo runs in: the pinned release's directory first on
    PATH (cargo fmt and cargo clippy start rustfmt and clippy-driver from
    it), and RUSTC and RUSTFMT naming its rustc and rustfmt."""
    bin_dir = cargo.parent
    return dict(
        os.environ,
        PATH=f"{bin_dir}{os.pathsep}{os.environ.get('PATH', '')}",
        RUSTC=str(bin_dir / "rustc"),
        RUSTFMT=str(bin_dir / "rustfmt"),
    )


def commands(mode: str, cargo: Path, crates, build_dir: Path, vendor: Path):
    """The argv of each cargo run `mode` makes, one per crate."""
    for crate in crates:
        manifest = ["--manifest-path", str(Path(crate) / "Cargo.toml")]
        if mode == "fmt":
            yield [str(cargo), "fmt", *manifest]
        elif mode == "fmt-check":
            yield [str(cargo), "fmt", *manifest, "--", "--check"]
        else:
            yield [
                str(cargo),
                "clippy",
                "--quiet",
                "--offline",
                "--locked",
                *manifest,
                "--target",
                "wasm32-unknown-unknown",
                "--target-dir",
                str(build_dir / "cargo-clippy"),
                "--config",
                'source.crates-io.replace-with="wasmos-vendor"',
                "--config",
                f'source.wasmos-vendor.directory="{vendor}"',
                "--",
                "-Dwarnings",
            ]


STEPS = {
    "fmt": "Formatting Rust sources of Cargo crates (cargo fmt)...",
    "fmt-check": "Checking Rust formatting of Cargo crates (cargo fmt)...",
    "clippy": "Linting Cargo crates (cargo clippy -Dwarnings)...",
}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("mode", choices=sorted(STEPS))
    ap.add_argument("--build-dir", type=Path, required=True)
    ap.add_argument("--cargo", default="")
    ap.add_argument("--vendor", default="")
    ap.add_argument("crates", nargs="*")
    # The mode and the crates are positionals on either side of the options,
    # which parse_args of older Python releases refuses.
    args = ap.parse_intermixed_args()
    if not args.crates:
        return 0
    if not rust_enabled(args.build_dir):
        print(
            f"==> Skipping Cargo crates: RUST_ENABLE is off in "
            f"{args.build_dir / '.config'}"
        )
        return 0
    if not args.cargo or not os.access(args.cargo, os.X_OK):
        print(
            f"error: cargo of Rust RUST_LIBRARY_TOOLCHAIN "
            f"(scripts/buildgen/toolchains.py) is required for the Cargo crates "
            f"({' '.join(args.crates)}): {INSTALL}, then re-run ./configure, or "
            f"set CARGO; without Rust, configure with --set RUST_ENABLE=n",
            file=sys.stderr,
        )
        return 1
    cargo = Path(args.cargo)
    vendor = Path(args.vendor) if args.vendor else None
    if args.mode == "clippy" and (vendor is None or not vendor.is_dir()):
        print(
            f"error: the vendored crates.io sources "
            f"({vendor or 'CARGO_VENDOR_DIR unset'}) are missing; fill them "
            f"with: ninja -C {args.build_dir} cargo-vendor",
            file=sys.stderr,
        )
        return 1
    print(f"==> {STEPS[args.mode]}", flush=True)
    env = cargo_env(cargo)
    for argv in commands(args.mode, cargo, args.crates, args.build_dir, vendor):
        rc = subprocess.run(argv, env=env).returncode
        if rc != 0:
            return rc
    return 0


if __name__ == "__main__":
    sys.exit(main())

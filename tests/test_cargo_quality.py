"""The Cargo crates' format and lint steps (scripts/cargo_quality.py).

Host-only: runs the script against a fake toolchain directory whose cargo
records the environment and arguments it was started with, and a build
directory holding only a .config. Nothing is configured or built.
"""

import os
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts/cargo_quality.py"

FAKE_CARGO = textwrap.dedent("""\
    #!/bin/sh
    {
      printf 'argv=%s\\n' "$*"
      printf 'RUSTC=%s\\n' "${RUSTC:-}"
      printf 'RUSTFMT=%s\\n' "${RUSTFMT:-}"
      printf 'rustfmt=%s\\n' "$(command -v rustfmt)"
    } >> "$CARGO_LOG"
    """)


class CargoQualityTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        tmp = Path(self._tmp.name)
        self.bin = tmp / "toolchain/bin"
        self.bin.mkdir(parents=True)
        for tool in ("cargo", "rustc", "rustfmt"):
            path = self.bin / tool
            path.write_text(FAKE_CARGO if tool == "cargo" else "#!/bin/sh\nexit 0\n")
            path.chmod(0o755)
        self.log = tmp / "cargo.log"
        self.build = tmp / "build"
        self.build.mkdir()
        self.vendor = tmp / "vendor"
        self.vendor.mkdir()
        self.crate = tmp / "crate"
        self.crate.mkdir()

    def tearDown(self):
        self._tmp.cleanup()

    def config(self, rust: bool):
        line = "CONFIG_RUST_ENABLE=y" if rust else "# CONFIG_RUST_ENABLE is not set"
        (self.build / ".config").write_text(line + "\n")

    def run_mode(self, mode, cargo=None, vendor=None, env=None):
        argv = [sys.executable, str(SCRIPT), mode, "--build-dir", str(self.build)]
        argv += ["--cargo", str(self.bin / "cargo") if cargo is None else cargo]
        argv += ["--vendor", str(self.vendor) if vendor is None else vendor]
        argv.append(str(self.crate))
        full_env = dict(os.environ, CARGO_LOG=str(self.log), **(env or {}))
        return subprocess.run(argv, env=full_env, capture_output=True, text=True)

    def logged(self):
        if not self.log.is_file():
            return []
        return self.log.read_text().splitlines()

    def test_cargo_runs_the_pinned_rustc_and_rustfmt_whatever_the_caller_set(self):
        # quality.sh exports RUSTC and RUSTFMT of the default toolchain for the
        # standalone Rust sources; cargo must not inherit them.
        self.config(rust=True)
        for mode in ("fmt-check", "clippy"):
            with self.subTest(mode=mode):
                self.log.unlink(missing_ok=True)
                result = self.run_mode(
                    mode, env={"RUSTC": "/bin/false", "RUSTFMT": "/bin/echo"}
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                log = self.logged()
                self.assertIn(f"RUSTC={self.bin / 'rustc'}", log)
                self.assertIn(f"RUSTFMT={self.bin / 'rustfmt'}", log)
                self.assertIn(f"rustfmt={self.bin / 'rustfmt'}", log)

    def test_clippy_reads_the_vendored_sources_offline(self):
        self.config(rust=True)
        result = self.run_mode("clippy")
        self.assertEqual(result.returncode, 0, result.stderr)
        argv = next(line for line in self.logged() if line.startswith("argv="))
        self.assertIn("--offline --locked", argv)
        self.assertIn(f'source.wasmos-vendor.directory="{self.vendor}"', argv)

    def test_a_tree_with_rust_off_skips_the_crates_without_cargo(self):
        self.config(rust=False)
        for mode in ("fmt", "fmt-check", "clippy"):
            with self.subTest(mode=mode):
                result = self.run_mode(mode, cargo="", vendor="")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("RUST_ENABLE", result.stdout)
                self.assertEqual(self.logged(), [])

    def test_a_tree_with_rust_on_and_no_cargo_fails_naming_the_install(self):
        self.config(rust=True)
        result = self.run_mode("fmt-check", cargo="")
        self.assertEqual(result.returncode, 1)
        self.assertIn("rustup toolchain install", result.stderr)
        self.assertIn("RUST_ENABLE=n", result.stderr)

    def test_clippy_without_the_vendored_sources_names_the_target(self):
        self.config(rust=True)
        result = self.run_mode("clippy", vendor=str(self.vendor / "missing"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("cargo-vendor", result.stderr)
        self.assertEqual(self.logged(), [])


if __name__ == "__main__":
    unittest.main()

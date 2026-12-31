"""The vendored crates.io sources of the Cargo crates
(scripts/fetch_cargo_vendor.py, cargo_vendor in scripts/buildgen/wasmos_rules.py,
and the quality targets of the root BUILD.py).

Host-only: runs the script against a fake toolchain (a rustc that answers
--version and --print sysroot, a cargo whose `vendor` writes a marker naming
the manifests it synced) in a temporary directory, and drives cargo_vendor and
the root quality() with recording stand-ins for buildgen.Builder. Nothing is
configured, built or downloaded.
"""

import os
import runpy
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts/fetch_cargo_vendor.py"
sys.path.insert(0, str(ROOT / "scripts/buildgen"))

import toolchains  # noqa: E402
import wasmos_rules  # noqa: E402


class FakeToolchain:
    """A toolchain directory and sysroot in `base`. cargo's `vendor` appends
    a line to `calls` and writes `vendored-by.txt` (its arguments) into the
    output directory, after sleeping VENDOR_SLEEP seconds; it exits with
    VENDOR_EXIT."""

    def __init__(self, base: Path):
        self.bin = base / "toolchain/bin"
        self.bin.mkdir(parents=True)
        library = base / "sysroot/lib/rustlib/src/rust/library"
        library.mkdir(parents=True)
        (library / "Cargo.toml").write_text("[workspace]\n")
        (library / "Cargo.lock").write_text("# std lock\n")
        self.calls = base / "vendor-calls"
        self.cargo = self.bin / "cargo"
        self._tool(
            "rustc",
            f"""\
            case "$1" in
              --version) echo "rustc 1.94.0 (4a4ef493e 2026-03-02)" ;;
              --print) echo "{base / 'sysroot'}" ;;
            esac
            """,
        )
        self._tool(
            "cargo",
            f"""\
            [ "$1" = vendor ] || exit 0
            for a; do out="$a"; done
            echo vendor >> "{self.calls}"
            sleep "${{VENDOR_SLEEP:-0}}"
            [ "${{VENDOR_EXIT:-0}}" = 0 ] || exit "$VENDOR_EXIT"
            mkdir -p "$out"
            echo "$*" > "$out/vendored-by.txt"
            """,
        )

    def _tool(self, name, body):
        path = self.bin / name
        path.write_text("#!/bin/sh\n" + textwrap.dedent(body))
        path.chmod(0o755)

    def vendor_calls(self) -> int:
        return len(self.calls.read_text().splitlines()) if self.calls.exists() else 0


class VendorScriptTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.tc = FakeToolchain(self.base)
        self.cache = self.base / "checkout/.cache/cargo-vendor"
        self.crate_a = self.crate("a", "lock a")
        self.crate_b = self.crate("b", "lock b")

    def tearDown(self):
        self._tmp.cleanup()

    def crate(self, name, lock):
        path = self.base / "crates" / name
        path.mkdir(parents=True)
        (path / "Cargo.toml").write_text(f'[package]\nname = "{name}"\n')
        (path / "Cargo.lock").write_text(lock + "\n")
        return path

    def argv(self, build, crate):
        return [
            sys.executable,
            str(SCRIPT),
            "--cargo",
            str(self.tc.cargo),
            "--cache",
            str(self.cache),
            "--link",
            str(build / "cargo/vendor"),
            "--stamp",
            str(build / "cargo/vendor.stamp"),
            str(crate),
        ]

    def fill(self, build, crate, **env):
        result = subprocess.run(
            self.argv(build, crate),
            env=dict(os.environ, **env),
            capture_output=True,
            text=True,
        )
        return result

    def key(self, crate):
        result = subprocess.run(
            [
                sys.executable,
                str(SCRIPT),
                "--cargo",
                str(self.tc.cargo),
                "--print-key",
                str(crate),
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        return result.stdout.strip()

    def test_a_set_is_named_by_its_key_and_the_build_links_it(self):
        build = self.base / "build-a"
        result = self.fill(build, self.crate_a)
        self.assertEqual(result.returncode, 0, result.stderr)
        key = self.key(self.crate_a)
        link = build / "cargo/vendor"
        self.assertTrue(link.is_symlink())
        self.assertEqual(
            link.resolve(), (self.cache / f"rust-1.94.0-{key[:16]}").resolve()
        )
        self.assertIn("a/Cargo.toml", (link / "vendored-by.txt").read_text())
        self.assertIn(key, (build / "cargo/vendor.stamp").read_text())

    def test_a_filled_set_is_reused_and_the_stamp_kept(self):
        build = self.base / "build-a"
        self.assertEqual(self.fill(build, self.crate_a).returncode, 0)
        stamp = build / "cargo/vendor.stamp"
        before = stamp.stat().st_mtime_ns
        self.assertEqual(self.fill(build, self.crate_a).returncode, 0)
        self.assertEqual(self.tc.vendor_calls(), 1)
        self.assertEqual(stamp.stat().st_mtime_ns, before)

    def test_a_deleted_set_is_vendored_again(self):
        build = self.base / "build-a"
        self.assertEqual(self.fill(build, self.crate_a).returncode, 0)
        target = (build / "cargo/vendor").resolve()
        for f in target.iterdir():
            f.unlink()
        target.rmdir()
        result = self.fill(build, self.crate_a)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.tc.vendor_calls(), 2)
        self.assertTrue((build / "cargo/vendor/vendored-by.txt").is_file())

    def test_another_worktrees_lockfiles_leave_this_set_alone(self):
        # Two worktrees of one checkout share the cache; their lockfiles
        # differ, and each build keeps reading the set vendored for its own.
        build_a, build_b = self.base / "build-a", self.base / "build-b"
        self.assertEqual(self.fill(build_a, self.crate_a).returncode, 0)
        self.assertEqual(self.fill(build_b, self.crate_b).returncode, 0)
        self.assertIn(
            "a/Cargo.toml", (build_a / "cargo/vendor/vendored-by.txt").read_text()
        )
        self.assertIn(
            "b/Cargo.toml", (build_b / "cargo/vendor/vendored-by.txt").read_text()
        )
        self.assertNotEqual(
            (build_a / "cargo/vendor").resolve(), (build_b / "cargo/vendor").resolve()
        )

    def test_concurrent_fills_of_one_set_both_succeed_and_leave_one_set(self):
        builds = [self.base / "build-a", self.base / "build-b"]
        procs = [
            subprocess.Popen(
                self.argv(build, self.crate_a),
                env=dict(os.environ, VENDOR_SLEEP="0.5"),
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            for build in builds
        ]
        for proc in procs:
            _, err = proc.communicate(timeout=60)
            self.assertEqual(proc.returncode, 0, err)
        self.assertEqual(self.tc.vendor_calls(), 2)
        targets = {(b / "cargo/vendor").resolve() for b in builds}
        self.assertEqual(len(targets), 1)
        self.assertEqual(
            sorted(p.name for p in self.cache.iterdir()), [targets.pop().name]
        )

    def test_a_failed_vendor_leaves_no_set_and_no_stamp(self):
        build = self.base / "build-a"
        result = self.fill(build, self.crate_a, VENDOR_EXIT="101")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("network", result.stderr)
        self.assertEqual(list(self.cache.iterdir()) if self.cache.exists() else [], [])
        self.assertFalse((build / "cargo/vendor.stamp").exists())

    def test_the_default_crates_are_the_trees_cargo_crates(self):
        explicit = self.key_of([str(ROOT / c) for c in toolchains.CARGO_CRATES])
        self.assertEqual(self.key_of([]), explicit)

    def key_of(self, crates):
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--cargo", str(self.tc.cargo), "--print-key"]
            + crates,
            capture_output=True,
            text=True,
            check=True,
        )
        return result.stdout.strip()


class FakeConfig:
    def __init__(self, values):
        self._values = values

    def get(self, name, default=None):
        return self._values.get(name, default)

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        return self._values.get(name, False)


class RecordingBuilder:
    """The part of buildgen.Builder cargo_vendor and quality() use."""

    def __init__(self, base: Path, tools, cfg):
        self.root = ROOT
        self.out = base / "out"
        self.tools = tools
        self.cfg = FakeConfig(cfg)
        self.exports = {}
        self.edges = []
        self.aliases = {}
        self.run_targets = {}
        self.switched_off = False

    def command(self, outputs, cmd, **kwargs):
        self.edges.append((list(outputs), cmd, kwargs))

    def alias(self, name, *targets, default=False):
        self.aliases.setdefault(name, []).extend(targets)

    def run_target(self, name, cmd, deps=(), env=None, cwd=None, description=None):
        self.run_targets[name] = (list(deps), dict(env or {}))


class VendorGraphTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.tc = FakeToolchain(self.base)
        self.tools = {
            "python": sys.executable,
            "cargo": str(self.tc.cargo),
            "cargo-vendor-cache": str(self.base / "cache"),
        }

    def tearDown(self):
        self._tmp.cleanup()

    def test_the_vendor_step_runs_on_every_build(self):
        # A set deleted under a current stamp is noticed: the step depends on
        # a phony with no inputs, which ninja always considers out of date,
        # and restat keeps the cargo edges behind it from rebuilding when
        # the stamp is unchanged.
        b = RecordingBuilder(self.base, self.tools, {"RUST_ENABLE": True})
        stamp = wasmos_rules.cargo_vendor(b)
        outputs, _, kwargs = next(e for e in b.edges if stamp in e[0])
        self.assertTrue(kwargs.get("restat"))
        always = [i for i in kwargs.get("implicit", []) if b.aliases.get(str(i)) == []]
        self.assertEqual(len(always), 1, kwargs.get("implicit"))

    def test_lint_needs_no_vendor_set_when_rust_is_off(self):
        quality = runpy.run_path(str(ROOT / "BUILD.py"))["quality"]
        b = RecordingBuilder(self.base, self.tools, {"RUST_ENABLE": False})
        quality(b)
        deps, env = b.run_targets["lint"]
        self.assertEqual(b.edges, [])
        self.assertNotIn("cargo/vendor.stamp", [str(d) for d in deps])
        self.assertNotIn("CARGO_VENDOR_DIR", env)

    def test_lint_waits_for_the_vendor_set_when_rust_is_on(self):
        quality = runpy.run_path(str(ROOT / "BUILD.py"))["quality"]
        b = RecordingBuilder(self.base, self.tools, {"RUST_ENABLE": True})
        quality(b)
        deps, env = b.run_targets["lint"]
        self.assertIn("cargo/vendor.stamp", [str(d) for d in deps])
        self.assertEqual(env["CARGO_VENDOR_DIR"], b.out / "cargo/vendor")


if __name__ == "__main__":
    unittest.main()

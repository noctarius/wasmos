"""scripts/warp_aot_cached.py: the content-addressed cache the build runs
warp_aot through.

Host-only: warp_aot is replaced by a small script that writes an output derived
from its input and flags, the sidecar beside it, and one line per run into a
log, so a test counts the compiles. Each test runs the wrapper the way the
Ninja edge does, as a command with WASMOS_AOT_CACHE_DIR in its environment.
"""

import os
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WRAPPER = ROOT / "scripts" / "warp_aot_cached.py"

sys.path.insert(0, str(ROOT / "scripts"))

import warp_aot_cached  # noqa: E402

# The stand-in compiler: the last two arguments are the input and the output,
# like warp_aot's. `$TAG` plays the host-call table tag the real tool embeds.
_FAKE_TOOL = """#!/bin/sh
TAG={tag}
for last; do prev=$in; in=$last; done
out=$in; in=$prev
echo "run $*" >> "{log}"
{delay}
{{ echo "compiled tag=$TAG args=$#"; cat "$in"; }} > "$out" || exit 1
echo "$TAG" > "$out.abi"
exit {rc}
"""


class WarpAotCacheTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.cache = self.tmp / "cache"
        self.log = self.tmp / "runs.log"
        self.tool = self._tool("0x11111111")
        self.wasm = self.tmp / "m.wasm"
        self.wasm.write_bytes(b"\0asm module one")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _tool(self, tag: str, name: str = "warp_aot", rc: int = 0, delay: str = ""):
        path = self.tmp / name
        path.write_text(_FAKE_TOOL.format(tag=tag, log=self.log, rc=rc, delay=delay))
        path.chmod(path.stat().st_mode | stat.S_IXUSR)
        return path

    def _runs(self) -> int:
        return len(self.log.read_text().splitlines()) if self.log.exists() else 0

    def _aot(self, out: str, *flags: str, tool=None, wasm=None, env=None):
        """Run the wrapper into a fresh output directory `out`; returns the
        completed process and the .warpbin path."""
        outdir = self.tmp / out
        outdir.mkdir(exist_ok=True)
        warpbin = outdir / "m.warpbin"
        environ = dict(os.environ, WASMOS_AOT_CACHE_DIR=str(self.cache))
        environ.pop("WASMOS_AOT_CACHE_MAX_AGE_DAYS", None)
        environ.update(env or {})
        proc = subprocess.run(
            [
                sys.executable,
                str(WRAPPER),
                str(tool or self.tool),
                *flags,
                str(wasm or self.wasm),
                str(warpbin),
            ],
            env=environ,
            capture_output=True,
            text=True,
        )
        return proc, warpbin

    def _entries(self) -> list[str]:
        return sorted(
            p.name
            for p in self.cache.iterdir()
            if p.name != warp_aot_cached.SWEEP_STAMP
        )

    def test_a_miss_compiles_and_stores_both_outputs(self) -> None:
        proc, warpbin = self._aot("a")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self._runs(), 1)
        self.assertIn(b"module one", warpbin.read_bytes())
        self.assertEqual(Path(f"{warpbin}.abi").read_text(), "0x11111111\n")
        key = warp_aot_cached.cache_key(self.tool, [], self.wasm)
        self.assertEqual(self._entries(), [f"{key}.warpbin", f"{key}.warpbin.abi"])
        self.assertEqual(
            (self.cache / f"{key}.warpbin").read_bytes(), warpbin.read_bytes()
        )

    def test_a_hit_copies_both_outputs_and_runs_no_compiler(self) -> None:
        _, first = self._aot("a")
        proc, second = self._aot("b")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self._runs(), 1)
        self.assertEqual(second.read_bytes(), first.read_bytes())
        self.assertEqual(
            Path(f"{second}.abi").read_bytes(), Path(f"{first}.abi").read_bytes()
        )

    def test_a_hit_does_not_depend_on_the_paths(self) -> None:
        self._aot("a")
        moved_tool = self.tmp / "elsewhere-warp_aot"
        moved_tool.write_bytes(self.tool.read_bytes())
        moved_tool.chmod(self.tool.stat().st_mode)
        moved_wasm = self.tmp / "renamed.wasm"
        moved_wasm.write_bytes(self.wasm.read_bytes())
        proc, _ = self._aot("b", tool=moved_tool, wasm=moved_wasm)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self._runs(), 1)

    def test_a_changed_module_misses(self) -> None:
        self._aot("a")
        other = self.tmp / "other.wasm"
        other.write_bytes(b"\0asm module two")
        _, warpbin = self._aot("b", wasm=other)
        self.assertEqual(self._runs(), 2)
        self.assertIn(b"module two", warpbin.read_bytes())

    def test_a_changed_flag_misses(self) -> None:
        _, plain = self._aot("a")
        _, member = self._aot("b", "--link-set-member")
        self.assertEqual(self._runs(), 2)
        self.assertNotEqual(plain.read_bytes(), member.read_bytes())
        # Each flag list keeps its own entry.
        _, again = self._aot("c", "--link-set-member")
        _, plain_again = self._aot("d")
        self.assertEqual(self._runs(), 2)
        self.assertEqual(again.read_bytes(), member.read_bytes())
        self.assertEqual(plain_again.read_bytes(), plain.read_bytes())

    def test_the_cpu_feature_set_is_part_of_the_key(self) -> None:
        """An LSE binary and a baseline binary of one module are two entries
        (warp_aot --cpu-features), so a tree that changes
        WASMOS_WARP_AOT_ARM64_LSE never copies the other one's code."""
        self._aot("a")
        _, lse = self._aot("b", "--cpu-features", "lse")
        self._aot("c", "--cpu-features", "none")
        self.assertEqual(self._runs(), 3)
        self.assertEqual(len(self._entries()), 6)
        _, lse_again = self._aot("d", "--cpu-features", "lse")
        self.assertEqual(self._runs(), 3)
        self.assertEqual(lse_again.read_bytes(), lse.read_bytes())

    def test_flag_boundaries_are_part_of_the_key(self) -> None:
        key = warp_aot_cached.cache_key
        self.assertNotEqual(
            key(self.tool, ["--a", "b"], self.wasm),
            key(self.tool, ["--a b"], self.wasm),
        )
        self.assertNotEqual(
            key(self.tool, ["--a", "--b"], self.wasm),
            key(self.tool, ["--b", "--a"], self.wasm),
        )

    def test_a_changed_tool_misses(self) -> None:
        self._aot("a")
        rebuilt = self._tool("0x22222222", name="warp_aot-rebuilt")
        proc, warpbin = self._aot("b", tool=rebuilt)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self._runs(), 2)
        self.assertEqual(Path(f"{warpbin}.abi").read_text(), "0x22222222\n")

    def test_a_failed_compile_fails_the_step_and_stores_nothing(self) -> None:
        failing = self._tool("0x33333333", name="warp_aot-failing", rc=3)
        proc, _ = self._aot("a", tool=failing)
        self.assertEqual(proc.returncode, 3)
        self.assertFalse(self.cache.exists() and self._entries())

    def test_an_empty_cache_dir_setting_turns_the_cache_off(self) -> None:
        for out in ("a", "b"):
            proc, warpbin = self._aot(out, env={"WASMOS_AOT_CACHE_DIR": ""})
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertTrue(warpbin.is_file())
        self.assertEqual(self._runs(), 2)
        self.assertFalse(self.cache.exists())

    def test_an_unusable_cache_dir_still_compiles(self) -> None:
        blocker = self.tmp / "not-a-directory"
        blocker.write_text("")
        proc, warpbin = self._aot("a", env={"WASMOS_AOT_CACHE_DIR": str(blocker)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("is not cached", proc.stderr)
        self.assertTrue(warpbin.is_file())

    def test_half_an_entry_is_a_miss(self) -> None:
        """The .warpbin is stored last: a store interrupted between the two
        files leaves the sidecar alone, which is no entry."""
        self._aot("a")
        key = warp_aot_cached.cache_key(self.tool, [], self.wasm)
        (self.cache / f"{key}.warpbin").unlink()
        proc, warpbin = self._aot("b")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self._runs(), 2)
        self.assertTrue(warpbin.is_file())
        self.assertEqual(self._entries(), [f"{key}.warpbin", f"{key}.warpbin.abi"])

    def test_parallel_stores_of_one_key_leave_one_complete_entry(self) -> None:
        """Jobs of several build directories that miss on the same module at
        once each compile, and each renames a complete file into place: the
        entry is whole and no temporary file stays behind."""
        slow = self._tool("0x11111111", name="warp_aot-slow", delay="sleep 0.2")
        with ThreadPoolExecutor(max_workers=8) as pool:
            results = list(
                pool.map(lambda i: self._aot(f"par{i}", tool=slow), range(8))
            )
        contents = set()
        for proc, warpbin in results:
            self.assertEqual(proc.returncode, 0, proc.stderr)
            contents.add(warpbin.read_bytes())
            self.assertEqual(
                sorted(p.name for p in warpbin.parent.iterdir()),
                ["m.warpbin", "m.warpbin.abi"],
            )
        self.assertEqual(len(contents), 1)
        key = warp_aot_cached.cache_key(slow, [], self.wasm)
        self.assertEqual(self._entries(), [f"{key}.warpbin", f"{key}.warpbin.abi"])
        self.assertEqual((self.cache / f"{key}.warpbin").read_bytes(), contents.pop())

    def test_a_store_never_exposes_a_partial_entry(self) -> None:
        """A reader that polls the entry while it is stored sees it absent or
        complete, never short."""
        payload = os.urandom(8 << 20)
        out = self.tmp / "big.warpbin"
        out.write_bytes(payload)
        Path(f"{out}.abi").write_text("0x11111111\n")
        entry = self.cache / "k.warpbin"
        seen = []

        def poll() -> None:
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                try:
                    size = entry.stat().st_size
                except OSError:
                    continue
                seen.append(size)
                return

        with ThreadPoolExecutor(max_workers=1) as pool:
            reader = pool.submit(poll)
            warp_aot_cached.store(self.cache, "k", out)
            reader.result()
        self.assertEqual(seen, [len(payload)])
        self.assertEqual(self._entries(), ["k.warpbin", "k.warpbin.abi"])

    def test_the_sweep_deletes_entries_unused_past_the_age_limit(self) -> None:
        self._aot("a")
        key = warp_aot_cached.cache_key(self.tool, [], self.wasm)
        day = 24 * 60 * 60
        old = time.time() - 40 * day
        stale = [self.cache / "stale.warpbin", self.cache / "stale.warpbin.abi"]
        abandoned = self.cache / f"{warp_aot_cached.TMP_PREFIX}abandoned"
        for path in (*stale, abandoned):
            path.write_text("x")
            os.utime(path, (old, old))
        # A sweep within a day of the last one does nothing.
        warp_aot_cached.sweep(self.cache, 30 * day)
        self.assertTrue(stale[0].exists())
        warp_aot_cached.sweep(self.cache, 30 * day, now=time.time() + 2 * day)
        self.assertEqual(self._entries(), [f"{key}.warpbin", f"{key}.warpbin.abi"])

    def test_a_hit_renews_its_entry(self) -> None:
        self._aot("a")
        key = warp_aot_cached.cache_key(self.tool, [], self.wasm)
        day = 24 * 60 * 60
        old = time.time() - 40 * day
        for name in self._entries():
            os.utime(self.cache / name, (old, old))
        self._aot("b")
        self.assertEqual(self._runs(), 1)
        warp_aot_cached.sweep(self.cache, 30 * day, now=time.time() + 2 * day)
        self.assertEqual(self._entries(), [f"{key}.warpbin", f"{key}.warpbin.abi"])

    def test_age_limit_zero_keeps_everything(self) -> None:
        self.assertEqual(
            warp_aot_cached.max_age_from_env({"WASMOS_AOT_CACHE_MAX_AGE_DAYS": "0"}), 0
        )
        self.assertEqual(
            warp_aot_cached.max_age_from_env({}),
            warp_aot_cached.DEFAULT_MAX_AGE_DAYS * 24 * 60 * 60,
        )
        self.cache.mkdir()
        old = time.time() - 400 * 24 * 60 * 60
        kept = self.cache / "old.warpbin"
        kept.write_text("x")
        os.utime(kept, (old, old))
        warp_aot_cached.sweep(self.cache, 0)
        self.assertTrue(kept.exists())

    def test_the_default_directory_is_the_checkouts_cache(self) -> None:
        self.assertEqual(
            warp_aot_cached.cache_dir_from_env({}),
            warp_aot_cached.default_cache_dir(ROOT),
        )
        self.assertIsNone(
            warp_aot_cached.cache_dir_from_env({"WASMOS_AOT_CACHE_DIR": ""})
        )

    def _checkout_with_worktree(self):
        """A main tree with a real .git directory and a linked worktree whose
        .git file names a gitdir whose commondir leads back to it."""
        main = self.tmp / "main"
        gitdir = main / ".git" / "worktrees" / "wt"
        gitdir.mkdir(parents=True)
        (gitdir / "commondir").write_text("../..\n")
        linked = main / ".claude" / "worktrees" / "wt"
        linked.mkdir(parents=True)
        (linked / ".git").write_text(f"gitdir: {gitdir}\n")
        return main, linked

    def test_a_linked_worktree_shares_the_main_trees_cache(self) -> None:
        main, linked = self._checkout_with_worktree()
        expected = main.resolve() / ".cache" / "warp_aot"
        self.assertEqual(warp_aot_cached.default_cache_dir(linked), expected)
        self.assertEqual(warp_aot_cached.default_cache_dir(main).resolve(), expected)

    def test_a_tree_without_a_worktree_link_keeps_its_own_cache(self) -> None:
        plain = self.tmp / "plain"
        plain.mkdir()
        self.assertEqual(
            warp_aot_cached.default_cache_dir(plain), plain / ".cache" / "warp_aot"
        )


class WarpAotCacheImportTest(unittest.TestCase):
    """Regression: #799. The wrapper imports in a process that has already
    imported scripts/buildgen/buildgen.py as `buildgen`, the state the
    host-tools battery leaves after its buildgen suites."""

    def test_imports_after_buildgen_module(self) -> None:
        code = (
            "import sys\n"
            f"sys.path[:0] = [{str(ROOT / 'scripts')!r}, {str(ROOT / 'scripts' / 'buildgen')!r}]\n"
            "import buildgen\n"
            "import warp_aot_cached\n"
            "print(warp_aot_cached.checkout_root.__name__)\n"
        )
        result = subprocess.run(
            [sys.executable, "-c", code], capture_output=True, text=True, cwd=ROOT
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), "checkout_root")


if __name__ == "__main__":
    unittest.main()

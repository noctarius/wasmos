"""The CI matrix tests/batteries.json yields, and the runtime-axis checks
--verify-batteries applies to it, no QEMU.

scripts/run_unittest_suite.py turns the manifest into one cell per QEMU battery
per (arch, runtime) whose tier runs it: a full-tier runtime runs every QEMU
battery, a compat-tier runtime only those marked compat_tier. The manifests
here are synthetic, so the tests pin the contract rather than the current
battery list.
"""

import os
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "scripts"))

import run_unittest_suite as suite  # noqa: E402


def manifest(runtimes, batteries):
    return {
        "arches": [{"name": "x86_64", "runtimes": runtimes}],
        "batteries": batteries,
    }


CORE = {"name": "core", "needs_qemu": True, "compat_tier": True, "files": []}
HEAVY = {"name": "heavy", "needs_qemu": True, "files": []}
HOST = {"name": "host", "needs_qemu": False, "files": []}
FULL = {"defconfig": "x86_64_warp_smp", "tier": "full"}
COMPAT = {"defconfig": "x86_64_wasm3_smp", "tier": "compat"}


def cells_of(m):
    return {(c["battery"], c.get("runtime")) for c in suite.matrix_cells(m)}


class MatrixCells(unittest.TestCase):
    def test_compat_runtime_runs_only_compat_batteries(self):
        self.assertEqual(
            cells_of(manifest([FULL, COMPAT], [CORE, HEAVY, HOST])),
            {
                ("core", "x86_64_warp_smp"),
                ("core", "x86_64_wasm3_smp"),
                ("heavy", "x86_64_warp_smp"),
                ("host", None),
            },
        )

    def test_bare_runtime_name_is_full_tier(self):
        self.assertEqual(
            cells_of(manifest(["x86_64_warp_smp"], [HEAVY])),
            {("heavy", "x86_64_warp_smp")},
        )

    def test_no_runtimes_means_one_cell_per_battery(self):
        self.assertEqual(
            cells_of(manifest([], [CORE, HEAVY])), {("core", None), ("heavy", None)}
        )


A64_FULL = {"defconfig": "aarch64_warp_smp", "tier": "full"}


def two_arch_manifest(self_hosted):
    return {
        "arches": [
            {"name": "x86_64", "runtimes": [FULL]},
            {"name": "aarch64", "runtimes": [A64_FULL]},
        ],
        "self_hosted": self_hosted,
        "batteries": [CORE, HEAVY, HOST],
    }


class SelfHostedCells(unittest.TestCase):
    """self_hosted moves named QEMU cells to the self-hosted KVM runners; the
    matrix marks exactly those, and --verify-batteries refuses an entry that
    could not run there accelerated."""

    def test_listed_cell_is_marked_and_no_other(self):
        cells = suite.matrix_cells(
            two_arch_manifest([{"battery": "heavy", "runtime": "aarch64_warp_smp"}])
        )
        marked = {(c["battery"], c["runtime"]) for c in cells if c.get("self_hosted")}
        self.assertEqual(marked, {("heavy", "aarch64_warp_smp")})
        self.assertTrue(
            all("self_hosted" in c for c in cells if c.get("runtime")), cells
        )

    def test_manifest_without_list_marks_nothing(self):
        cells = suite.matrix_cells(manifest([FULL], [CORE]))
        self.assertFalse(any(c.get("self_hosted") for c in cells), cells)

    def test_valid_list_passes(self):
        m = two_arch_manifest([{"battery": "core", "runtime": "aarch64_warp_smp"}])
        self.assertEqual(suite.verify_self_hosted(m), [])

    def test_unknown_cell_is_refused(self):
        m = two_arch_manifest([{"battery": "nope", "runtime": "aarch64_warp_smp"}])
        found = suite.verify_self_hosted(m)
        self.assertTrue(any("no QEMU cell" in p for p in found), found)

    def test_host_battery_is_refused(self):
        m = two_arch_manifest([{"battery": "host", "runtime": "aarch64_warp_smp"}])
        self.assertTrue(suite.verify_self_hosted(m))

    def test_x86_cell_is_refused(self):
        m = two_arch_manifest([{"battery": "core", "runtime": "x86_64_warp_smp"}])
        found = suite.verify_self_hosted(m)
        self.assertTrue(any("x86_64 cell" in p for p in found), found)

    def test_duplicate_and_malformed_entries_are_refused(self):
        entry = {"battery": "core", "runtime": "aarch64_warp_smp"}
        self.assertTrue(suite.verify_self_hosted(two_arch_manifest([entry, entry])))
        self.assertTrue(
            suite.verify_self_hosted(two_arch_manifest([dict(entry, runner="pi")]))
        )


class VerifyAxes(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        for name in ("x86_64_warp_smp", "x86_64_wasm3_smp"):
            with open(os.path.join(self.tmp.name, f"{name}_defconfig"), "w"):
                pass

    def tearDown(self):
        self.tmp.cleanup()

    def problems(self, m):
        return suite.verify_axes(m, self.tmp.name)

    def test_consistent_manifest_passes(self):
        self.assertEqual(
            self.problems(manifest([FULL, COMPAT], [CORE, HEAVY, HOST])), []
        )

    def test_arch_without_full_runtime_is_refused(self):
        found = self.problems(manifest([COMPAT], [CORE, HEAVY]))
        self.assertTrue(any("no full-tier runtime" in p for p in found), found)

    def test_unknown_tier_is_refused(self):
        bad = {"defconfig": "x86_64_warp_smp", "tier": "fast"}
        found = self.problems(manifest([bad], [CORE]))
        self.assertTrue(any("tier 'fast'" in p for p in found), found)

    def test_missing_defconfig_is_refused(self):
        bad = {"defconfig": "x86_64_nope_smp", "tier": "full"}
        found = self.problems(manifest([bad], [CORE]))
        self.assertTrue(any("x86_64_nope_smp_defconfig" in p for p in found), found)

    def test_misspelled_battery_key_is_refused(self):
        """A key the manifest does not know -- "compatTier" for compat_tier --
        would silently drop the battery from every compat runtime."""
        typo = {"name": "core", "needs_qemu": True, "compatTier": True, "files": []}
        self.assertTrue(self.problems(manifest([FULL, COMPAT], [typo, HEAVY])))

    def test_compat_runtime_without_battery_is_refused(self):
        """A compat runtime no battery runs on would make its CI jobs vanish
        instead of fail."""
        self.assertTrue(self.problems(manifest([FULL, COMPAT], [HEAVY, HOST])))

    def test_defconfig_of_another_arch_is_refused(self):
        with open(os.path.join(self.tmp.name, "aarch64_warp_smp_defconfig"), "w"):
            pass
        other = {"defconfig": "aarch64_warp_smp", "tier": "full"}
        self.assertTrue(self.problems(manifest([other], [CORE, HEAVY])))

    def test_non_boolean_compat_tier_is_refused(self):
        odd = {"name": "core", "needs_qemu": True, "compat_tier": "yes", "files": []}
        self.assertTrue(self.problems(manifest([FULL, COMPAT], [odd, HEAVY])))

    def test_compat_tier_on_host_battery_is_refused(self):
        host = dict(HOST, compat_tier=True)
        found = self.problems(manifest([FULL], [host]))
        self.assertTrue(any("boots nothing" in p for p in found), found)


if __name__ == "__main__":
    unittest.main()

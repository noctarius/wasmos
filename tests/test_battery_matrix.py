"""The CI matrix tests/batteries.json yields, and the runtime-axis checks
--verify-batteries applies to it, no QEMU.

scripts/run_unittest_suite.py turns the manifest into one cell per QEMU battery
per (arch, runtime), and one per host battery. The manifests here are
synthetic, so the tests pin the contract rather than the current battery list.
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


CORE = {"name": "core", "needs_qemu": True, "files": []}
HEAVY = {"name": "heavy", "needs_qemu": True, "files": []}
HOST = {"name": "host", "needs_qemu": False, "files": []}
WARP = "x86_64_warp_smp"
SECOND = "x86_64_warp_single"


def cells_of(m):
    return {(c["battery"], c.get("runtime")) for c in suite.matrix_cells(m)}


class MatrixCells(unittest.TestCase):
    def test_every_runtime_runs_every_qemu_battery(self):
        self.assertEqual(
            cells_of(manifest([WARP, SECOND], [CORE, HEAVY, HOST])),
            {
                ("core", "x86_64_warp_smp"),
                ("core", "x86_64_warp_single"),
                ("heavy", "x86_64_warp_smp"),
                ("heavy", "x86_64_warp_single"),
                ("host", None),
            },
        )

    def test_no_runtimes_means_one_cell_per_battery(self):
        self.assertEqual(
            cells_of(manifest([], [CORE, HEAVY])), {("core", None), ("heavy", None)}
        )

    def test_qemu_cells_are_listed_architecture_by_architecture(self):
        """CI queues cells in matrix order; the first-listed architecture's
        cells all come before the next one's, so the slow architecture,
        listed first in the manifest, starts first when runners run short."""
        m = {
            "arches": [
                {"name": "aarch64", "runtimes": ["aarch64_warp_smp"]},
                {"name": "x86_64", "runtimes": [WARP]},
            ],
            "batteries": [CORE, HOST, HEAVY],
        }
        qemu = [
            (c["arch"], c["battery"]) for c in suite.matrix_cells(m) if c["needs_qemu"]
        ]
        self.assertEqual(
            qemu,
            [
                ("aarch64", "core"),
                ("aarch64", "heavy"),
                ("x86_64", "core"),
                ("x86_64", "heavy"),
            ],
        )


A64_WARP = "aarch64_warp_smp"


def two_arch_manifest(self_hosted):
    return {
        "arches": [
            {"name": "x86_64", "runtimes": [WARP]},
            {"name": "aarch64", "runtimes": [A64_WARP]},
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
        cells = suite.matrix_cells(manifest([WARP], [CORE]))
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
        for name in (WARP, SECOND):
            with open(os.path.join(self.tmp.name, f"{name}_defconfig"), "w"):
                pass

    def tearDown(self):
        self.tmp.cleanup()

    def problems(self, m):
        return suite.verify_axes(m, self.tmp.name)

    def test_consistent_manifest_passes(self):
        self.assertEqual(
            self.problems(manifest([WARP, SECOND], [CORE, HEAVY, HOST])), []
        )

    def test_runtime_that_is_not_a_bare_name_is_refused(self):
        """A runtime object -- such as the retired {"defconfig", "tier"} form --
        is refused rather than read, and yields no matrix cell."""
        old = {"defconfig": WARP, "tier": "full"}
        found = self.problems(manifest([old], [CORE]))
        self.assertTrue(any("not a bare defconfig name" in p for p in found), found)
        self.assertEqual(cells_of(manifest([old], [CORE])), set())

    def test_missing_defconfig_is_refused(self):
        found = self.problems(manifest(["x86_64_nope_smp"], [CORE]))
        self.assertTrue(any("x86_64_nope_smp_defconfig" in p for p in found), found)

    def test_unknown_battery_key_is_refused(self):
        """A key the manifest does not know -- a typo, or the retired
        compat_tier -- is refused instead of ignored."""
        typo = {"name": "core", "needsQemu": True, "needs_qemu": True, "files": []}
        self.assertTrue(self.problems(manifest([WARP], [typo, HEAVY])))
        retired = dict(CORE, compat_tier=True)
        found = self.problems(manifest([WARP], [retired, HEAVY]))
        self.assertTrue(any("compat_tier" in p for p in found), found)

    def test_defconfig_of_another_arch_is_refused(self):
        with open(os.path.join(self.tmp.name, "aarch64_warp_smp_defconfig"), "w"):
            pass
        self.assertTrue(self.problems(manifest([A64_WARP], [CORE, HEAVY])))


if __name__ == "__main__":
    unittest.main()

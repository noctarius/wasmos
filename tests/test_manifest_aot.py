"""The build's reading of a manifest's `aot` setting (scripts/buildgen/wasmos_rules.py).

Host-only: calls the build helper that decides whether a package gets an AOT
binary, against temporary manifests and against every manifest in the tree.
Nothing is generated or built.
"""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts" / "buildgen"))

import wasmos_rules  # noqa: E402


def manifest_aot(text: str):
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "linker.metadata"
        path.write_text(text)
        return wasmos_rules._manifest_aot(path)


class ManifestIconsTest(unittest.TestCase):
    """The icons a package's [app] table names are inputs of its .wap, so
    editing an icon repacks the app."""

    def test_app_and_launcher_icons_resolve_beside_the_manifest(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "linker.metadata"
            path.write_text(
                '[package]\nname = "x"\n[app]\ndisplay_name = "X"\n'
                'icon = "ic/a.svg"\n[[app.launcher]]\nargs = []\n'
                '[[app.launcher]]\nargs = ["-n"]\nicon = "ic/b.svg"\n'
                '[[app.launcher]]\nargs = ["-m"]\nicon = "ic/a.svg"\n'
            )
            self.assertEqual(
                wasmos_rules._manifest_icons(path),
                [Path(td) / "ic/a.svg", Path(td) / "ic/b.svg"],
            )

    def test_a_package_without_icons_has_none(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "linker.metadata"
            path.write_text('[package]\nname = "x"\n[app]\ndisplay_name = "X"\n')
            self.assertEqual(wasmos_rules._manifest_icons(path), [])
            path.write_text('[package]\nname = "x"\n')
            self.assertEqual(wasmos_rules._manifest_icons(path), [])


class ManifestAotTest(unittest.TestCase):
    def test_package_table_setting_is_read(self):
        self.assertIs(manifest_aot('[package]\nname = "x"\naot = true\n'), True)
        self.assertIs(manifest_aot('[package]\nname = "x"\naot = false\n'), False)
        self.assertEqual(manifest_aot('[package]\nname = "x"\naot = "all"\n'), "all")
        self.assertIs(manifest_aot('[package]\nname = "x"\n'), False)

    def test_top_level_aot_stops_generation(self):
        """Regression: 2026-12-01-aot-top-level-ignored -- the build read `aot`
        only from [package], and 38 manifests (every driver and service) set it
        above [package]. Their packages silently shipped without AOT code, so
        WARP compiled each one at every spawn: kernel entry to CLI under TCG
        went from ~12 s to ~24 s. A misplaced key must stop the generation, not
        mean "no AOT"."""
        with self.assertRaises(SystemExit):
            manifest_aot('version = 1\naot = true\n\n[package]\nname = "x"\n')

    def test_every_tree_manifest_is_accepted(self):
        files = subprocess.run(
            ["git", "ls-files", "*linker.metadata"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        ).stdout.split()
        self.assertGreater(len(files), 0)
        for rel in files:
            with self.subTest(manifest=rel):
                try:
                    wasmos_rules._manifest_aot(ROOT / rel)
                except SystemExit as e:
                    self.fail(str(e))


if __name__ == "__main__":
    unittest.main()

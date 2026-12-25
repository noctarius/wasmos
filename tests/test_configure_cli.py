"""configure's command line and the source-root compile_commands.json link.

Host-only: loads ./configure as a module and exercises its argument parsing and
update_ide_link() against a temporary source root. Nothing is generated or
built.
"""

import importlib.machinery
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def load_configure():
    loader = importlib.machinery.SourceFileLoader(
        "wasmos_configure", str(ROOT / "configure")
    )
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


configure = load_configure()


class ConfigurePositionalsTest(unittest.TestCase):
    def setUp(self):
        self._cwd = os.getcwd()
        os.chdir(ROOT)

    def tearDown(self):
        os.chdir(self._cwd)

    def test_two_positionals_are_builddir_and_defconfig(self):
        _, args = configure.parse_args(["out/x", "configs/x86_64_warp_smp_defconfig"])
        self.assertEqual(args.builddir, Path("out/x"))
        self.assertEqual(args.defconfig, Path("configs/x86_64_warp_smp_defconfig"))

    def test_lone_defconfig_configures_default_builddir(self):
        _, args = configure.parse_args(["configs/x86_64_warp_smp_defconfig"])
        self.assertEqual(args.builddir, configure.DEFAULT_BUILDDIR)
        self.assertEqual(args.defconfig, Path("configs/x86_64_warp_smp_defconfig"))

    def test_lone_directory_is_builddir(self):
        _, args = configure.parse_args(["out/x"])
        self.assertEqual(args.builddir, Path("out/x"))
        self.assertIsNone(args.defconfig)

    def test_no_positionals_configures_default_builddir(self):
        _, args = configure.parse_args([])
        self.assertEqual(args.builddir, configure.DEFAULT_BUILDDIR)
        self.assertIsNone(args.defconfig)

    def test_option_between_positionals(self):
        # Regression: 2026-11-22-configure-intermixed-positionals
        # `./configure <dir> --reseed <defconfig>` was accepted before the build
        # directory became optional; afterwards the defconfig after the option
        # was rejected as an unrecognized argument, so documented reseed
        # invocations stopped working.
        _, args = configure.parse_args(
            ["out/x", "--reseed", "configs/x86_64_warp_smp_defconfig"]
        )
        self.assertEqual(args.builddir, Path("out/x"))
        self.assertEqual(args.defconfig, Path("configs/x86_64_warp_smp_defconfig"))
        self.assertTrue(args.reseed)

    def test_existing_builddir_named_like_a_defconfig(self):
        # Regression: 2026-11-22-configure-defconfig-named-builddir
        # A lone existing build directory whose name ends in "defconfig" was
        # taken for a defconfig. build.ninja's regeneration command passes the
        # build directory alone, so such a tree regenerated out/default instead
        # of itself.
        with tempfile.TemporaryDirectory() as tmp:
            builddir = Path(tmp) / "custom_defconfig"
            builddir.mkdir()
            _, args = configure.parse_args(["--regen", str(builddir)])
        self.assertEqual(args.builddir, builddir)
        self.assertIsNone(args.defconfig)


class FragmentTest(unittest.TestCase):
    """Kconfig fragments merged onto a defconfig or an existing .config,
    resolved against the tree's Kconfig before they replace .config."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name).resolve()
        self.dotconfig = self.dir / ".config"
        self.defconfig = ROOT / "configs/x86_64_warp_smp_defconfig"

    def tearDown(self):
        self._tmp.cleanup()

    def fragment(self, name, text):
        path = self.dir / name
        path.write_text(text)
        return path

    def merge(self, *fragments, sets=(), base=None):
        assignments = [a for f in fragments for a in configure.read_fragment(f)]
        assignments += [configure.parse_set(s) for s in sets]
        base = base if base is not None else self.defconfig.read_text()
        configure.write_config(self.dotconfig, base, assignments)
        return self.dotconfig.read_text().splitlines()

    def test_fragment_syntax(self):
        frag = self.fragment(
            "f.config",
            "# a comment\n\nCONFIG_WASMOS_TRACE=y\n"
            "# CONFIG_WASMOS_GAMES_IMAGE is not set\n"
            'CONFIG_WASMOS_CMDLINE_EXTRA="a b"\n',
        )
        self.assertEqual(
            [(n, v) for _, n, v in configure.read_fragment(frag)],
            [
                ("WASMOS_TRACE", "y"),
                ("WASMOS_GAMES_IMAGE", "n"),
                ("WASMOS_CMDLINE_EXTRA", '"a b"'),
            ],
        )
        bad = self.fragment("bad.config", "WASMOS_TRACE=y\n")
        with self.assertRaises(SystemExit) as refused:
            configure.read_fragment(bad)
        self.assertIn("bad.config:1", str(refused.exception))

    def test_name_resolves_under_configs_fragments(self):
        self.assertEqual(
            configure.resolve_fragment("sched-stress"),
            ROOT / "configs/fragments/sched-stress.config",
        )
        own = self.fragment("own.config", "CONFIG_WASMOS_TRACE=y\n")
        self.assertEqual(configure.resolve_fragment(str(own)), own)
        with self.assertRaises(SystemExit) as refused:
            configure.resolve_fragment("no-such-fragment")
        self.assertIn("sched-stress", str(refused.exception))

    def test_fragments_merge_onto_the_defconfig(self):
        lines = self.merge(
            configure.resolve_fragment("sched-stress"),
            configure.resolve_fragment("no-games"),
        )
        self.assertIn("CONFIG_WASMOS_SCHED_SMP_STRESS=y", lines)
        self.assertIn("# CONFIG_WASMOS_GAMES_IMAGE is not set", lines)
        # The defconfig's own choices survive the merge.
        self.assertIn("CONFIG_WASMOS_WASM_RUNTIME_WARP=y", lines)
        self.assertIn("CONFIG_WASMOS_SMP=y", lines)

    def test_later_assignment_wins(self):
        on = self.fragment("on.config", "CONFIG_WASMOS_TRACE=y\n")
        off = self.fragment("off.config", "# CONFIG_WASMOS_TRACE is not set\n")
        self.assertIn("# CONFIG_WASMOS_TRACE is not set", self.merge(on, off))
        self.assertIn("CONFIG_WASMOS_TRACE=y", self.merge(off, on))
        self.assertIn(
            "# CONFIG_WASMOS_TRACE is not set", self.merge(on, sets=["WASMOS_TRACE=n"])
        )

    def test_fragment_selects_a_choice(self):
        wasm3 = self.fragment("wasm3.config", "CONFIG_WASMOS_WASM_RUNTIME_WASM3=y\n")
        lines = self.merge(wasm3)
        self.assertIn("CONFIG_WASMOS_WASM_RUNTIME_WASM3=y", lines)
        self.assertNotIn("CONFIG_WASMOS_WASM_RUNTIME_WARP=y", lines)

    def test_fragment_merges_onto_an_existing_config(self):
        self.merge(sets=["WASMOS_TRACE=y"])
        lines = self.merge(
            configure.resolve_fragment("sched-stress"),
            base=self.dotconfig.read_text(),
        )
        self.assertIn("CONFIG_WASMOS_TRACE=y", lines)
        self.assertIn("CONFIG_WASMOS_SCHED_SMP_STRESS=y", lines)

    def test_assignment_that_does_not_hold_leaves_config_unchanged(self):
        before = "\n".join(self.merge()) + "\n"
        # WASMOS_GAMES_IMAGE depends on WASMOS_APP_DOOM: with Doom off the
        # resolved configuration cannot carry it.
        games = self.fragment(
            "games.config",
            "# CONFIG_WASMOS_APP_DOOM is not set\nCONFIG_WASMOS_GAMES_IMAGE=y\n",
        )
        for assignments in (
            [games],
            [self.fragment("unknown.config", "CONFIG_WASMOS_NO_SUCH_SYMBOL=y\n")],
            [self.fragment("unquoted.config", "CONFIG_WASMOS_CMDLINE_EXTRA=a\n")],
        ):
            with self.subTest(fragment=assignments[0].name):
                with self.assertRaises(SystemExit) as refused:
                    self.merge(*assignments, base=before)
                self.assertIn(f"{assignments[0]}:", str(refused.exception))
                self.assertEqual(self.dotconfig.read_text(), before)
                self.assertFalse((self.dir / ".config.merge").exists())
        with self.assertRaises(SystemExit) as refused:
            self.merge(games, base=before)
        self.assertIn("depends on WASMOS_APP_DOOM", str(refused.exception))

    def test_tracked_fragments_hold_on_every_smp_defconfig(self):
        for defconfig in sorted((ROOT / "configs").glob("*_smp_defconfig")):
            for fragment in sorted((ROOT / "configs/fragments").glob("*.config")):
                with self.subTest(defconfig=defconfig.name, fragment=fragment.name):
                    self.merge(fragment, base=defconfig.read_text())

    def test_fragment_option_is_repeatable(self):
        _, args = configure.parse_args(
            [
                "out/x",
                "configs/x86_64_warp_smp_defconfig",
                "--fragment",
                "sched-stress",
                "--fragment",
                "no-games",
            ]
        )
        self.assertEqual(args.fragment, ["sched-stress", "no-games"])


class RunConfigTest(unittest.TestCase):
    """scripts/run_config.sh turns `<config>+<fragment>...` into one build
    directory seeded from the defconfig and those fragments."""

    def test_plus_suffixes_become_fragments(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "configs").mkdir()
            (tmp / "configs/x_defconfig").write_text("")
            record = tmp / "configure.args"
            for tool, body in (
                ("configure", f'printf "%s\\n" "$@" > {record}\n'),
                ("ninja", "exit 0\n"),
            ):
                (tmp / tool).write_text("#!/bin/sh\n" + body)
                (tmp / tool).chmod(0o755)
            env = dict(os.environ, PATH=f"{tmp}:{os.environ['PATH']}")
            subprocess.run(
                ["sh", str(ROOT / "scripts/run_config.sh"), "x+sched-stress+no-games"],
                cwd=tmp,
                env=env,
                check=True,
            )
            self.assertEqual(
                record.read_text().splitlines(),
                [
                    "out/x+sched-stress+no-games",
                    "configs/x_defconfig",
                    "--fragment",
                    "sched-stress",
                    "--fragment",
                    "no-games",
                ],
            )


class ZigVersionTest(unittest.TestCase):
    """configure refuses a Zig outside the series the tree is written against,
    on a fresh configure and on build.ninja's own regeneration alike."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name).resolve()

    def tearDown(self):
        self._tmp.cleanup()

    def fake_zig(self, version):
        zig = self.dir / f"zig-{version}"
        zig.write_text(f"#!/bin/sh\necho {version}\n")
        zig.chmod(0o755)
        return str(zig)

    def test_series_is_accepted_and_others_refused(self):
        configure.toolchains.check_zig_version(self.fake_zig("0.17.1"))
        with self.assertRaises(SystemExit) as refused:
            configure.toolchains.check_zig_version(self.fake_zig("0.15.2"))
        self.assertIn("0.15.2", str(refused.exception))

    def test_regeneration_refuses_a_recorded_zig_of_another_series(self):
        # Regression: #562
        # A build directory configured against Zig 0.15 kept regenerating after
        # the tree moved to 0.17: build.ninja's `configure --regen` reads the
        # recorded tools and never ran the version check, so the tree failed
        # later, deep inside the Zig compile, with parser errors instead of
        # configure's message naming the version and --zig.
        builddir = self.dir / "out"
        builddir.mkdir()
        (builddir / "buildgen-tools.json").write_text(
            json.dumps({"zig": self.fake_zig("0.15.2"), "python": sys.executable})
        )
        argv = sys.argv
        sys.argv = ["configure", "--regen", str(builddir)]
        try:
            with self.assertRaises(SystemExit) as refused:
                configure.main()
        finally:
            sys.argv = argv
        self.assertIn("0.15.2", str(refused.exception))


class IdeLinkTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.src = Path(self._tmp.name).resolve()
        self._srcdir = configure.SRCDIR
        configure.SRCDIR = self.src
        self.link = self.src / "compile_commands.json"
        for name in ("a", "b"):
            (self.src / "out" / name).mkdir(parents=True)
            (self.src / "out" / name / "compile_commands.json").write_text("[]\n")

    def tearDown(self):
        configure.SRCDIR = self._srcdir
        self._tmp.cleanup()

    def target(self):
        return Path(os.readlink(self.link))

    def test_auto_creates_missing_link_relative_to_srcdir(self):
        configure.update_ide_link(self.src / "out/a", "auto")
        self.assertEqual(self.target(), Path("out/a/compile_commands.json"))

    def test_auto_keeps_a_valid_link(self):
        configure.update_ide_link(self.src / "out/a", "auto")
        configure.update_ide_link(self.src / "out/b", "auto")
        self.assertEqual(self.target(), Path("out/a/compile_commands.json"))

    def test_auto_replaces_a_dangling_link(self):
        self.link.symlink_to("out/gone/compile_commands.json")
        configure.update_ide_link(self.src / "out/b", "auto")
        self.assertEqual(self.target(), Path("out/b/compile_commands.json"))

    def test_force_repoints(self):
        configure.update_ide_link(self.src / "out/a", "auto")
        configure.update_ide_link(self.src / "out/b", "force")
        self.assertEqual(self.target(), Path("out/b/compile_commands.json"))

    def test_off_leaves_the_link_alone(self):
        configure.update_ide_link(self.src / "out/a", "off")
        self.assertFalse(self.link.is_symlink())

    def test_regular_file_is_never_replaced(self):
        self.link.write_text("[]\n")
        configure.update_ide_link(self.src / "out/a", "force")
        self.assertFalse(self.link.is_symlink())
        self.assertEqual(self.link.read_text(), "[]\n")

    def test_out_of_tree_builddir_gets_an_absolute_link(self):
        with tempfile.TemporaryDirectory() as ext:
            outdir = Path(ext).resolve()
            configure.update_ide_link(outdir, "force")
            self.assertEqual(self.target(), outdir / "compile_commands.json")

    def test_concurrent_configure_temporary_link_is_not_touched(self):
        # Regression: 2026-11-22-configure-shared-link-tmp
        # Every configure staged the link through the same temporary name. A
        # second configure racing the first unlinked the first one's staged
        # link, which then failed in replace() with FileNotFoundError after its
        # build had been generated.
        staged = self.src / "compile_commands.json.tmp"
        staged.symlink_to("out/a/compile_commands.json")
        configure.update_ide_link(self.src / "out/b", "auto")
        self.assertTrue(staged.is_symlink(), "another configure's staged link")
        self.assertEqual(self.target(), Path("out/b/compile_commands.json"))
        self.assertEqual(
            sorted(p.name for p in self.src.iterdir()),
            ["compile_commands.json", "compile_commands.json.tmp", "out"],
        )


if __name__ == "__main__":
    unittest.main()

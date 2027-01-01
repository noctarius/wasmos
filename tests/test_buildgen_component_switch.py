"""Component switches in the build generator (docs/BUILD_SYSTEM.md Section 7).

Host-only: drives scripts/buildgen/buildgen.py load_manifest against manifests
in a temporary source root, and scripts/system/BUILD.py boot_rules against a
temporary rules file and initfs manifest, and buildgen.Config's list of the
Kconfig files a build regenerates on; and the integration-test skips that
follow a tree's switched-off packages (scripts/qemu_test_framework.py); and
the switches a ring-3 shadow tree takes from its parent, resolved through
configure's write_config into a temporary .config. Nothing is built.
"""

import importlib.machinery
import importlib.util
import io
import os
import runpy
import sys
import tempfile
import textwrap
import types
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts/buildgen"))

import buildgen  # noqa: E402
import wasmos_rules  # noqa: E402
import qemu_test_framework as qtf  # noqa: E402


def load_configure():
    """The configure script as a module, for its .config assembly helpers."""
    loader = importlib.machinery.SourceFileLoader(
        "wasmos_configure", str(ROOT / "configure")
    )
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


class FakeConfig:
    """The part of buildgen.Config manifests and load_manifest read: get()
    returns `default` for a symbol Kconfig does not define."""

    def __init__(self, values):
        self._values = values

    def get(self, name, default=None):
        return self._values.get(name, default)

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        return self.get(name, False)


def write(path: Path, text: str):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(textwrap.dedent(text))


# A component installing one package and extending a shared export in place,
# as src/libc/BUILD.py does with "sdk.archives".
COMPONENT = """\
    CONFIG = "{symbol}"


    def build(b):
        b.command(["{name}.wap"], ["true"], description="PACK {name}")
        b.exports["shared"].append("{name}")
        b.exports.setdefault("esp.files", []).append(
            ("system/drivers/{name}.wap", "{name}.wap")
        )
    """


class LoadManifestSwitchTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.src = Path(self._tmp.name) / "src"
        self.out = Path(self._tmp.name) / "out"
        self.out.mkdir()

    def tearDown(self):
        self._tmp.cleanup()

    def graph(self, values):
        with mock.patch.object(buildgen.toolchains, "profiles", return_value={}):
            g = buildgen.Graph(self.src, self.out, FakeConfig(values), {})
        g.exports["shared"] = []
        return g

    def component(self, rel, symbol, name):
        write(self.src / rel / "BUILD.py", COMPONENT.format(symbol=symbol, name=name))

    def test_switched_on_component_is_built_and_installed(self):
        self.component("drv", "WASMOS_DRV_A", "a")
        g = self.graph({"WASMOS_DRV_A": True})
        buildgen.load_manifest(g, self.src / "drv")
        self.assertEqual(g.exports["esp.files"], [("system/drivers/a.wap", "a.wap")])
        self.assertEqual(g.exports["shared"], ["a"])
        self.assertTrue(any("a.wap" in e for e in g.edges))
        self.assertNotIn("esp.files.off", g.exports)

    def test_switched_off_component_builds_nothing_and_reports_its_packages(self):
        self.component("drv", "WASMOS_DRV_A", "a")
        g = self.graph({"WASMOS_DRV_A": False})
        buildgen.load_manifest(g, self.src / "drv")
        self.assertEqual(g.edges, [])
        self.assertEqual(g.exports.get("esp.files", []), [])
        self.assertEqual(g.exports["esp.files.off"], ["system/drivers/a.wap"])
        # An export extended in place by the switched-off manifest is untouched.
        self.assertEqual(g.exports["shared"], [])
        # Editing a switched-off manifest still regenerates the build.
        self.assertIn(str(self.src / "drv" / "BUILD.py"), g.regen_inputs)

    def test_children_of_a_switched_off_component_are_reported_too(self):
        write(
            self.src / "group/BUILD.py",
            """\
            CONFIG = "WASMOS_GROUP"


            def build(b):
                b.subdir("inner")
            """,
        )
        self.component("group/inner", "WASMOS_INNER", "inner")
        g = self.graph({"WASMOS_GROUP": False, "WASMOS_INNER": True})
        buildgen.load_manifest(g, self.src / "group")
        self.assertEqual(g.edges, [])
        self.assertEqual(g.exports["esp.files.off"], ["system/drivers/inner.wap"])

    def rust_library(self, symbol):
        # A Rust library component in a tree without the pinned cargo.
        write(
            self.src / "lib/BUILD.py",
            f"""\
            from wasmos_rules import cargo_wasm_module

            CONFIG = "{symbol}"


            def build(b):
                cargo_wasm_module(b, b.dir / "crate", "libx.wasm")
            """,
        )
        write(self.src / "lib/crate/Cargo.toml", '[package]\nname = "x"\n')

    def test_a_switched_off_rust_library_warns_of_no_missing_toolchain(self):
        self.rust_library("WASMOS_LIB_X")
        g = self.graph({"WASMOS_LIB_X": False})
        g.tools["cargo-vendor-cache"] = str(self.out / "cache")
        with mock.patch("sys.stderr", new_callable=io.StringIO) as err:
            buildgen.load_manifest(g, self.src / "lib")
        self.assertEqual(g.edges, [])
        self.assertNotIn("warning", err.getvalue())

    def test_a_switched_on_rust_library_fails_and_warns_without_the_toolchain(self):
        self.rust_library("WASMOS_LIB_Y")
        g = self.graph({"WASMOS_LIB_Y": True})
        g.tools["cargo-vendor-cache"] = str(self.out / "cache")
        with mock.patch("sys.stderr", new_callable=io.StringIO) as err:
            buildgen.load_manifest(g, self.src / "lib")
        self.assertIn("RUST_ENABLE=n", err.getvalue())
        self.assertTrue(any("libx.wasm" in e and "exit 1" in e for e in g.edges))

    def test_config_naming_no_kconfig_symbol_fails_configure(self):
        self.component("drv", "WASMOS_DRV_TYPO", "a")
        g = self.graph({"WASMOS_DRV_A": True})
        with self.assertRaisesRegex(SystemExit, "WASMOS_DRV_TYPO"):
            buildgen.load_manifest(g, self.src / "drv")


class LanguageGateTest(unittest.TestCase):
    """wasmos_rules.lang_available and install for a module whose language
    cannot be built."""

    def builder(self, cfg, tools):
        b = mock.Mock()
        b.cfg, b.tools, b.exports, b.dir = FakeConfig(cfg), tools, {}, Path("x")
        return b

    def test_missing_rust_tool_reports_the_package_switched_off(self):
        b = self.builder({"RUST_ENABLE": True}, {})
        self.assertFalse(wasmos_rules.lang_available(b, "rust"))
        wasmos_rules.install(b, "/examples/hello/hello_rust.wap", None)
        self.assertEqual(b.exports["esp.files.off"], ["/examples/hello/hello_rust.wap"])
        self.assertNotIn("esp.files", b.exports)

    def test_missing_tool_of_a_core_language_fails_configure(self):
        b = self.builder({"ZIG_ENABLE": True}, {})
        with self.assertRaisesRegex(SystemExit, "zig"):
            wasmos_rules.lang_available(b, "zig")

    def test_available_language_builds(self):
        b = self.builder({"ZIG_ENABLE": True}, {"zig": "/usr/bin/zig"})
        self.assertTrue(wasmos_rules.lang_available(b, "zig"))


class InstallVolumeTest(unittest.TestCase):
    """wasmos_rules.install: the destination names the volume a file is staged
    on (docs/architecture/42-system-volumes-and-search-paths.md)."""

    def builder(self, cfg):
        b = mock.Mock()
        b.cfg, b.tools, b.exports, b.dir = FakeConfig(cfg), {}, {}, Path("x")
        return b

    def test_an_examples_destination_is_staged_with_the_volume(self):
        b = self.builder({"WASMOS_EXAMPLES_VOLUME": True})
        wasmos_rules.install(b, "/examples/probes/p.wap", "p.wap")
        wasmos_rules.install(b, "system/utils/u.wap", "u.wap")
        self.assertEqual(
            b.exports["esp.files"],
            [("/examples/probes/p.wap", "p.wap"), ("system/utils/u.wap", "u.wap")],
        )
        self.assertNotIn("esp.files.off", b.exports)

    def test_an_examples_destination_is_off_without_the_volume(self):
        b = self.builder({"WASMOS_EXAMPLES_VOLUME": False})
        wasmos_rules.install(b, "/examples/lib/l.wlp", "l.wlp")
        self.assertEqual(b.exports["esp.files.off"], ["/examples/lib/l.wlp"])
        self.assertNotIn("esp.files", b.exports)

    def test_an_absolute_destination_off_a_volume_fails_configure(self):
        b = self.builder({"WASMOS_EXAMPLES_VOLUME": True})
        for dest in ("/wasmos/apps/a.wap", "/examples/", "/user/apps/a.wap"):
            with self.assertRaisesRegex(SystemExit, "no volume is mounted there"):
                wasmos_rules.install(b, dest, "a.wap")


class ShadowTreeSwitchTest(unittest.TestCase):
    """A ring-3 shadow tree (scripts/system/BUILD.py) is reseeded from
    configs/wasmos_defconfig and takes its parent's language switches through
    the --set assignments shadow_config_sets returns. Each case resolves those
    assignments the way configure does (write_config: defconfig, the
    ring3-smoke fragment, then the sets) and reads the resolved .config.

    Regression: #1309 -- a parent configured with RUST_ENABLE=n (no Rust
    1.94.0 on the machine) produced a shadow tree with RUST_ENABLE=y, whose
    build failed at libvector.wlp."""

    def resolved(self, parent):
        system = runpy.run_path(str(ROOT / "scripts/system/BUILD.py"))
        sets = system["shadow_config_sets"](
            types.SimpleNamespace(name="x86_64"), FakeConfig(parent)
        )
        configure = load_configure()
        assignments = configure.read_fragment(configure.resolve_fragment("ring3-smoke"))
        assignments += [configure.parse_set(s) for s in sets]
        with tempfile.TemporaryDirectory() as tmp:
            dotconfig = Path(tmp) / ".config"
            base = (ROOT / "configs/wasmos_defconfig").read_text()
            configure.write_config(dotconfig, base, assignments)
            return buildgen.Config(ROOT / "Kconfig", dotconfig)

    def test_parent_without_rust_or_go_turns_them_off_in_the_shadow_tree(self):
        cfg = self.resolved({"RUST_ENABLE": False, "GO_ENABLE": False})
        self.assertFalse(cfg.RUST_ENABLE)
        self.assertFalse(cfg.GO_ENABLE)
        self.assertTrue(cfg.WASMOS_RING3_SMOKE)

    def test_parent_languages_are_the_shadow_trees(self):
        cfg = self.resolved({"RUST_ENABLE": True, "GO_ENABLE": True})
        self.assertTrue(cfg.RUST_ENABLE)
        self.assertTrue(cfg.GO_ENABLE)


class FakeBuilder:
    """The part of buildgen.Builder boot_rules uses; command() records the
    argv of the rules step."""

    def __init__(self, root: Path, exports):
        self.root = root
        self.dir = root / "scripts/system"
        self.cfg = FakeConfig({"WASMOS_BOOT_SELFTESTS": True})
        self.exports = exports
        self.argv = None

    def regen_on(self, *paths):
        pass

    def write_file(self, path, text):
        return path

    def command(self, outputs, argv, **kwargs):
        self.argv = argv


class BootRulesTest(unittest.TestCase):
    RULES = """\
        SUBSYSTEM=="boot", RUN+="system/drivers/chardev_server.wap"
        SUBSYSTEM=="pci", ATTR{vendor}=="0x1AF4", RUN+="system/drivers/virtio_net.wap"
        SUBSYSTEM=="pci", ATTR{class}=="0x03", RUN+="system/drivers/fbpci.wap"
        SUBSYSTEM=="volume", ENV{MOUNT}="/games", ENV{FSTYPE}="wfs"
        """

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        write(
            self.root / "scripts/system/devmgr/rules/default.x86_64.rules", self.RULES
        )
        write(
            self.root / "scripts/initfs.x86_64.toml",
            """\
            version = 1

            [[entries]]
            kind = "wasmos_app"
            path = "system/drivers/fbpci.wap"
            source = "framebuffer_pci.wap"
            """,
        )
        self.boot_rules = runpy.run_path(str(ROOT / "scripts/system/BUILD.py"))[
            "boot_rules"
        ]

    def tearDown(self):
        self._tmp.cleanup()

    def dropped(self, b):
        return [b.argv[i + 1] for i, a in enumerate(b.argv) if a == "-e"]

    def test_rules_of_switched_off_packages_are_dropped(self):
        b = FakeBuilder(
            self.root,
            {
                "esp.files": [("system/drivers/chardev_server.wap", "x")],
                "esp.files.off": ["system/drivers/virtio_net.wap"],
            },
        )
        self.boot_rules(b)
        # fbpci.wap is on the initfs, chardev_server.wap on the ESP.
        self.assertEqual(self.dropped(b), ['RUN+="system/drivers/virtio_net.wap"'])

    def test_all_packages_present_drops_nothing(self):
        b = FakeBuilder(
            self.root,
            {
                "esp.files": [
                    ("system/drivers/chardev_server.wap", "x"),
                    ("system/drivers/virtio_net.wap", "y"),
                ]
            },
        )
        self.boot_rules(b)
        self.assertEqual(self.dropped(b), [])

    def test_rule_naming_a_package_nothing_builds_fails_configure(self):
        b = FakeBuilder(
            self.root, {"esp.files": [("system/drivers/chardev_server.wap", "x")]}
        )
        with self.assertRaisesRegex(SystemExit, "virtio_net.wap"):
            self.boot_rules(b)


class KconfigRegenInputsTest(unittest.TestCase):
    def test_sourced_kconfig_files_resolve_from_any_working_directory(self):
        # Regression: 2026-12-12-rsource-regen-loop
        # kconfiglib names a sourced Kconfig file relative to $srctree. Config
        # resolved it against the working directory, which is the build
        # directory when ninja regenerates build.ninja: the regeneration input
        # became <build-dir>/src/.../Kconfig, a file that never exists, so every
        # ninja invocation regenerated again, without end.
        with tempfile.TemporaryDirectory() as tmp:
            # kconfiglib shortens only paths under realpath($srctree).
            base = Path(tmp).resolve()
            src, out = base / "src", base / "out"
            write(src / "Kconfig", 'rsource "sub/Kconfig"\n')
            write(src / "sub/Kconfig", 'config A\n    bool "a"\n    default y\n')
            out.mkdir()
            (out / ".config").write_text("")
            cwd = os.getcwd()
            os.chdir(out)
            try:
                with mock.patch.dict(os.environ):
                    os.environ.pop("srctree", None)
                    cfg = buildgen.Config(src / "Kconfig", out / ".config")
            finally:
                os.chdir(cwd)
        self.assertEqual(
            cfg.kconfig_files,
            sorted(str(p.resolve()) for p in (src / "Kconfig", src / "sub/Kconfig")),
        )


class SwitchedOffSkipTest(unittest.TestCase):
    """A tree whose wasmos-plan.json lists system/utils/curl.wap and
    system/services/audio.wap as removed."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        build = Path(self._tmp.name)
        (build / "wasmos-plan.json").write_text(
            '{"remove": ["system/utils/curl.wap", "system/services/audio.wap",'
            ' "system/fonts/roboto"]}'
        )
        env = mock.patch.dict(os.environ, {"WASMOS_KERNEL": str(build / "kernel.elf")})
        env.start()
        self.addCleanup(env.stop)

    def tearDown(self):
        self._tmp.cleanup()

    def test_command_running_a_switched_off_utility_skips(self):
        with self.assertRaisesRegex(unittest.SkipTest, "system/utils/curl.wap"):
            qtf.skip_if_switched_off("curl -s http://10.0.2.2/")

    def test_command_naming_a_switched_off_package_by_path_skips(self):
        with self.assertRaisesRegex(unittest.SkipTest, "system/services/audio.wap"):
            qtf.skip_if_switched_off("spawn /wasmos/system/services/audio.wap")

    def test_spawned_switched_off_package_skips(self):
        for line in ("spawn curl http://x/", "spawn /wasmos/system/utils/curl -s x"):
            with self.assertRaisesRegex(unittest.SkipTest, "system/utils/curl.wap"):
                qtf.skip_if_switched_off(line)

    def test_commands_of_present_packages_run(self):
        for line in ("cat /boot/hello.txt", "echo curl", "", "ps", "spawn cat /x"):
            qtf.skip_if_switched_off(line)

    def test_requires_package_skips_only_switched_off_packages(self):
        def subject():
            pass

        off = qtf.requires_package("system/services/audio.wap")(subject)
        self.assertTrue(getattr(off, "__unittest_skip__", False))
        on = qtf.requires_package("system/services/midi.wap")(lambda: None)
        self.assertFalse(getattr(on, "__unittest_skip__", False))

    def test_a_tree_without_a_plan_skips_nothing(self):
        (Path(self._tmp.name) / "wasmos-plan.json").unlink()
        qtf.skip_if_switched_off("curl -s http://10.0.2.2/")


if __name__ == "__main__":
    unittest.main()

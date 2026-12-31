"""The compiler launcher (ccache) in the build generator (docs/BUILD_SYSTEM.md
Section 3, "Compiler Cache").

Host-only: drives toolchains.find_ccache against a temporary PATH, configure's
argument parsing, buildgen.generate and wasmos_rules.guest against a temporary
source root with a stand-in toolchain profile, and scripts/sdk/wasmos-clang
against a temporary SDK whose compiler is a shell script. Nothing of the tree
is configured or built. The #embed case compiles one file through a real
ccache and clang into a temporary cache, and is skipped without them.
"""

import importlib.machinery
import importlib.util
import json
import os
import runpy
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts/buildgen"))

import buildgen  # noqa: E402
import toolchains  # noqa: E402
import wasmos_rules  # noqa: E402


def load_configure():
    loader = importlib.machinery.SourceFileLoader(
        "wasmos_configure", str(ROOT / "configure")
    )
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def write(path: Path, text: str, mode: int | None = None):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(textwrap.dedent(text))
    if mode is not None:
        path.chmod(mode)


def script(path: Path, body: str) -> Path:
    write(path, "#!/bin/sh\n" + textwrap.dedent(body), 0o755)
    return path


class TempTree(unittest.TestCase):
    """A temporary directory whose path does not contain "ccache", so that a
    search for the word in a generated file finds only what the generator
    wrote."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="wasmos-cc-")
        self.tmp = Path(self._tmp.name).resolve()

    def tearDown(self):
        self._tmp.cleanup()


class FindCcacheTest(TempTree):
    def setUp(self):
        super().setUp()
        self.bindir = self.tmp / "bin"
        self.tool = script(self.bindir / "ccache", "exit 0\n")

    def find(self, overrides, path):
        with mock.patch.dict(os.environ, {"PATH": str(path)}):
            return toolchains.find_ccache(overrides)

    def test_ccache_on_path_is_used(self):
        self.assertEqual(self.find({}, self.bindir), str(self.tool))

    def test_no_ccache_on_path_means_no_launcher(self):
        self.assertEqual(self.find({}, self.tmp / "empty"), "")
        self.assertEqual(toolchains.compiler_launcher(self.tmp, {"ccache": ""}), [])
        self.assertEqual(toolchains.compiler_launcher(self.tmp, {}), [])

    def test_off_switch_wins_over_path(self):
        self.assertEqual(self.find({"ccache": "none"}, self.bindir), "")

    def test_override_names_another_ccache(self):
        other = script(self.tmp / "other/my-cache", "exit 0\n")
        self.assertEqual(self.find({"ccache": str(other)}, self.bindir), str(other))

    def test_override_that_is_not_executable_is_an_error(self):
        with self.assertRaises(SystemExit):
            self.find({"ccache": str(self.tmp / "missing")}, self.bindir)

    def choice(self, value, cwd):
        old = os.getcwd()
        os.chdir(cwd)
        try:
            with mock.patch.dict(os.environ, {"PATH": str(self.bindir)}):
                return toolchains.ccache_choice(value)
        finally:
            os.chdir(old)

    def test_relative_path_is_recorded_absolute(self):
        # The compile edges run in the build directory, not where configure ran.
        other = script(self.tmp / "other/my-cache", "exit 0\n")
        self.assertEqual(self.choice("other/my-cache", self.tmp), str(other))
        self.assertEqual(self.choice("./my-cache", self.tmp / "other"), str(other))

    def test_bare_name_is_looked_up_on_path(self):
        self.assertEqual(self.choice("ccache", self.tmp), str(self.tool))

    def test_auto_and_none_are_not_paths(self):
        self.assertIsNone(self.choice("auto", self.tmp))
        self.assertEqual(self.choice("none", self.tmp), "none")


class ConfigureOptionsTest(unittest.TestCase):
    def setUp(self):
        self.configure = load_configure()

    def test_no_ccache_is_recorded_as_the_off_choice(self):
        _, args = self.configure.parse_args(["out/x", "--no-ccache"])
        self.assertEqual(args.ccache, "none")

    def test_ccache_takes_a_path(self):
        _, args = self.configure.parse_args(["out/x", "--ccache", "/opt/bin/ccache"])
        self.assertEqual(args.ccache, "/opt/bin/ccache")

    def test_neither_option_leaves_discovery_alone(self):
        _, args = self.configure.parse_args(["out/x"])
        self.assertIsNone(args.ccache)


class OverridePersistenceTest(TempTree):
    """configure records the choice in <builddir>/buildgen-overrides.json and
    a later configure of that directory reads it back."""

    def setUp(self):
        super().setUp()
        self.configure = load_configure()
        self.bindir = self.tmp / "bin"
        self.on_path = script(self.bindir / "ccache", "exit 0\n")
        self.other = script(self.tmp / "other/my-cache", "exit 0\n")
        self.out = self.tmp / "out"
        self.out.mkdir()

    def reconfigure(self, *options) -> str:
        """One configure of the build directory with `options`: the ccache
        tool discovery resolves from the record it leaves."""
        _, args = self.configure.parse_args([str(self.out), *options])
        with mock.patch.dict(os.environ, {"PATH": str(self.bindir)}):
            self.configure.update_overrides(self.out, args)
            recorded = json.loads((self.out / "buildgen-overrides.json").read_text())
            return toolchains.find_ccache(recorded)

    def test_off_switch_stays_with_the_build_directory(self):
        self.assertEqual(self.reconfigure(), str(self.on_path))
        self.assertEqual(self.reconfigure("--no-ccache"), "")
        self.assertEqual(self.reconfigure(), "")
        self.assertEqual(self.reconfigure("--set", "WASMOS_SMP=y"), "")

    def test_named_ccache_stays_with_the_build_directory(self):
        self.assertEqual(self.reconfigure("--ccache", str(self.other)), str(self.other))
        self.assertEqual(self.reconfigure(), str(self.other))

    def test_auto_returns_to_detection(self):
        self.reconfigure("--no-ccache")
        self.assertEqual(self.reconfigure("--ccache=auto"), str(self.on_path))
        self.assertEqual(self.reconfigure(), str(self.on_path))
        self.assertNotIn(
            "ccache", json.loads((self.out / "buildgen-overrides.json").read_text())
        )

    def test_auto_without_ccache_on_path_is_no_launcher(self):
        self.reconfigure("--ccache", str(self.other))
        self.on_path.unlink()
        self.assertEqual(self.reconfigure("--ccache=auto"), "")

    def test_other_tool_overrides_are_kept(self):
        self.reconfigure("--zig", "/opt/zig", "--no-ccache")
        self.reconfigure("--ccache=auto")
        recorded = json.loads((self.out / "buildgen-overrides.json").read_text())
        self.assertEqual(recorded, {"zig": "/opt/zig"})


class ShadowTreeTest(unittest.TestCase):
    """A ring-3 shadow tree (scripts/system/BUILD.py) is configured with its
    parent's tools and compiler launcher."""

    def options(self, tools):
        system = runpy.run_path(str(ROOT / "scripts/system/BUILD.py"))
        return system["shadow_tool_options"](tools)

    def parsed(self, tools):
        _, args = load_configure().parse_args(["out/x", *self.options(tools)])
        return args

    def test_parent_without_ccache_turns_it_off_in_the_shadow_tree(self):
        self.assertEqual(
            self.parsed({"clang": "/llvm/clang", "ccache": ""}).ccache, "none"
        )
        # A parent configured before the launcher existed has no record.
        self.assertEqual(self.parsed({"clang": "/llvm/clang"}).ccache, "none")

    def test_parent_cargo_is_the_shadow_trees(self):
        # Regression: #1309 -- a parent given --cargo for the Rust library
        # toolchain gave its shadow tree none, whose build then failed at
        # libvector.wlp.
        args = self.parsed({"clang": "/llvm/clang", "cargo": "/rust/bin/cargo"})
        self.assertEqual(args.cargo, "/rust/bin/cargo")

    def test_parent_ccache_is_the_shadow_trees(self):
        args = self.parsed({"clang": "/llvm/clang", "ccache": "/opt/bin/ccache"})
        self.assertEqual(args.ccache, "/opt/bin/ccache")
        self.assertEqual(args.clang, "/llvm/clang")


class CacheLocationTest(TempTree):
    def test_plain_checkout_caches_in_its_own_tree(self):
        src = self.tmp / "repo"
        (src / ".git").mkdir(parents=True)
        self.assertEqual(toolchains.checkout_root(src), src)
        env = toolchains.ccache_environment(src)
        self.assertIn(f"CCACHE_DIR={src / '.cache/ccache'}", env)
        self.assertIn(f"CCACHE_BASEDIR={src}", env)

    def test_tree_without_git_caches_in_its_own_tree(self):
        src = self.tmp / "tarball"
        src.mkdir()
        self.assertEqual(toolchains.checkout_root(src), src)

    def test_linked_worktree_shares_the_main_trees_cache(self):
        main = self.tmp / "repo"
        admin = main / ".git/worktrees/side"
        write(admin / "commondir", "../..\n")
        side = self.tmp / "elsewhere/side"
        write(side / ".git", f"gitdir: {admin}\n")
        self.assertEqual(toolchains.checkout_root(side), main)
        env = toolchains.ccache_environment(side)
        self.assertIn(f"CCACHE_DIR={main / '.cache/ccache'}", env)
        # Paths are made relative to the tree being compiled, not the main one.
        self.assertIn(f"CCACHE_BASEDIR={side}", env)


MANIFEST = """\
    def build(b):
        host = b.toolchain("host")
        objs = host.compile([b.src("a.c"), b.src("b.cc")], flags=["-DX=1"])
        host.archive("liba.a", objs)
        host.link("a", objs)
    """


class GeneratedBuildTest(TempTree):
    """buildgen.generate over a one-manifest tree, with and without ccache."""

    CC = "/llvm/bin/clang"
    CXX = "/llvm/bin/clang++"

    def setUp(self):
        super().setUp()
        self.src = self.tmp / "src"
        self.out = self.tmp / "out"
        self.out.mkdir()
        write(self.src / "Kconfig", 'config WASMOS_X\n\tbool "x"\n')
        write(self.src / "BUILD.py", MANIFEST)
        write(self.src / "a.c", "int a;\n")
        write(self.src / "b.cc", "int b;\n")
        write(self.out / ".config", "")

    def generate(self, ccache: str):
        profile = toolchains.Toolchain(
            "host", self.CC, self.CXX, self.CC, "/llvm/bin/llvm-ar", cflags=["-O2"]
        )
        tools = {"python": sys.executable, "ccache": ccache}
        with mock.patch.object(
            buildgen.toolchains, "profiles", return_value={"host": profile}
        ):
            buildgen.generate(self.src, self.out, tools, ["regen"])
        ninja = (self.out / "build.ninja").read_text()
        database = json.loads((self.out / "compile_commands.json").read_text())
        return ninja, database

    def cc_command(self, ninja: str) -> str:
        lines = ninja.splitlines()
        return lines[lines.index("rule cc") + 1].strip()

    def test_without_ccache_the_compile_rule_is_the_bare_compiler(self):
        ninja, _ = self.generate("")
        self.assertEqual(
            self.cc_command(ninja),
            "command = $compiler -MD -MF $out.d $flags -c $in -o $out",
        )
        self.assertNotIn("$launcher", ninja)
        self.assertNotIn("launcher =", ninja)
        self.assertNotIn("CCACHE_", ninja)

    def test_with_ccache_every_compile_edge_runs_through_it(self):
        ninja, _ = self.generate("/opt/bin/ccache")
        self.assertEqual(
            self.cc_command(ninja),
            "command = $launcher $compiler -MD -MF $out.d $flags -c $in -o $out",
        )
        launcher = next(
            line for line in ninja.splitlines() if line.startswith("launcher = ")
        )
        self.assertTrue(launcher.startswith("launcher = env CCACHE_DIR="), launcher)
        self.assertTrue(launcher.endswith(" /opt/bin/ccache"), launcher)
        self.assertIn(f"CCACHE_BASEDIR={self.src}", launcher)
        # No edge overrides the variable, and archive and link edges have no
        # use for it.
        self.assertEqual(ninja.count("launcher ="), 1)
        for rule in ("ar", "link"):
            lines = ninja.splitlines()
            self.assertNotIn("launcher", lines[lines.index(f"rule {rule}") + 1])

    def test_compile_database_names_the_real_compiler_either_way(self):
        _, plain = self.generate("")
        _, cached = self.generate("/opt/bin/ccache")
        self.assertEqual(plain, cached)
        self.assertEqual(
            [entry["arguments"][0] for entry in cached], [self.CC, self.CXX]
        )
        self.assertNotIn("ccache", json.dumps(cached).lower())


class FakeConfig:
    def __init__(self, values=None):
        self._values = values or {}

    def get(self, name, default=None):
        return self._values.get(name, default)

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        return self.get(name, False)

    def flag(self, name):
        return 1 if self.get(name, False) else 0


class DebugCompilationDirTest(unittest.TestCase):
    """The -g profiles (kernel, loader) record "." as their compilation
    directory under ccache, so a cached object names no build directory;
    without ccache their flags are untouched."""

    TOOLS = {
        "clang": "/llvm/bin/clang",
        "clangxx": "/llvm/bin/clang++",
        "ld.lld": "/llvm/bin/ld.lld",
        "lld-link": "/llvm/bin/lld-link",
        "llvm-ar": "/llvm/bin/llvm-ar",
        "wasm-ld": "/llvm/bin/wasm-ld",
        "clang-resource-dir": "/llvm/lib/clang/22",
    }
    FLAG = "-ffile-compilation-dir=."

    def profiles(self, ccache, arch="x86_64"):
        # Kconfig always selects one kernel optimization level; O2 is the
        # choice's default.
        cfg = FakeConfig(
            {"WASMOS_ARCH_AARCH64": arch == "aarch64", "WASMOS_KERNEL_OPT_O2": True}
        )
        return toolchains.profiles(ROOT, cfg, {**self.TOOLS, "ccache": ccache})

    def test_debug_profiles_are_relocatable_under_ccache(self):
        for arch in ("x86_64", "aarch64"):
            profiles = self.profiles("/opt/bin/ccache", arch)
            for name in ("kernel", "kernel-warp", "efi"):
                tc = profiles[name]
                self.assertIn("-g", tc.cflags)
                self.assertIn(self.FLAG, tc.cflags, f"{arch} {name}")
            self.assertIn(self.FLAG, profiles["kernel"].cxxflags)
            self.assertIn(self.FLAG, profiles["kernel"].asflags)

    def test_profiles_without_debug_information_are_untouched(self):
        profiles = self.profiles("/opt/bin/ccache")
        for name in ("wasm32", "host", "probe", "native"):
            self.assertNotIn(self.FLAG, profiles[name].cflags, name)

    def test_without_ccache_no_profile_changes(self):
        for tc in self.profiles("").values():
            for flags in (tc.cflags, tc.cxxflags, tc.asflags, tc.ldflags):
                self.assertNotIn(self.FLAG, flags, tc.name)


class GuestCompileTest(TempTree):
    """wasmos_rules.guest: the C compile edges go through the SDK driver."""

    def edges(self, ccache: str):
        src = self.tmp / "src"
        out = self.tmp / "out"
        out.mkdir(exist_ok=True)
        write(src / "app/linker.metadata", '[package]\nname = "app"\n')
        write(src / "app/main.c", "int main(void) { return 0; }\n")
        profile = toolchains.Toolchain(
            "wasm32", "/llvm/bin/clang", "/llvm/bin/clang++", "wasm-ld", "llvm-ar"
        )
        with mock.patch.object(
            buildgen.toolchains, "profiles", return_value={"wasm32": profile}
        ):
            graph = buildgen.Graph(src, out, FakeConfig(), {"ccache": ccache})
            graph.exports["sdk"] = {
                "bin": "wasmos-sdk/bin",
                "packer": "make_wasmos_app",
                "deps": [],
            }
            graph.exports["signing.seed"] = Path("seed")
            b = buildgen.Builder(graph, src / "app")
            wasmos_rules.guest(b, "app", [b.src("main.c")])
        compile_edge = next(e for e in graph.edges if "CC[guest]" in e)
        link_edge = next(e for e in graph.edges if "LINK[guest]" in e)
        return compile_edge, link_edge, graph.compile_db

    def test_without_ccache_the_driver_is_called_directly(self):
        compile_edge, link_edge, _ = self.edges("")
        self.assertIn("cmd = wasmos-sdk/bin/wasmos-clang ", compile_edge)
        self.assertNotIn("WASMOS_CC_LAUNCHER", compile_edge + link_edge)

    def test_with_ccache_the_driver_is_told_its_launcher(self):
        compile_edge, link_edge, database = self.edges("/opt/bin/ccache")
        self.assertIn("cmd = env CCACHE_DIR=", compile_edge)
        self.assertIn(
            "WASMOS_CC_LAUNCHER=/opt/bin/ccache wasmos-sdk/bin/wasmos-clang ",
            compile_edge,
        )
        # Linking is not cached.
        self.assertIn("cmd = wasmos-sdk/bin/wasmos-clang ", link_edge)
        self.assertNotIn("CCACHE_", link_edge)
        self.assertEqual(database[0]["arguments"][0], "/llvm/bin/clang")
        self.assertNotIn("ccache", json.dumps(database).lower())


class DriverLauncherTest(TempTree):
    """scripts/sdk/wasmos-clang runs a compile-only invocation through
    $WASMOS_CC_LAUNCHER."""

    def setUp(self):
        super().setUp()
        sdk = self.tmp / "sdk"
        (sdk / "bin").mkdir(parents=True)
        self.driver = sdk / "bin/wasmos-clang"
        shutil.copy(ROOT / "scripts/sdk/wasmos-clang", self.driver)
        self.driver.chmod(0o755)
        self.cc = script(self.tmp / "tools/fake-cc", 'echo "CC $*"\n')
        self.launcher = script(
            self.tmp / "tools/fake-launcher", 'echo "LAUNCH $1"\nexec "$@"\n'
        )
        write(
            sdk / "wasmos-sdk.conf",
            f"""\
            WASMOS_SDK_VERSION=test
            WASMOS_SDK_TARGET=wasm32-unknown-wasmos
            WASMOS_SDK_TARGET_LLVM=wasm32-unknown-unknown
            WASMOS_SDK_CLANG={self.cc}
            WASMOS_SDK_CLANGXX={self.cc}
            """,
        )

    def run_driver(self, env):
        environment = {k: v for k, v in os.environ.items() if k != "WASMOS_CC_LAUNCHER"}
        environment.update(env)
        return subprocess.run(
            [str(self.driver), "-c", "x.c", "-o", "x.o"],
            capture_output=True,
            text=True,
            check=True,
            env=environment,
        ).stdout.splitlines()

    def test_compile_runs_the_compiler_directly_by_default(self):
        lines = self.run_driver({})
        self.assertEqual(len(lines), 1)
        self.assertTrue(lines[0].startswith("CC --target=wasm32-unknown-unknown"))

    def test_compile_runs_through_the_launcher_when_set(self):
        lines = self.run_driver({"WASMOS_CC_LAUNCHER": str(self.launcher)})
        self.assertEqual(lines[0], f"LAUNCH {self.cc}")
        self.assertTrue(lines[1].startswith("CC --target=wasm32-unknown-unknown"))
        self.assertTrue(lines[1].endswith("-o x.o -c x.c"), lines[1])

    def test_launcher_path_may_contain_a_space(self):
        spaced = script(
            self.tmp / "my tools/fake-launcher", 'echo "LAUNCH $1"\nexec "$@"\n'
        )
        lines = self.run_driver({"WASMOS_CC_LAUNCHER": str(spaced)})
        self.assertEqual(lines[0], f"LAUNCH {self.cc}")
        self.assertTrue(lines[1].startswith("CC --target=wasm32-unknown-unknown"))

    def test_empty_launcher_is_no_launcher(self):
        lines = self.run_driver({"WASMOS_CC_LAUNCHER": ""})
        self.assertEqual(len(lines), 1)
        self.assertTrue(lines[0].startswith("CC --target=wasm32-unknown-unknown"))


def _clang_with_embed() -> str:
    """An LLVM clang that implements C23 #embed (19 or newer), or ""."""
    for d in [*toolchains.LLVM_HINTS, *os.environ.get("PATH", "").split(os.pathsep)]:
        clang = Path(d) / "clang"
        if not clang.is_file():
            continue
        version = subprocess.run(
            [str(clang), "--version"], capture_output=True, text=True
        ).stdout
        words = version.split("clang version ")
        if "Apple" in version or len(words) < 2:
            continue
        if int(words[1].split(".")[0]) >= 19:
            return str(clang)
    return ""


class EmbedInputTest(TempTree):
    """A file a source reads with #embed is an input of its cached object:
    under the launcher's settings, a changed embed is a cache miss.

    Needs ccache and an LLVM clang with #embed. Without them the test skips,
    unless WASMOS_REQUIRE_CCACHE_TEST is set: CI's unit-tests job, which has
    both, sets it, so the case cannot skip there unnoticed."""

    def setUp(self):
        super().setUp()
        self.clang = _clang_with_embed()
        missing = [
            what
            for what, found in (
                ("ccache", shutil.which("ccache")),
                ("LLVM clang 19 or newer", self.clang),
            )
            if not found
        ]
        if missing and os.environ.get("WASMOS_REQUIRE_CCACHE_TEST"):
            self.fail(
                f"WASMOS_REQUIRE_CCACHE_TEST is set, but there is no {missing[0]}"
            )
        if missing:
            self.skipTest(f"needs {' and '.join(missing)}")
        write(
            self.tmp / "src/e.c",
            """\
            const unsigned char payload[] = {
            #embed "data.bin"
            };
            """,
        )
        self.data = self.tmp / "out/assets/data.bin"
        self.data.parent.mkdir(parents=True)

    def compile(self) -> bytes:
        settings = [
            s
            for s in toolchains.ccache_environment(self.tmp / "src")
            if not s.startswith("CCACHE_DIR=")
        ]
        out = self.tmp / "out"
        subprocess.run(
            [
                "env",
                f"CCACHE_DIR={self.tmp / 'cache'}",
                *settings,
                shutil.which("ccache"),
                self.clang,
                "-std=c23",
                "-MD",
                "-MF",
                "e.o.d",
                f"--embed-dir={self.data.parent}",
                "-c",
                str(self.tmp / "src/e.c"),
                "-o",
                "e.o",
            ],
            check=True,
            cwd=out,
        )
        return (out / "e.o").read_bytes()

    def test_changed_embed_is_not_served_from_the_cache(self):
        self.data.write_bytes(b"first-payload")
        self.assertIn(b"first-payload", self.compile())
        # The unchanged input is a hit: the object comes back without the
        # compiler, so the next compile's result is the cache's answer.
        self.assertIn(b"first-payload", self.compile())
        self.data.write_bytes(b"other-payload")
        obj = self.compile()
        self.assertIn(b"other-payload", obj)
        self.assertNotIn(b"first-payload", obj)


if __name__ == "__main__":
    unittest.main()

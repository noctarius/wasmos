"""The SDK staging edge is rebuilt when anything it copies changes.

Host-only. scripts/sdk_stage.py copies the libc bindings, headers and libsys
sources into wasmos-sdk/, and every SDK app builds against those copies, so a
source the stage copies but its edge (scripts/sdk/BUILD.py) does not list as
an input leaves the SDK stale: an edited binding reaches no app until the
build directory is wiped. The stage is run for real into a temporary SDK with
its copy() recording what it reads, and BUILD.py's edge is captured with a
stand-in for the build object; nothing is configured or built. It runs once
with every Kconfig-switched library off and once with all of them on
(SWITCHED_LIBRARIES in scripts/sdk/BUILD.py), whose headers (--include-dir)
and language bindings (--library) the stage copies only then.
"""

import runpy
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts/buildgen"))


class _EdgeCaptured(Exception):
    pass


# The source directories each switched library's manifest adds to the export
# "sdk.include_dirs" when it is on (src/<library>/BUILD.py). libz's generated
# zlib.h lives in the build directory, outside the tree this test checks.
LIBRARY_INCLUDE_DIRS = {
    "libz": ["src/libz/include"],
}


class _Config:
    """b.cfg: Kconfig symbols, those not given read as off."""

    def __init__(self, values):
        self._values = dict(values)

    def get(self, symbol, default=None):
        return self._values.get(symbol, default)

    def __getattr__(self, symbol):
        return self._values.get(symbol, False)


class _StageBuild:
    """The part of the build object scripts/sdk/BUILD.py uses up to and
    including its staging command, which is recorded and ends the run."""

    def __init__(self, config=(), include_dirs=()):
        self.root = ROOT
        self.tools = mock.MagicMock()
        self.tools.__getitem__ = lambda _self, name: f"/tool/{name}"
        self.cfg = _Config(config)
        self.exports = {"packer": "make_wasmos_app"}
        if include_dirs:
            self.exports["sdk.include_dirs"] = [ROOT / d for d in include_dirs]
        self.implicit = None

    def src(self, path):
        return ROOT / "scripts/sdk" / path

    def glob(self, pattern, root=None):
        return sorted((root or ROOT / "scripts/sdk").glob(pattern))

    def command(self, outputs, argv, inputs=(), implicit=(), **_):
        if "sdk-obj/sysroot.stamp" in outputs:
            self.implicit = [Path(p) for p in (*inputs, *implicit)]
            raise _EdgeCaptured()


def switched_libraries():
    """SWITCHED_LIBRARIES of scripts/sdk/BUILD.py: library -> Kconfig symbol."""
    return runpy.run_path(str(ROOT / "scripts/sdk/BUILD.py"))["SWITCHED_LIBRARIES"]


def library_include_dirs(libraries):
    return [d for name in libraries for d in LIBRARY_INCLUDE_DIRS[name]]


def stage_edge_inputs(libraries_on=False):
    libraries = switched_libraries()
    if libraries_on:
        b = _StageBuild(
            config={symbol: True for symbol in libraries.values()},
            include_dirs=library_include_dirs(libraries),
        )
    else:
        b = _StageBuild()
    manifest = runpy.run_path(str(ROOT / "scripts/sdk/BUILD.py"))
    try:
        manifest["build"](b)
    except _EdgeCaptured:
        pass
    assert b.implicit is not None, "BUILD.py declared no staging edge"
    return {p.resolve() for p in b.implicit if p.is_absolute()}


def staged_sources(libraries_on=False):
    import sdk_stage

    read = []
    real_copy = sdk_stage.copy

    def recording_copy(src, dst_dir, mode=None, overwrite=True):
        read.append(Path(src).resolve())
        real_copy(src, dst_dir, mode, overwrite)

    with tempfile.TemporaryDirectory() as tmp:
        argv = [
            "sdk_stage.py",
            "--src",
            str(ROOT),
            "--sdk",
            f"{tmp}/sdk",
            "--stamp",
            f"{tmp}/stamp",
        ]
        libraries = switched_libraries()
        for name in libraries:
            argv += ["--library" if libraries_on else "--library-off", name]
        if libraries_on:
            for d in library_include_dirs(libraries):
                argv += ["--include-dir", str(ROOT / d)]
        with mock.patch.object(sdk_stage, "copy", recording_copy), mock.patch.object(
            sys, "argv", argv
        ):
            assert sdk_stage.main() == 0
    return {p for p in read if ROOT in p.parents}


class SdkStageInputsTest(unittest.TestCase):
    def test_every_staged_source_is_an_input_of_the_stage(self):
        """Regression: #627. The Go binding was copied into the SDK but was no
        input of the staging edge, so a fixed fs.ReadDir reached no Go app."""
        missing = sorted(
            str(p.relative_to(ROOT)) for p in staged_sources() - stage_edge_inputs()
        )
        self.assertEqual(missing, [], "staged but not inputs of the staging edge")

    def test_switched_on_libraries_stage_only_inputs(self):
        """A switched-on library's headers and bindings (libz.h, libz.zig,
        libz.rs, ...) are copied by the stage and must be inputs of its
        edge too."""
        staged = staged_sources(libraries_on=True)
        for name in switched_libraries():
            self.assertTrue(
                any(p.name == f"{name}.zig" for p in staged), f"{name}.zig not staged"
            )
        missing = sorted(
            str(p.relative_to(ROOT))
            for p in staged - stage_edge_inputs(libraries_on=True)
        )
        self.assertEqual(missing, [], "staged but not inputs of the staging edge")

    def test_every_switched_library_names_its_include_dirs(self):
        self.assertEqual(sorted(LIBRARY_INCLUDE_DIRS), sorted(switched_libraries()))


if __name__ == "__main__":
    unittest.main()

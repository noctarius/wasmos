"""The SDK staging edge is rebuilt when anything it copies changes.

Host-only. scripts/sdk_stage.py copies the libc bindings, headers and libsys
sources into wasmos-sdk/, and every SDK app builds against those copies, so a
source the stage copies but its edge (scripts/sdk/BUILD.py) does not list as
an input leaves the SDK stale: an edited binding reaches no app until the
build directory is wiped. The stage is run for real into a temporary SDK with
its copy() recording what it reads, and BUILD.py's edge is captured with a
stand-in for the build object; nothing is configured or built.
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


class _StageBuild:
    """The part of the build object scripts/sdk/BUILD.py uses up to and
    including its staging command, which is recorded and ends the run."""

    def __init__(self):
        self.root = ROOT
        self.tools = mock.MagicMock()
        self.tools.__getitem__ = lambda _self, name: f"/tool/{name}"
        self.exports = {"packer": "make_wasmos_app"}
        self.implicit = None

    def src(self, path):
        return ROOT / "scripts/sdk" / path

    def glob(self, pattern, root=None):
        return sorted((root or ROOT / "scripts/sdk").glob(pattern))

    def command(self, outputs, argv, inputs=(), implicit=(), **_):
        if "sdk-obj/sysroot.stamp" in outputs:
            self.implicit = [Path(p) for p in (*inputs, *implicit)]
            raise _EdgeCaptured()


def stage_edge_inputs():
    b = _StageBuild()
    manifest = runpy.run_path(str(ROOT / "scripts/sdk/BUILD.py"))
    try:
        manifest["build"](b)
    except _EdgeCaptured:
        pass
    assert b.implicit is not None, "BUILD.py declared no staging edge"
    return {p.resolve() for p in b.implicit if p.is_absolute()}


def staged_sources():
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


if __name__ == "__main__":
    unittest.main()

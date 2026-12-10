"""scripts/qemu_gl.py: finding a 3D-capable (virgl) QEMU, and fetching the
pinned macOS build when there is none.

configure takes the tree's QEMU when it offers virtio-gpu-gl-pci, else the build
fetched into .cache/qemu-gl; run-qemu-3d prints the hint when neither does. The
fetch keeps only an archive whose SHA-256 is the pinned one and unpacks nothing
outside its cache directory. QEMU itself is replaced by small scripts that answer
`-device help` the way a QEMU with and without the GL device does.
"""

import hashlib
import io
import os
import stat
import tarfile
import tempfile
import unittest
from pathlib import Path

from scripts import qemu_gl

_WITH_GL = 'name "virtio-gpu-pci", bus PCI\nname "virtio-gpu-gl-pci", bus PCI, alias "virtio-gpu-gl"\n'
_WITHOUT_GL = 'name "virtio-gpu-pci", bus PCI, alias "virtio-gpu"\n'

# A pin of the tests' own, so they follow no particular release.
_PIN = qemu_gl.Pin("https://example.invalid/qemu-gl", "v1.2.3-4", "0" * 64)


def _fake_qemu(directory: Path, name: str, device_list: str, rc: int = 0) -> Path:
    """An executable that prints `device_list` for `-device help`."""
    path = directory / name
    listing = directory / f"{name}.txt"
    listing.write_text(device_list)
    path.write_text(f'#!/bin/sh\ncat "{listing}"\nexit {rc}\n')
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


class Qemu3dDetectionTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.cache = self.tmp / "cache"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _fetched(self, device_list: str) -> Path:
        """Place a fake build where fetch() unpacks the pinned release."""
        binary = qemu_gl.local_binary("aarch64", _PIN, self.cache)
        binary.parent.mkdir(parents=True)
        return _fake_qemu(binary.parent, binary.name, device_list)

    def test_the_gl_device_is_recognised_in_the_device_list(self) -> None:
        self.assertTrue(
            qemu_gl.offers_gl_device(str(_fake_qemu(self.tmp, "gl", _WITH_GL)))
        )
        self.assertFalse(
            qemu_gl.offers_gl_device(str(_fake_qemu(self.tmp, "plain", _WITHOUT_GL)))
        )

    def test_a_missing_or_failing_binary_offers_nothing(self) -> None:
        self.assertFalse(qemu_gl.offers_gl_device(""))
        self.assertFalse(qemu_gl.offers_gl_device(str(self.tmp / "no-such-qemu")))
        self.assertFalse(
            qemu_gl.offers_gl_device(str(_fake_qemu(self.tmp, "broken", "", rc=1)))
        )

    def test_the_trees_qemu_wins_when_it_offers_gl(self) -> None:
        own = str(_fake_qemu(self.tmp, "own", _WITH_GL))
        self._fetched(_WITH_GL)
        self.assertEqual(qemu_gl.detect_3d(own, "aarch64", _PIN, self.cache), own)

    def test_the_fetched_build_stands_in_for_a_qemu_without_gl(self) -> None:
        own = str(_fake_qemu(self.tmp, "own", _WITHOUT_GL))
        fetched = self._fetched(_WITH_GL)
        self.assertEqual(
            qemu_gl.detect_3d(own, "aarch64", _PIN, self.cache), str(fetched)
        )

    def test_nothing_is_found_without_a_gl_qemu(self) -> None:
        own = str(_fake_qemu(self.tmp, "own", _WITHOUT_GL))
        self.assertEqual(qemu_gl.detect_3d(own, "aarch64", _PIN, self.cache), "")
        self._fetched(_WITHOUT_GL)
        self.assertEqual(qemu_gl.detect_3d(own, "aarch64", _PIN, self.cache), "")

    def test_the_macos_hint_names_the_repository_and_the_fetch_target(self) -> None:
        text = qemu_gl.hint("aarch64", "/opt/q", _PIN, "out/a64", host_os="Darwin")
        self.assertIn(_PIN.repository, text)
        self.assertIn(_PIN.release, text)
        self.assertIn("ninja -C out/a64 fetch-qemu-gl", text)
        self.assertNotIn(
            "fetch-qemu-gl", qemu_gl.hint("aarch64", "/opt/q", _PIN, host_os="Linux")
        )


class QemuGlFetchTest(unittest.TestCase):
    """fetch() against a local archive standing in for the release download."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.cache = self.tmp / "cache"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _archive(self, members: dict) -> bytes:
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:xz") as tar:
            for name, data in members.items():
                info = tarfile.TarInfo(name)
                info.size = len(data)
                info.mode = 0o755
                tar.addfile(info, io.BytesIO(data))
        return buf.getvalue()

    def _fetch(self, data: bytes, pinned: str) -> Path:
        """Fetch `data` as the release of a pin whose checksum is `pinned`,
        served from a directory laid out as the repository's release URLs."""
        served = self.tmp / "served"
        pin = qemu_gl.Pin(served.as_uri(), _PIN.release, pinned)
        asset = served / "releases" / "download" / pin.release / pin.archive
        asset.parent.mkdir(parents=True, exist_ok=True)
        asset.write_bytes(data)
        return qemu_gl.fetch(pin, self.cache)

    def test_an_archive_with_the_pinned_checksum_is_unpacked(self) -> None:
        data = self._archive(
            {f"{_PIN.archive_dir}/bin/qemu-system-aarch64": b"#!/bin/sh\n"}
        )
        target = self._fetch(data, hashlib.sha256(data).hexdigest())
        self.assertTrue((target / "bin" / "qemu-system-aarch64").is_file())

    def test_an_archive_with_another_checksum_is_refused_and_not_kept(self) -> None:
        data = self._archive({f"{_PIN.archive_dir}/bin/qemu-system-aarch64": b"x"})
        with self.assertRaises(RuntimeError):
            self._fetch(data, "0" * 64)
        self.assertFalse((self.cache / _PIN.archive).exists())
        self.assertFalse((self.cache / _PIN.archive_dir).exists())
        self.assertEqual(os.listdir(self.cache), [])

    # Regression: 2026-12-06-qemu-gl-partial-unpack (Copilot review, #134) -- an
    # extraction interrupted after creating bin/ left a partial tree that every
    # later fetch took for a finished one, so rerunning fetch-qemu-gl could not
    # repair it.
    def test_an_interrupted_unpack_is_redone_by_the_next_fetch(self) -> None:
        data = self._archive(
            {f"{_PIN.archive_dir}/bin/qemu-system-aarch64": b"#!/bin/sh\n"}
        )
        pinned = hashlib.sha256(data).hexdigest()
        self._fetch(data, pinned)
        binary = self.cache / _PIN.archive_dir / "bin" / "qemu-system-aarch64"
        # What an interrupted extraction leaves: the directories, not the files.
        binary.unlink()
        for marker in (self.cache / _PIN.archive_dir).glob(".complete*"):
            marker.unlink()
        self._fetch(data, pinned)
        self.assertTrue(binary.is_file(), "a partial unpack was reported ready")

    def test_a_member_leaving_the_cache_directory_is_refused(self) -> None:
        data = self._archive({"../escaped": b"x", f"{_PIN.archive_dir}/bin/q": b"x"})
        with self.assertRaises(RuntimeError):
            self._fetch(data, hashlib.sha256(data).hexdigest())
        self.assertFalse((self.tmp / "escaped").exists())


if __name__ == "__main__":
    unittest.main()

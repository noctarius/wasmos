#!/usr/bin/env python3
"""scripts/sdk_needed.py: the libraries a fixed-layout main module's link set
takes the C library from (docs/architecture/41-dynamic-libraries.md,
"Consumers in Other Languages"). It prints the manifest's [libraries] needed
list, and libc.wlp after it when a named library in the sysroot needs libc.wlp
-- libcbor.wlp, libvg.wlp and libui.wlp all do -- so the SDK drivers link no
libc.a beside the libc.wlp the link set loads anyway.

Regression: PR #814 review -- a fixed-layout main module naming libcbor.wlp but
not libc.wlp linked libc.a's malloc and service runtime while libcbor.wlp
loaded libc.wlp into the same link set: two allocators over the one heap the
module exports as __heap_base, and two runtimes.

Host-only: the manifest and the sysroot are written here, the libraries as
byte-built modules with a dylink.0 section (WebAssembly tool conventions,
DynamicLinking.md).
"""

import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPT = os.path.join(ROOT, "scripts", "sdk_needed.py")


def _name(text: str) -> bytes:
    raw = text.encode()
    return bytes([len(raw)]) + raw


def _library(needed: list[str]) -> bytes:
    """A module whose only section is dylink.0 naming `needed`."""
    mem_info = bytes([0, 0, 0, 0])
    names = bytes([len(needed)]) + b"".join(_name(n) for n in needed)
    subsections = bytes([1, len(mem_info)]) + mem_info + bytes([2, len(names)]) + names
    payload = _name("dylink.0") + subsections
    return b"\0asm\1\0\0\0" + bytes([0, len(payload)]) + payload


class SdkNeededTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = self._tmp.name
        self.libdir = os.path.join(self.dir, "lib")
        os.mkdir(self.libdir)
        for soname, needed in (
            ("libc.wlp", []),
            ("libcbor.wlp", ["libc.wlp"]),
            ("libvg.wlp", ["libc.wlp"]),
            ("libplain.wlp", []),
        ):
            with open(os.path.join(self.libdir, soname), "wb") as f:
                f.write(_library(needed))

    def tearDown(self):
        self._tmp.cleanup()

    def _needed(self, needed: list[str]) -> list[str]:
        manifest = os.path.join(self.dir, "linker.metadata")
        with open(manifest, "w", encoding="utf-8") as f:
            f.write("version = 1\n\n[libraries]\n")
            f.write("needed = [" + ", ".join(f'"{n}"' for n in needed) + "]\n")
        out = subprocess.run(
            [sys.executable, SCRIPT, manifest, self.libdir],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        return out.split()

    def test_a_library_that_needs_libc_brings_libc_wlp(self):
        self.assertEqual(
            self._needed(["libcbor.wlp", "libvg.wlp"]),
            ["libcbor.wlp", "libvg.wlp", "libc.wlp"],
        )

    def test_a_named_libc_wlp_is_listed_once_where_it_is_named(self):
        self.assertEqual(
            self._needed(["libc.wlp", "libcbor.wlp"]), ["libc.wlp", "libcbor.wlp"]
        )

    def test_libraries_that_do_not_need_libc_bring_nothing(self):
        self.assertEqual(self._needed(["libplain.wlp"]), ["libplain.wlp"])

    def test_a_library_outside_the_sysroot_is_not_read(self):
        self.assertEqual(self._needed(["libmine.wlp"]), ["libmine.wlp"])

    def test_an_empty_list_stays_empty(self):
        self.assertEqual(self._needed([]), [])


if __name__ == "__main__":
    unittest.main()

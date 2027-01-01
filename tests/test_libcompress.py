"""libcompress.wlp (wasmos/libcompress.h; docs/architecture/41-dynamic-libraries.md).

examples/c/libcompress_probe is a position-independent main module that needs
libcompress.wlp, and through it libz.wlp and the codec libraries the build
carries, from /wasmos/system/lib: a round trip of every method (or its
UNSUPPORTED_METHOD refusal when the build lacks it), AUTO detection, the
refusal of unknown, truncated and oversized input, streams moved in small
steps, a hostile zstd window refused under the default memory limit, and zip
archives -- one of every carried method written and read back, an entry read
in small steps, an entry extracted to /tmp and read back, a "../" name
refused, an entry that yields more than it declares (OVERSIZE), an encrypted
entry, an unknown method, a truncated archive, and an archive written to and
read from a file. Each check prints a line of its own, so a failure names it.

A fixed-layout main module in each other language
(examples/rust/libcompress_rust, examples/go/libcompress_go,
examples/zig/libcompress_zig, examples/assemblyscript/libcompress_as) takes
the library through the SDK's binding and prints one line of results: the
methods the build carries, then LANGUAGE_TAIL.

Every subject is a package a switch can leave out (WASMOS_LIB_COMPRESS and the
probes' own switches); the tests skip when the tree under test switched it
off.
"""

import os
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    build_config_disabled,
    build_config_enabled,
    default_config,
    requires_package,
)

LIBCOMPRESS = "system/lib/libcompress.wlp"
# Every check libcompress_probe makes, in the order it prints them.
CHECKS = [
    "round-deflate",
    "round-zlib",
    "round-gzip",
    "round-zstd",
    "round-bzip2",
    "round-xz",
    "round-lzma",
    "auto",
    "unknown",
    "truncated",
    "no-space",
    "stream-compress",
    "stream-decompress",
    "limit",
    "zip-write",
    "zip-read",
    "zip-entry-read",
    "zip-extract",
    "zip-slip",
    "zip-bomb",
    "zip-encrypted",
    "zip-unsupported",
    "zip-truncated",
    "zip-path",
]
RESULT = re.compile(rb"libcompress_probe: (\S+) (ok|FAIL[^\r\n]*)")
SUMMARY = re.compile(rb"libcompress_probe: (\d+) passed (\d+) failed")
METHODS = re.compile(rb"libcompress_probe: methods 0x([0-9a-f]+)")
# What every language probe prints after the methods mask: 448 bytes
# gzip-compressed and decompressed (0, 0, 448, the same bytes); gzip detected
# (3); the gzip bytes through an AUTO stream a byte at a time
# (WASMOS_COMPRESS_END, 448); a zip archive of them written and read back (0,
# 1 entry, 0, 448, the same bytes); "hello" detected as no format
# (WASMOS_ERR_COMPRESS_UNKNOWN_FORMAT, -0x00370002).
LANGUAGE_TAIL = (
    b" gzip 0 0 448 1 detect 3 stream 1 448 zip 0 1 0 448 1 unknown -3604482"
)
# Kernel log: a link-set member instantiated from its package's AOT binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for libcompress.wlp"


def expected_methods() -> int:
    """wasmos_compress_methods() of the tree under test: deflate, zlib and
    gzip always (bits 1-3), and zstd (4), bzip2 (5), xz and lzma (6, 7) as
    their libraries' switches leave them on."""
    mask = (1 << 1) | (1 << 2) | (1 << 3)
    if not build_config_disabled("WASMOS_LIB_ZSTD"):
        mask |= 1 << 4
    if not build_config_disabled("WASMOS_LIB_BZIP2"):
        mask |= 1 << 5
    if not build_config_disabled("WASMOS_LIB_LZMA"):
        mask |= (1 << 6) | (1 << 7)
    return mask


@requires_package(LIBCOMPRESS, "/examples/probes/libcompress_probe.wap")
class LibcompressProbeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.send_command("cd /examples/probes", timeout_s=30)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _run_probe(self) -> None:
        start = self.session.send_command("libcompress_probe", timeout_s=60)
        if not self.session.expect_from(start, SUMMARY, timeout_s=120):
            self.fail(
                f"libcompress_probe printed no summary\n--- tail ---\n{self.session.tail()}\n"
            )
        summary = SUMMARY.search(self.session.buf, start)
        methods = METHODS.search(self.session.buf, start)
        results = RESULT.findall(self.session.buf, start)
        failed = [
            f"{name.decode()}: {verdict.decode()}"
            for name, verdict in results
            if verdict != b"ok"
        ]
        self.assertEqual(failed, [], "libcompress checks failed")
        self.assertEqual(
            [name.decode() for name, _ in results],
            CHECKS,
            "the probe did not make every check",
        )
        self.assertEqual(
            (int(summary.group(1)), int(summary.group(2))), (len(CHECKS), 0), "summary"
        )
        self.assertIsNotNone(methods, "the probe printed no methods mask")
        self.assertEqual(int(methods.group(1), 16), expected_methods(), "methods")

    def test_a_every_check_passes(self):
        self._run_probe()

    def test_b_the_library_loads_again_after_the_process_exits(self):
        for _ in range(2):
            self._run_probe()

    @unittest.skipUnless(
        build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"),
        "the tree does not load AOT binaries of link sets",
    )
    def test_c_the_library_runs_from_its_aot_binary(self):
        self._run_probe()
        log = self.session.syslog_tail(1 << 20)
        self.assertIn(
            AOT_MEMBER,
            log,
            f"libcompress.wlp not from AOT\n--- kernel log ---\n{log[-4096:]}",
        )


@requires_package(LIBCOMPRESS)
class LibcompressLanguagesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.send_command("cd /examples/probes", timeout_s=30)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _runs(self, command: str) -> None:
        start = self.session.send_command(command, timeout_s=60)
        line = command.encode() + b": methods %d" % expected_methods() + LANGUAGE_TAIL
        if not self.session.expect_from(start, line, timeout_s=60):
            self.fail(f"{command}: no {line!r}\n--- tail ---\n{self.session.tail()}\n")

    @requires_package("/examples/probes/libcompress_rust.wap")
    def test_rust(self):
        self._runs("libcompress_rust")

    @requires_package("/examples/probes/libcompress_go.wap")
    def test_go(self):
        self._runs("libcompress_go")

    @requires_package("/examples/probes/libcompress_zig.wap")
    def test_zig(self):
        self._runs("libcompress_zig")

    @requires_package("/examples/probes/libcompress_as.wap")
    def test_assemblyscript(self):
        self._runs("libcompress_as")


if __name__ == "__main__":
    unittest.main()

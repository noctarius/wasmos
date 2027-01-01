"""liblzma.wlp (wasmos/liblzma.h and liblzma's API; docs/architecture/41-dynamic-libraries.md).

examples/c/liblzma_probe is a position-independent main module that needs
liblzma.wlp from /wasmos/system/lib: the stream the xz CLI wrote at its
defaults (preset 6, whose 8 MiB dictionary the decoder holds), two streams
with stream padding between them and trailing bytes, round trips at preset
0 (CRC64) and preset 1 (SHA-256), streams moved in small steps, a stream's
memory limit refusing the reference stream's dictionary, the refusal of a
truncated input, a bad check value, a short output and an invalid preset,
and liblzma's own lzma_alone_encoder / lzma_alone_decoder /
lzma_version_string, which the library exports unchanged for C code written
against liblzma. Each check prints a line of its own, so a failure names it.

A fixed-layout main module in each other language
(examples/rust/liblzma_rust, examples/go/liblzma_go,
examples/zig/liblzma_zig, examples/assemblyscript/liblzma_as) takes the
library through the SDK's binding and prints one line of results
(LANGUAGE_TAIL).

Every subject is a package a switch can leave out (WASMOS_LIB_LZMA and the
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
    build_config_enabled,
    default_config,
    requires_package,
)

LIBLZMA = "system/lib/liblzma.wlp"
# Every check liblzma_probe makes, in the order it prints them.
CHECKS = [
    "reference",
    "multi-stream",
    "trailing",
    "round-fast",
    "round-sha256",
    "stream-compress",
    "stream-decompress",
    "memlimit",
    "truncated",
    "bad-check",
    "no-space",
    "invalid",
    "lzma-api",
]
RESULT = re.compile(rb"liblzma_probe: (\S+) (ok|FAIL[^\r\n]*)")
SUMMARY = re.compile(rb"liblzma_probe: (\d+) passed (\d+) failed")
# What every language probe prints after its name: the xz CLI's preset-0
# stream of "hello hello hello hello hello" decompressed (0, 29 bytes) and two
# copies of it with four bytes of stream padding between them (0, 58); 448
# bytes compressed at preset 0 and decompressed (0, 0, 448, the same bytes);
# the stream with a flipped CRC64 byte (WASMOS_ERR_LZMA_DATA, -0x00350001)
# and without its last byte (WASMOS_ERR_LZMA_TRUNCATED, -0x00350002); the
# stream through a stream a byte at a time (WASMOS_LZMA_END, 29 bytes); a
# stream limited to 64 KiB (wasmos_lzma_set_memlimit) refusing the stream's
# 256 KiB dictionary (WASMOS_ERR_LZMA_TOO_LARGE, -0x00350005).
LANGUAGE_TAIL = (
    b": hello 0 29 two 0 58 round 0 0 448 1"
    b" corrupt -3473409 truncated -3473410 stream 1 29 max -3473413"
)
# Kernel log: a link-set member instantiated from its package's AOT binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for liblzma.wlp"


@requires_package(LIBLZMA, "/examples/probes/liblzma_probe.wap")
class LiblzmaProbeTest(unittest.TestCase):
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
        start = self.session.send_command("liblzma_probe", timeout_s=60)
        if not self.session.expect_from(start, SUMMARY, timeout_s=90):
            self.fail(
                f"liblzma_probe printed no summary\n--- tail ---\n{self.session.tail()}\n"
            )
        summary = SUMMARY.search(self.session.buf, start)
        results = RESULT.findall(self.session.buf, start)
        failed = [
            f"{name.decode()}: {verdict.decode()}"
            for name, verdict in results
            if verdict != b"ok"
        ]
        self.assertEqual(failed, [], "liblzma checks failed")
        self.assertEqual(
            [name.decode() for name, _ in results],
            CHECKS,
            "the probe did not make every check",
        )
        self.assertEqual(
            (int(summary.group(1)), int(summary.group(2))), (len(CHECKS), 0), "summary"
        )

    def test_a_every_check_passes(self):
        self._run_probe()

    def test_b_the_library_loads_again_after_the_process_exits(self):
        for _ in range(3):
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
            f"liblzma.wlp not from AOT\n--- kernel log ---\n{log[-4096:]}",
        )


@requires_package(LIBLZMA)
class LiblzmaLanguagesTest(unittest.TestCase):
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
        line = command.encode() + LANGUAGE_TAIL
        if not self.session.expect_from(start, line, timeout_s=60):
            self.fail(f"{command}: no {line!r}\n--- tail ---\n{self.session.tail()}\n")

    @requires_package("/examples/probes/liblzma_rust.wap")
    def test_rust(self):
        self._runs("liblzma_rust")

    @requires_package("/examples/probes/liblzma_go.wap")
    def test_go(self):
        self._runs("liblzma_go")

    @requires_package("/examples/probes/liblzma_zig.wap")
    def test_zig(self):
        self._runs("liblzma_zig")

    @requires_package("/examples/probes/liblzma_as.wap")
    def test_assemblyscript(self):
        self._runs("liblzma_as")


if __name__ == "__main__":
    unittest.main()

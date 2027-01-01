"""libbz2.wlp (wasmos/libbz2.h and libbzip2's API; docs/architecture/41-dynamic-libraries.md).

examples/c/libbz2_probe is a position-independent main module that needs
libbz2.wlp from /wasmos/system/lib: the stream the bzip2 CLI wrote,
concatenated streams and trailing bytes, round trips at the fastest and the
default level, streams moved in small steps (the decompressing one with the
small-memory decoder), a stream's block size cap refusing a larger block,
the refusal of a truncated, corrupt and over-large input and of an invalid
level, and libbzip2's own BZ2_bzBuffToBuffCompress /
BZ2_bzBuffToBuffDecompress / BZ2_bzlibVersion, which the library exports
unchanged for C code written against libbzip2. Each check prints a line of
its own, so a failure names it.

A fixed-layout main module in each other language
(examples/rust/libbz2_rust, examples/go/libbz2_go, examples/zig/libbz2_zig,
examples/assemblyscript/libbz2_as) takes the library through the SDK's
binding and prints one line of results (LANGUAGE_TAIL).

Every subject is a package a switch can leave out (WASMOS_LIB_BZIP2 and the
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

LIBBZ2 = "system/lib/libbz2.wlp"
# Every check libbz2_probe makes, in the order it prints them.
CHECKS = [
    "reference",
    "concatenated",
    "trailing",
    "round-default",
    "round-fast",
    "stream-compress",
    "stream-decompress",
    "block-max",
    "truncated",
    "corrupt",
    "no-space",
    "invalid",
    "bzip2-api",
]
RESULT = re.compile(rb"libbz2_probe: (\S+) (ok|FAIL[^\r\n]*)")
SUMMARY = re.compile(rb"libbz2_probe: (\d+) passed (\d+) failed")
# What every language probe prints after its name: the bzip2 CLI's stream of
# "hello hello hello hello hello" decompressed (0, 29 bytes) and two copies
# of it back to back (0, 58); 448 bytes compressed at level 1 and
# decompressed (0, 0, 448, the same bytes); the stream with a flipped CRC
# byte (WASMOS_ERR_BZIP2_DATA, -0x00340001) and without its last byte
# (WASMOS_ERR_BZIP2_TRUNCATED, -0x00340002); the stream through a
# small-memory stream a byte at a time (WASMOS_BZ2_END, 29 bytes); a stream
# capped at level-1 blocks (wasmos_bz2_set_block_max) refusing its level-9
# header (WASMOS_ERR_BZIP2_TOO_LARGE, -0x00340005).
LANGUAGE_TAIL = (
    b": hello 0 29 two 0 58 round 0 0 448 1"
    b" corrupt -3407873 truncated -3407874 stream 1 29 max -3407877"
)
# Kernel log: a link-set member instantiated from its package's AOT binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for libbz2.wlp"


@requires_package(LIBBZ2, "/examples/probes/libbz2_probe.wap")
class Libbz2ProbeTest(unittest.TestCase):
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
        start = self.session.send_command("libbz2_probe", timeout_s=60)
        if not self.session.expect_from(start, SUMMARY, timeout_s=90):
            self.fail(
                f"libbz2_probe printed no summary\n--- tail ---\n{self.session.tail()}\n"
            )
        summary = SUMMARY.search(self.session.buf, start)
        results = RESULT.findall(self.session.buf, start)
        failed = [
            f"{name.decode()}: {verdict.decode()}"
            for name, verdict in results
            if verdict != b"ok"
        ]
        self.assertEqual(failed, [], "libbz2 checks failed")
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
            f"libbz2.wlp not from AOT\n--- kernel log ---\n{log[-4096:]}",
        )


@requires_package(LIBBZ2)
class Libbz2LanguagesTest(unittest.TestCase):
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

    @requires_package("/examples/probes/libbz2_rust.wap")
    def test_rust(self):
        self._runs("libbz2_rust")

    @requires_package("/examples/probes/libbz2_go.wap")
    def test_go(self):
        self._runs("libbz2_go")

    @requires_package("/examples/probes/libbz2_zig.wap")
    def test_zig(self):
        self._runs("libbz2_zig")

    @requires_package("/examples/probes/libbz2_as.wap")
    def test_assemblyscript(self):
        self._runs("libbz2_as")


if __name__ == "__main__":
    unittest.main()

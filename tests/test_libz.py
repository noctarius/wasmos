"""libz.wlp (wasmos/libz.h and zlib's API; docs/architecture/41-dynamic-libraries.md).

examples/c/libz_probe is a position-independent main module that needs
libz.wlp from /wasmos/system/lib: the published CRC-32 and Adler-32 check
values, streams CPython's reference zlib wrote, a round trip in each format,
streams moved in small steps, the refusal of a truncated, corrupt,
dictionary-bound, over-long and over-large input and of an invalid format,
and zlib's own compress2 / uncompress / crc32, which the library exports
unchanged for C code written against zlib. Each check prints a line of its
own, so a failure names it.

A fixed-layout main module in each other language (examples/rust/libz_rust,
examples/go/libz_go, examples/zig/libz_zig, examples/assemblyscript/libz_as)
takes the library through the SDK's binding and prints one line of results
(LANGUAGE_TAIL).

Every subject is a package a switch can leave out (WASMOS_LIB_ZLIB and the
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

LIBZ = "system/lib/libz.wlp"
# Every check libz_probe makes, in the order it prints them.
CHECKS = [
    "crc32",
    "adler32",
    "zlib-reference",
    "gzip-reference",
    "auto-gzip",
    "round-deflate",
    "round-zlib",
    "round-gzip",
    "stream-deflate",
    "stream-inflate",
    "truncated",
    "corrupt",
    "dictionary",
    "trailing",
    "no-space",
    "invalid",
    "zlib-api",
]
RESULT = re.compile(rb"libz_probe: (\S+) (ok|FAIL[^\r\n]*)")
SUMMARY = re.compile(rb"libz_probe: (\d+) passed (\d+) failed")
# What every language probe prints after its name: the CRC-32 of "123456789"
# (0xcbf43926) and the Adler-32 of "Wikipedia" (0x11e60398); 448 bytes
# compressed as gzip and decompressed as WASMOS_Z_AUTO (0, 0, 448, the same
# bytes); CPython's zlib "hello" (0, 5 bytes); that stream with a flipped
# check value (WASMOS_ERR_ZLIB_DATA, -0x00320001) and without its last byte
# (WASMOS_ERR_ZLIB_TRUNCATED, -0x00320002); CPython's gzip "hello" through a
# stream a byte at a time (WASMOS_Z_END, 5 bytes).
LANGUAGE_TAIL = (
    b": crc32 3421780262 adler32 300286872 round 0 0 448 1 hello 0 5"
    b" corrupt -3276801 truncated -3276802 stream 1 5"
)
# Kernel log: a link-set member instantiated from its package's AOT binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for libz.wlp"


@requires_package(LIBZ, "/examples/probes/libz_probe.wap")
class LibzProbeTest(unittest.TestCase):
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
        start = self.session.send_command("libz_probe", timeout_s=60)
        if not self.session.expect_from(start, SUMMARY, timeout_s=90):
            self.fail(
                f"libz_probe printed no summary\n--- tail ---\n{self.session.tail()}\n"
            )
        summary = SUMMARY.search(self.session.buf, start)
        results = RESULT.findall(self.session.buf, start)
        failed = [
            f"{name.decode()}: {verdict.decode()}"
            for name, verdict in results
            if verdict != b"ok"
        ]
        self.assertEqual(failed, [], "libz checks failed")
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
            f"libz.wlp not from AOT\n--- kernel log ---\n{log[-4096:]}",
        )


@requires_package(LIBZ)
class LibzLanguagesTest(unittest.TestCase):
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

    @requires_package("/examples/probes/libz_rust.wap")
    def test_rust(self):
        self._runs("libz_rust")

    @requires_package("/examples/probes/libz_go.wap")
    def test_go(self):
        self._runs("libz_go")

    @requires_package("/examples/probes/libz_zig.wap")
    def test_zig(self):
        self._runs("libz_zig")

    @requires_package("/examples/probes/libz_as.wap")
    def test_assemblyscript(self):
        self._runs("libz_as")


if __name__ == "__main__":
    unittest.main()

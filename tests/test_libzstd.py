"""libzstd.wlp (wasmos/libzstd.h and zstd's API; docs/architecture/41-dynamic-libraries.md).

examples/c/libzstd_probe is a position-independent main module that needs
libzstd.wlp from /wasmos/system/lib: frames CPython's compression.zstd and the
zstd CLI wrote, their content size and length, concatenated and skippable
frames, round trips at a negative, the default and a strong level, streams
moved in small steps, a stream's window cap refusing a wider frame, the refusal of a truncated, corrupt,
dictionary-bound, too-large-window and over-large input and of an invalid
level, and zstd's own ZSTD_compress / ZSTD_decompress /
ZSTD_getFrameContentSize, which the library exports unchanged for C code
written against zstd. Each check prints a line of its own, so a failure
names it.

A fixed-layout main module in each other language
(examples/rust/libzstd_rust, examples/go/libzstd_go,
examples/zig/libzstd_zig, examples/assemblyscript/libzstd_as) takes the
library through the SDK's binding and prints one line of results
(LANGUAGE_TAIL).

Every subject is a package a switch can leave out (WASMOS_LIB_ZSTD and the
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

LIBZSTD = "system/lib/libzstd.wlp"
# Every check libzstd_probe makes, in the order it prints them.
CHECKS = [
    "reference-sized",
    "reference-streamed",
    "content-size",
    "size-unknown",
    "frame-length",
    "concatenated",
    "round-default",
    "round-fast",
    "round-strong",
    "stream-compress",
    "stream-decompress",
    "window-max",
    "truncated",
    "corrupt",
    "dictionary",
    "too-large",
    "no-space",
    "invalid",
    "zstd-api",
]
RESULT = re.compile(rb"libzstd_probe: (\S+) (ok|FAIL[^\r\n]*)")
SUMMARY = re.compile(rb"libzstd_probe: (\d+) passed (\d+) failed")
# What every language probe prints after its name: the content size of
# CPython's frame of "hello hello hello hello hello" (29); the zstd CLI's
# frame of it decompressed (0, 29 bytes); 448 bytes compressed at level 19
# and decompressed (0, 0, 448, the same bytes); the CLI frame with a flipped
# checksum (WASMOS_ERR_ZSTD_DATA, -0x00330001) and without its last byte
# (WASMOS_ERR_ZSTD_TRUNCATED, -0x00330002); CPython's frame through a stream
# capped at a 1 KiB window (wasmos_zstd_set_window_max) a byte at a time
# (WASMOS_ZSTD_END, 29 bytes).
LANGUAGE_TAIL = (
    b": size 29 hello 0 29 round 0 0 448 1"
    b" corrupt -3342337 truncated -3342338 stream 1 29"
)
# Kernel log: a link-set member instantiated from its package's AOT binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for libzstd.wlp"


@requires_package(LIBZSTD, "/examples/probes/libzstd_probe.wap")
class LibzstdProbeTest(unittest.TestCase):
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
        start = self.session.send_command("libzstd_probe", timeout_s=60)
        if not self.session.expect_from(start, SUMMARY, timeout_s=90):
            self.fail(
                f"libzstd_probe printed no summary\n--- tail ---\n{self.session.tail()}\n"
            )
        summary = SUMMARY.search(self.session.buf, start)
        results = RESULT.findall(self.session.buf, start)
        failed = [
            f"{name.decode()}: {verdict.decode()}"
            for name, verdict in results
            if verdict != b"ok"
        ]
        self.assertEqual(failed, [], "libzstd checks failed")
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
            f"libzstd.wlp not from AOT\n--- kernel log ---\n{log[-4096:]}",
        )


@requires_package(LIBZSTD)
class LibzstdLanguagesTest(unittest.TestCase):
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

    @requires_package("/examples/probes/libzstd_rust.wap")
    def test_rust(self):
        self._runs("libzstd_rust")

    @requires_package("/examples/probes/libzstd_go.wap")
    def test_go(self):
        self._runs("libzstd_go")

    @requires_package("/examples/probes/libzstd_zig.wap")
    def test_zig(self):
        self._runs("libzstd_zig")

    @requires_package("/examples/probes/libzstd_as.wap")
    def test_assemblyscript(self):
        self._runs("libzstd_as")


if __name__ == "__main__":
    unittest.main()

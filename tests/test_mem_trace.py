"""The copy trace: libc's memory functions timed by the kernel.

examples/c/memtrace_probe first prints the trace host calls' answers:
trace_end of a span that is not open, trace_begin of an unknown kind, and an
empty CALIBRATE span. A kernel built with WASMOS_TRACE_MEM answers
WASMOS_NOENT, WASMOS_INVAL and 0/0; one built without it WASMOS_UNSUPPORTED to
each, so this half runs on every configuration.

With the trace, the probe's workload (memcpy 37 x 65536 bytes, memmove 11 x
200000, memset 5 x 3000000) must appear in the "[memtrace]" lines the kernel
logs when the process is reaped, with exactly those calls and bytes in the
right log2 buckets, a positive time on aarch64 (an x86_64 CPU without an
invariant TSC counts in 4 ms ticks), and a calibration line with at least the
64 empty spans libc issues on its first traced call
(docs/architecture/25-diagnostics-status.md, "Copy Trace"). Both variants are
checked: memtrace_probe takes the traced functions from libc.a,
memtrace_probe_pie from libc.wlp. A trace-enabled tree is the defconfig plus
configs/fragments/trace-mem.config.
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
    default_build_dir,
    default_config,
    guest_arch,
    requires_package,
)

WASMOS_INVAL = -1
WASMOS_NOENT = -4
WASMOS_UNSUPPORTED = -7
ANSWERS = re.compile(
    rb"memtrace_probe: unopened=(-?\d+) invalid=(-?\d+) pair=(-?\d+)/(-?\d+)"
)
LINE = re.compile(
    r"\[memtrace\] pid=(\d+) name=(\S+) op=(\w+) bucket=(\d+) calls=(\d+) "
    r"bytes=(\d+) ns=(\d+) net_ns=(\d+)"
)
CALIBRATION = re.compile(
    r"\[memtrace\] pid=\d+ name=(\S+) op=calibrate pairs=(\d+) min_ns=(\d+) "
    r"mean_ns=(\d+)"
)
# op -> (bucket lower bound, calls, bytes)
WORKLOAD = {
    "memcpy": (65536, 37, 37 * 65536),
    "memmove": (131072, 11, 11 * 200000),
    "memset": (2097152, 5, 5 * 3000000),
}


@requires_package(
    "/examples/probes/memtrace_probe.wap", "/examples/probes/memtrace_probe_pie.wap"
)
class MemTraceTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.traced = build_config_enabled("WASMOS_TRACE_MEM", default_build_dir())
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        start = cls.session.send_command("cd /examples/probes")
        cls.session.expect_from(start, b"/examples/probes wamos>", timeout_s=10)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _run(self, program: str) -> bytes:
        start = self.session.send_command(program)
        self.session.expect_from(start, b"memtrace_probe: done", timeout_s=60)
        self.session.expect_from(start, b"wamos>", timeout_s=30)
        out = bytes(self.session.buf[start:])
        self.assertIn(b"memtrace_probe: done", out, f"{program}\n{out!r}")
        return out

    def _check(self, program: str, package: str):
        out = self._run(program)
        answers = ANSWERS.search(out)
        self.assertIsNotNone(answers, f"{program}: no answers\n{out!r}")
        got = tuple(int(v) for v in answers.groups())
        if not self.traced:
            self.assertEqual(got, (WASMOS_UNSUPPORTED,) * 4)
            return
        self.assertEqual(got, (WASMOS_NOENT, WASMOS_INVAL, 0, 0))

        log = self.session.syslog_wait_count(
            f"name={package} op=calibrate", 1, timeout_s=30
        )
        self.assertTrue(log, f"{package}: no [memtrace] calibration line")
        lines = [m for m in LINE.finditer(log) if m.group(2) == package]
        for op, (bucket, calls, nbytes) in WORKLOAD.items():
            rows = [m for m in lines if m.group(3) == op and int(m.group(4)) == bucket]
            self.assertEqual(len(rows), 1, f"{package} {op} bucket {bucket}:\n{log}")
            row = rows[0]
            self.assertEqual(int(row.group(5)), calls, f"{package} {op} calls")
            self.assertEqual(int(row.group(6)), nbytes, f"{package} {op} bytes")
            if guest_arch() == "aarch64":
                # The generic timer resolves a few tens of nanoseconds. An
                # x86_64 CPU without an invariant TSC (QEMU TCG) counts
                # nanoseconds in 4 ms ticks, so a sum of short spans may be 0.
                self.assertGreater(int(row.group(7)), 0, f"{package} {op} ns")
            self.assertLessEqual(
                int(row.group(8)), int(row.group(7)), f"{package} {op}"
            )
        cal = [m for m in CALIBRATION.finditer(log) if m.group(1) == package]
        self.assertEqual(len(cal), 1, f"{package} calibration:\n{log}")
        # 64 from libc's first traced call and 1 from the probe itself.
        self.assertGreaterEqual(int(cal[0].group(2)), 65)
        self.assertLessEqual(int(cal[0].group(3)), int(cal[0].group(4)))

    def test_libc_a_calls_are_traced(self):
        self._check("memtrace_probe", "memtrace-probe")

    def test_libc_wlp_calls_are_traced(self):
        self._check("memtrace_probe_pie", "memtrace-probe-pie")


if __name__ == "__main__":
    unittest.main()

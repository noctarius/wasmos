"""The clock_monotonic_ns host call: a monotonic nanosecond clock for guests.

examples/c/clock_probe (staged in /examples/probes, examples/c/BUILD.py) reads
the clock and prints one verdict line: 20,000 consecutive reads never step
backwards, a 20 ms sched_sleep_ms spans at least 20 ms of it (less the
calibration slack x86_64's separately calibrated TSC and LAPIC tick need) and
less than a second, over a 200 ms sleep the clock advances at the scheduler
tick's rate to within two ticks, and an out-of-range `ns` is refused with
WASMOS_ERR_KERNEL_BAD_POINTER (docs/architecture/07-scheduling-and-preemption.md,
"Nanosecond Clock").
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

from qemu_test_framework import QemuSession, default_config, requires_package

VERDICT = re.compile(rb"clock-probe: (ok [^\r\n]*|FAILED[^\r\n]*)")


@requires_package("/examples/probes/clock_probe.wap")
class ClockMonotonicTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_clock_is_monotonic_and_runs_at_the_tick_rate(self):
        start = self.session.send_command("cd /examples/probes")
        self.session.expect_from(start, b"/examples/probes wamos>", timeout_s=10)
        start = self.session.send_command("clock_probe")
        self.session.expect_from(start, VERDICT, timeout_s=60)
        out = bytes(self.session.buf[start:])
        match = VERDICT.search(out)
        self.assertIsNotNone(match, f"clock_probe: no verdict\n{out!r}")
        self.assertTrue(match.group(1).startswith(b"ok "), f"clock_probe\n{out!r}")


if __name__ == "__main__":
    unittest.main()

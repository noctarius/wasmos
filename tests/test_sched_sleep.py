"""sched_sleep_ms blocks a guest for at least the time it asks for.

examples/c/sleep_probe measures its sleeps against the scheduler clock and
prints one verdict line (staged in /boot/examples, examples/c/BUILD.py): a sleep lasts at least the ticks its milliseconds round
up to, a message queued on the caller's own endpoint does not end it, sleep(0)
returns 0, a negative duration is refused with WASMOS_INVAL, and libc usleep and
sleep go through the same call. Both runtimes link the call, so the case runs
under WARP and wasm3 alike.
"""

import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package

OK = b"sleep-probe: ok"


@requires_package("examples/sleep_probe.wap")
class SchedSleepTest(unittest.TestCase):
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

    def test_sleep_lasts_its_duration_and_refuses_a_negative_one(self):
        mark = self.session.mark()
        self.session.send("cd /boot/examples")
        self.session.expect_from(mark, b"/boot/examples wamos>", timeout_s=10)
        mark = self.session.mark()
        self.session.send("sleep_probe")
        self.session.expect_from(mark, b"sleep-probe: ", timeout_s=60)
        self.session.expect_from(mark, b"\n", timeout_s=10)
        out = bytes(self.session.buf[mark:])
        self.assertIn(OK, out, f"sleep_probe\n{out!r}")


if __name__ == "__main__":
    unittest.main()

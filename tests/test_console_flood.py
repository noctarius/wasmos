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

from qemu_test_framework import QemuSession, default_config

PAYLOAD = b"abcdefghijklmnopqrstuvwxyz0123456789"
FLOOD_LINE = re.compile(rb"flood (\d{5}) ([^\r\n]*)")
COUNT = 2000


class ConsoleFloodTests(unittest.TestCase):
    """A process's console output reaches its terminal whole and in order.

    Regression: 2026-12-01-console-ring-overflow-reorders
    Output that did not fit the vt's 16 KiB console ring was transmitted on COM1
    by the kernel directly, ahead of the text still waiting in the ring, so a
    burst larger than the vt drained between two wakes arrived with lines split
    and spliced out of order -- `lsipc` output on wasm3 and aarch64 had a later
    line inside an earlier one. The overflow also never reached the slot's
    screen.
    """

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=False)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_a_burst_larger_than_the_ring_arrives_in_order(self):
        start = self.session.send_command(f"console_flood {COUNT}", timeout_s=20)
        if not self.session.expect_from(start, b"flood done", timeout_s=180):
            self.fail(
                f"the flood never finished.\n--- tail ---\n{self.session.tail()}\n"
            )
        out = bytes(self.session.buf[start:])
        lines = FLOOD_LINE.findall(out)
        numbers = [int(n) for n, _ in lines]
        broken = [(n, p) for n, p in lines if p != PAYLOAD]
        self.assertEqual(
            broken[:5],
            [],
            f"{len(broken)} line(s) arrived with text spliced into them",
        )
        self.assertEqual(
            numbers,
            list(range(COUNT)),
            "every line arrives exactly once, in the order it was written "
            f"(got {len(numbers)} lines; first out of place at index "
            f"{next((i for i, n in enumerate(numbers) if n != i), None)})",
        )


if __name__ == "__main__":
    unittest.main()

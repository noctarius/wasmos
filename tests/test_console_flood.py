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
# Two concurrent writers' lines, each longer than the kernel's 127-byte copy
# chunk: a "floodX NNNNN " prefix and a 200-character payload, three to a write,
# so one write of complete lines is larger than a console record (255 bytes).
LONG_COUNT = 402
LONG_LENGTH = 200
LONG_BATCH = 3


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

    def test_two_writers_do_not_cut_each_others_long_lines(self):
        """Regression: #407 -- the kernel copied a console write into its ring in
        127-byte chunks and released the serial lock between them, so a line
        longer than that was cut wherever another writer's output landed in
        between: "[volume-manager] volume id=... inst" + a whole
        "[partition-manager] ..." line + "ance=...". Two writers' lines may
        interleave, line by line; neither may cut a line of the other. Each
        write carries three complete 214-byte lines, so it spans several
        records and is cut only at its line ends."""
        start = self.session.send_command(
            f"spawn console_flood {LONG_COUNT} {LONG_LENGTH} A {LONG_BATCH}",
            timeout_s=20,
        )
        # Typed blind: writer A's lines bury the command's echo, which
        # send_command would wait for.
        self.session.send(f"console_flood {LONG_COUNT} {LONG_LENGTH} B {LONG_BATCH}")
        for tag in (b"A", b"B"):
            if not self.session.expect_from(
                start, b"flood" + tag + b" done", timeout_s=180
            ):
                self.fail(
                    f"flood {tag!r} never finished.\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )
        out = bytes(self.session.buf[start:])
        want = (PAYLOAD * 8)[:LONG_LENGTH]
        for tag in (b"A", b"B"):
            lines = re.findall(rb"flood" + tag + rb" (\d{5}) ([^\r\n]*)", out)
            cut = [(n, p) for n, p in lines if p != want]
            self.assertEqual(
                cut[:3],
                [],
                f"{len(cut)} of writer {tag!r}'s lines were cut by other output",
            )
            self.assertEqual(
                [int(n) for n, _ in lines],
                list(range(LONG_COUNT)),
                f"writer {tag!r}'s lines arrive whole, once each and in order",
            )


if __name__ == "__main__":
    unittest.main()

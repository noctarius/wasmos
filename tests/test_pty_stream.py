"""A pseudo slot's output reaches its master as bytes, through a full ring.

A pseudo slot's master owns a byte ring it lends the vt and a doorbell it
grants it; the vt writes the slot's output into the ring and holds back what
does not fit until the master's reads make room
(docs/architecture/19-virtual-terminal.md, "Pseudo Slots").
examples/c/pty_stream_probe is such a master: it drains a 1 KiB ring at 128
bytes a millisecond while the child it runs on the slot prints its window size
and then numbered lines as fast as it can, and reports what arrived:

- every line arrives once, in order, and the vt reports no dropped output,
  although the ring was found full on many reads,
- the vt refuses a window of 0 columns, and the child reads the size its
  master set (VT_IPC_GET_WINSIZE_REQ),
- the vt refuses three streams: a ring in a buffer pages larger than the ring
  (the vt maps the whole buffer), the vt's own notification endpoint as a
  slot's doorbell, and the first slot's ring for a second slot -- which the
  master then closes, and the burst still runs through the first slot's ring.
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

PROBE = "/examples/probes/pty_stream_probe.wap"
# The child prints this many 64-byte lines: 128 KiB, the 1 KiB ring's size
# many times over and half the vt's backlog for a slot (VT_PTY_BACKLOG_MAX).
LINES = 2048
RESULT = re.compile(rb"\[pty-stream\] (ok|FAIL)[^\r\n]*")
OK = re.compile(
    rb"\[pty-stream\] ok lines (\d+) bytes (\d+) winsize (\d+)x(\d+) full (\d+)"
    rb" refused (\d+)"
)


@requires_package("/examples/probes/pty_stream_probe.wap")
class PtyStreamTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_a_burst_through_a_full_ring_arrives_whole_with_the_window_size(self):
        start = self.session.send_command(f"{PROBE} {LINES}", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, RESULT, timeout_s=90),
            f"the probe reported nothing\n--- tail ---\n{self.session.tail()}\n",
        )
        out = bytes(self.session.buf[start:])
        found = OK.search(out)
        self.assertIsNotNone(
            found,
            f"the probe failed: {RESULT.search(out).group(0)!r}\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        lines, nbytes, cols, rows, full, refused = (int(g) for g in found.groups())
        self.assertEqual(lines, LINES)
        # Each line and the end line with "\r\n" (ONLCR), and the size line.
        self.assertGreaterEqual(nbytes, LINES * 65)
        self.assertEqual((cols, rows), (100, 30))
        self.assertGreater(full, 0, "the ring was never found full")
        self.assertEqual(refused, 3, "the vt took a stream it must refuse")


if __name__ == "__main__":
    unittest.main()

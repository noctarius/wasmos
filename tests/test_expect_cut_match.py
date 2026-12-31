#!/usr/bin/env python3
"""A regex match `expect_from`/`expect` accepts is the whole of what it names.

The serial pump stops at its deadline wherever the bytes happen to be, so the
buffer can end in the middle of a number. A pattern ending in a digit group
matches the cut number as well as the whole one; the caller's re-search then
reads the cut value.

These run on the host on plain bytes: where a pump stops depends on the
guest's timing, which a guest cannot be made to reproduce on demand.

Regression: #1077 -- `[test] spaces maximized 1278x747` was matched after
`1278x7` (x86 KVM bench, QEMU pinned to two host cores, 1 run in 25), and
test_spaces failed "(1278, 7) != (1278, 747)" against a guest that had printed
the right size. Cost: a red battery whenever a marker's last digits arrive one
pump late.
"""

import os
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from scripts.qemu_test_framework import QemuSession

MAXIMIZED = re.compile(rb"\[test\] spaces maximized (\d+)x(\d+)")
PROMPT = re.compile(rb"/ wamos> ")


class _ScriptedSession(QemuSession):
    """A QemuSession whose guest is a script: each pump appends the next chunk.
    Only the transport is replaced; expect_from and expect run as they do
    against QEMU."""

    def __init__(self, before: bytes, chunks):
        self.buf = bytearray(before)
        self.timeout_s = 1
        self.pumps = 0
        self._chunks = list(chunks)
        self._cli_settled = True
        self.force_stop_on_timeout = False

    def _pump(self, timeout_s: float) -> None:
        self.pumps += 1
        if self._chunks:
            self.buf += self._chunks.pop(0)

    def dump_stall_state(self, reason: str) -> str:
        return ""

    def stop(self) -> None:
        pass


class CutMatchTest(unittest.TestCase):
    def test_expect_from_waits_for_the_rest_of_a_cut_number(self):
        session = _ScriptedSession(b"[test] spaces maximized 1278x7", [b"47\r\n"])
        self.assertTrue(session.expect_from(0, MAXIMIZED))
        m = MAXIMIZED.search(session.buf)
        self.assertEqual(m.groups(), (b"1278", b"747"), "the cut size was accepted")

    def test_expect_waits_for_the_rest_of_a_cut_number(self):
        session = _ScriptedSession(b"[test] spaces maximized 1278x7", [b"47\r\n"])
        self.assertTrue(session.expect(MAXIMIZED))
        m = MAXIMIZED.search(session.buf)
        self.assertEqual(m.groups(), (b"1278", b"747"), "the cut size was accepted")

    def test_a_match_followed_by_a_line_end_is_accepted_at_once(self):
        session = _ScriptedSession(b"[test] spaces maximized 1278x747\r\n", [b"x"])
        self.assertTrue(session.expect_from(0, MAXIMIZED))
        self.assertEqual(session.pumps, 0, "a complete match waited for more output")

    def test_a_match_ending_in_punctuation_at_the_end_is_accepted_at_once(self):
        # A prompt is the last thing the guest prints before it waits for input.
        session = _ScriptedSession(b"\r\n/ wamos> ", [])
        self.assertTrue(session.expect_from(0, PROMPT))
        self.assertEqual(
            session.pumps, 0, "a prompt waited for output that never comes"
        )

    def test_a_number_nothing_follows_is_accepted_at_the_timeout(self):
        session = _ScriptedSession(b"[test] spaces maximized 1278x747", [])
        self.assertTrue(session.expect_from(0, MAXIMIZED, timeout_s=1))
        self.assertGreater(session.pumps, 0)


# The line open_probe prints for a rename (tests/test_symlinks.py, _probe).
RENAME = b"[test] open_probe rename /tmp/ren632/m/d/a /tmp/ren632/l/b:"


class WholeLineTest(unittest.TestCase):
    """expect_line_from returns a line only once all of it has arrived.

    Regression: #1291 -- test_symlinks' _probe returned the line starting with
    its prefix as soon as the prefix was there, with the rest cut wherever the
    pump had stopped: `[test] open_probe rename ...l/b: o` (x86_64 KVM, CI run
    52969807586), so `assertIn(b": ok", line)` failed against a rename that had
    succeeded. Cost: a red wfs-and-symlinks battery whenever a probe's line
    arrives in two reads.
    """

    def test_a_line_cut_after_its_prefix_waits_for_its_end(self):
        session = _ScriptedSession(b"/ wamos> \r\n" + RENAME + b" o", [b"k\r\n"])
        self.assertEqual(session.expect_line_from(0, RENAME), RENAME + b" ok")

    def test_a_line_cut_before_its_newline_waits_for_it(self):
        session = _ScriptedSession(RENAME + b" ok", [b"\r\n/ wamos> "])
        self.assertEqual(session.expect_line_from(0, RENAME), RENAME + b" ok")
        self.assertEqual(session.pumps, 1, "the line was returned before its end")

    def test_a_whole_line_is_returned_at_once(self):
        session = _ScriptedSession(RENAME + b" ok\r\n", [b"x"])
        self.assertEqual(session.expect_line_from(0, RENAME), RENAME + b" ok")
        self.assertEqual(session.pumps, 0, "a whole line waited for more output")

    def test_a_line_the_vt_erased_is_returned_as_repainted(self):
        """A log line arriving while the line is open: the vt erases it,
        prints the log line, and repaints it (src/services/vt/vt_outmux.c)."""
        session = _ScriptedSession(
            RENAME + b" o\r\x1b[K[fs-tmpfs] rename\r\n" + RENAME + b" o",
            [b"k\r\n"],
        )
        self.assertEqual(session.expect_line_from(0, RENAME), RENAME + b" ok")

    def test_a_line_that_never_ends_is_not_returned(self):
        session = _ScriptedSession(RENAME + b" o", [])
        self.assertIsNone(session.expect_line_from(0, RENAME, timeout_s=1))

    def test_a_line_before_start_is_not_returned(self):
        before = RENAME + b" EXDEV\r\n"
        session = _ScriptedSession(before + RENAME + b" ok\r\n", [])
        self.assertEqual(session.expect_line_from(len(before), RENAME), RENAME + b" ok")


if __name__ == "__main__":
    unittest.main()

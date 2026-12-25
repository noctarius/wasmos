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


if __name__ == "__main__":
    unittest.main()

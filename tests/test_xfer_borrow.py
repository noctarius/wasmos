"""A borrower's CPU window over another process's transfer buffer.

`xfer_buffer_map_borrow` gives a BORROWER a zero-copy window over a buffer
another process owns (docs/architecture/12, "CPU windows"). The window lives
only as long as the borrow: an unborrow, the owner's release and the owner's
exit each detach it before the buffer's frames can be reused. A read-only
window must stay read-only on both runtimes without costing the kernel: a guest
store into it traps the guest -- under wasm3 the store is a ring-0 fault in the
interpreter (wasm3_trap.h) -- and a host call that would write into it is
refused before its body runs.

Two instances of examples/c/xfer_borrow play the two sides: the harness starts
`xfer_borrow peer`, reads the endpoint it prints, and starts
`xfer_borrow owner <ep>`; each side reports what it observed.

Run it under both runtimes.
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

from qemu_test_framework import QemuSession, default_config

# The line end is part of the pattern: matched against output that is still
# arriving, `ep=16` of a peer printing `ep=164` would otherwise already match.
_PEER_EP = re.compile(rb"\[xfer-borrow\] peer ep=(\d+)\r?\n")


class XferBorrowTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _start_pair(self, owner_args):
        """Start a peer and an owner for it; return the mark before both."""
        assert self.session is not None
        mark = self.session.mark()
        self.session.send("spawn /boot/examples/xfer_borrow peer")
        if not self.session.expect_from(mark, _PEER_EP, timeout_s=60):
            self.fail(
                "the peer never printed its endpoint.\n--- tail ---\n"
                f"{self.session.tail()}\n"
            )
        ep = _PEER_EP.search(self.session.buf[mark:]).group(1).decode()
        self.session.send(f"spawn /boot/examples/xfer_borrow owner {ep}{owner_args}")
        return mark

    def _expect(self, mark, needle, why):
        assert self.session is not None
        self.assertTrue(
            self.session.expect_from(mark, needle, timeout_s=30),
            f"{why}\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_a_borrow_windows_alias_and_detach(self):
        """Read/write and read-only windows alias the buffer and detach on revoke.

        Regression: #173 -- a borrower had no CPU window at all, and the owner
        windows #440 fixed were the only ones the revoke hook knew of.
        """
        mark = self._start_pair("")
        self._expect(
            mark,
            b"[xfer-borrow] peer done",
            "the peer never finished the scenarios",
        )
        for needle, why in (
            (
                b"rw window shows the buffer ok",
                "a read/write window did not show the buffer",
            ),
            (
                b"peer store reaches the owner ok",
                "a store through the window missed the buffer",
            ),
            (b"unborrow detaches ok", "an unborrow left the borrower's window mapped"),
            (
                b"writable window on a read-only borrow refused ok",
                "a read-only borrow was mapped writable",
            ),
            (
                b"ro window shows the buffer ok",
                "a read-only window did not show the buffer",
            ),
            (
                b"host call into ro window refused ok",
                "a host call wrote into a read-only window",
            ),
            (b"release detaches ok", "the owner's release left the borrower's window"),
            (b"owner exit detaches ok", "the owner's exit left the borrower's window"),
        ):
            self._expect(mark, b"[xfer-borrow] " + needle, why)

    def test_b_a_store_into_a_read_only_window_traps_only_the_guest(self):
        """A guest store into a read-only window kills the guest, not the kernel.

        Regression: #173 -- under wasm3 the interpreter stores from ring 0, so
        the store is a kernel-mode fault, which panicked the kernel.
        """
        assert self.session is not None
        mark = self._start_pair(" trap")
        self._expect(
            mark,
            b"[xfer-borrow] storing into a read-only window",
            "the peer never reached its store",
        )
        self._expect(
            mark,
            re.compile(
                rb"\[wasm3\] trap: guest store into a read-only window|user page fault terminate"
            ),
            "the store into the read-only window did not trap the guest",
        )
        self.assertNotIn(
            b"ro store DID NOT TRAP",
            self.session.buf[mark:],
            "the store into the read-only window went through",
        )
        # send_command returns the offset past the CLI's echo, so the match is
        # the command's output, not the echo of what was typed.
        output = self.session.send_command("echo still-alive")
        self._expect(
            output,
            b"still-alive",
            "the system stopped answering after the guest's store",
        )


if __name__ == "__main__":
    unittest.main()

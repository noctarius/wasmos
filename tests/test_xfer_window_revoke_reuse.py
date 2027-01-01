"""A borrow window revoked under its holder keeps its linear-memory range.

When a lender releases a buffer, the kernel revokes the borrower's CPU window
over it (docs/architecture/12-dma-transfers.md, "CPU windows"). A WASM holder
may still hold the window's offset -- a service keeps a client's ring or
buffer between events -- so the range stays reserved and reads zeros until the
holder unmaps it; no later window is placed over it.

Two instances of examples/c/xfer_revoke_reuse play the two sides: the harness
starts `xfer_revoke_reuse holder`, reads the endpoint it prints, and starts
`xfer_revoke_reuse lender <ep>`. The holder maps the borrow, the lender
releases the buffer, and the holder maps the borrow again (refused:
INACTIVE_BORROW, the offset is not handed out twice), then maps a buffer of
its own and reports where it landed and what the revoked window shows. The
release also ended the borrow, so the registry refuses that second map before
the window table is consulted: the step pins the host-call contract, and the
host test tests/unit/test_warp_link_overlay.cpp pins the revoked state itself.

Regression: #1084 -- a revoked WASM window's overlay entry was freed at once,
so the overlap check no longer saw it and the holder's next window was placed
at the same offset: the old offset then reached the new buffer, another
client's data under the first client's identity.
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
# arriving, `ep=16` of a holder printing `ep=164` would otherwise already match.
_HOLDER_EP = re.compile(rb"\[xfer-revoke-reuse\] holder ep=(\d+)\r?\n")


class XferWindowRevokeReuseTest(unittest.TestCase):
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

    def _expect(self, mark, needle, why):
        assert self.session is not None
        self.assertTrue(
            self.session.expect_from(mark, needle, timeout_s=30),
            f"{why}\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_revoked_window_range_is_not_reused(self):
        """The holder's next window avoids the revoked one, which reads zeros."""
        assert self.session is not None
        mark = self.session.mark()
        self.session.send("spawn /examples/probes/xfer_revoke_reuse holder")
        if not self.session.expect_from(mark, _HOLDER_EP, timeout_s=60):
            self.fail(
                "the holder never printed its endpoint.\n--- tail ---\n"
                f"{self.session.tail()}\n"
            )
        ep = _HOLDER_EP.search(self.session.buf[mark:]).group(1).decode()
        self.session.send(f"spawn /examples/probes/xfer_revoke_reuse lender {ep}")
        self._expect(
            mark, b"[xfer-revoke-reuse] holder done", "the holder never finished"
        )
        self._expect(
            mark,
            b"[xfer-revoke-reuse] borrow window shows the buffer ok",
            "the borrow window did not show the lent buffer",
        )
        self._expect(
            mark,
            b"[xfer-revoke-reuse] map of the revoked borrow refused ok",
            "mapping the revoked borrow again was not refused",
        )
        self._expect(
            mark,
            b"[xfer-revoke-reuse] own window clear of the revoked window ok",
            "the holder's next window was placed over the revoked one",
        )
        self._expect(
            mark,
            b"[xfer-revoke-reuse] revoked window reads zeros ok",
            "the revoked window reached another buffer's bytes",
        )
        self._expect(
            mark, b"[xfer-revoke-reuse] lender done", "the lender never finished"
        )
        # The holder exited still holding the revoked window; the system must
        # go on answering. send_command returns the offset past the CLI's echo.
        output = self.session.send_command("echo still-alive")
        self._expect(
            output,
            b"still-alive",
            "the system stopped answering after the holder exited",
        )


if __name__ == "__main__":
    unittest.main()

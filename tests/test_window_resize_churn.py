"""A libui window resized again and again keeps its linear memory.

The guest (examples/c/window_resize_churn) resizes its own window ROUNDS times
with GFX_IPC_RESIZE_WINDOW, alternating between two sizes. The compositor
answers each with GFX_EVENT_RESIZE -- the event a drag of the resize grip
delivers -- and libui runs the exchange it runs for every resize: a new pair
of surfaces mapped into the app's linear memory and attached, a repaint, and
the old pair detached, unmapped and released. Like a drag, rounds overlap: some
place the next pair while the one before is still retiring, some ask twice so
a resize arrives during an exchange. The guest logs each completed round and,
at the end, the lowest window offset and the highest window end it saw.

So the resize path of every libui app (the graphical terminal's included) is
driven with no pointer, no screendump and no timing: each step waits on the
message that answers the one before it, and the test waits on the guest's
markers.

What must hold: all ROUNDS rounds complete, the windows stay within the three
surface pairs live at most plus alignment, and none of the failures the
regression produced is logged. A failed exchange ends the guest with a line of
its own, which the test reports at once. The VACUITY GUARD is the round count: a
window that never resized would leave the span small and prove nothing.

Regression: #418 -- placement never reused an unmapped window's range, so each
resize mapped the new surfaces above all earlier ones. A few resizes of the
terminal exhausted its window arena: "[warp] xfer unmap: slot page re-commit
failed", "Could not extend linear memory", and the churn took down the
critical fs-tmpfs unit, which halted the system.

Why this test needs a DISPLAY: without a framebuffer the compositor has no
window to give the guest. `display = "none"` keeps the display device without
opening a host window.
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

READY = b"[test] resize churn window ready"
ROUND = re.compile(rb"\[test\] resize churn round (\d+) ")
SPAN = re.compile(rb"\[test\] resize churn span (\d+) (\d+) rounds (\d+)\r?\n")
STOPPED = re.compile(rb"\[test\] resize churn [a-z ]+ at round (\d+)\r?\n")
ENDED = re.compile(SPAN.pattern + rb"|" + STOPPED.pattern)
# ROUNDS in window_resize_churn.c.
ROUNDS = 32
# The larger of the guest's two sizes, 480x320 BGRA32 plus libui's 4 KiB
# damage list, rounded up to whole 64 KiB placement steps. At most three pairs
# are live (one retiring, one current, one being placed); two more surfaces
# cover row padding and alignment.
SURFACE_LIMIT = 10 * 64 * 1024
SPAN_LIMIT = 8 * SURFACE_LIMIT

FAILURES = (
    b"slot page re-commit failed",
    b"Could not extend linear memory",
    b"KERNEL PANIC",
    b"died (trapped",
    b"[pm] shutdown: begin",
)


@requires_package("/examples/probes/window_resize_churn.wap")
class WindowResizeChurnTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device; without it the compositor
        # never owns a framebuffer and the guest never gets a window.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_resizes_reuse_linear_memory(self):
        """Every round completes and the windows stay within two pairs."""
        mark = self.session.send_command("spawn /examples/probes/window_resize_churn")
        self.assertTrue(
            self.session.expect_from(mark, READY, timeout_s=120),
            f"the guest's window never came up\n--- tail ---\n{self.session.tail()}\n",
        )
        ended = self.session.expect_from(mark, ENDED, timeout_s=300)
        out = bytes(self.session.buf[mark:])
        rounds_seen = len(ROUND.findall(out))
        for failure in FAILURES:
            self.assertNotIn(failure, out, f"{failure!r} after the resizes")
        stopped = STOPPED.search(out)
        self.assertTrue(
            ended and stopped is None,
            f"the guest stopped after {rounds_seen} of {ROUNDS} resizes: "
            f"{stopped.group(0).decode(errors='replace').strip() if stopped else 'no report'}\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        match = SPAN.search(out)
        lowest, highest_end, rounds = (int(match.group(i)) for i in (1, 2, 3))
        self.assertEqual(rounds, ROUNDS)
        self.assertLessEqual(
            highest_end - lowest,
            SPAN_LIMIT,
            f"windows spanned {highest_end - lowest} bytes over {rounds} resizes: "
            "unmapped windows were not reused",
        )


if __name__ == "__main__":
    unittest.main()

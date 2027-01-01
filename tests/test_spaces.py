"""Spaces: the compositor's ordered spaces, switched with Ctrl+Left/Right, and
fullscreen as a space of its own
(docs/architecture/20-graphics-framebuffer-and-compositor.md, "Spaces").

/examples/probes/spaces (examples/c/spaces) creates a space and opens window B on it
over window A, which stays on the first. The pointer clicks their common spot
three times, with Ctrl+Left and Ctrl+Right between: B hears the first and the
last, A the middle one, so only the active space's windows are hit. With B's
GRAB_SPACE_KEYS set, Ctrl+Left reaches B as a key and switches nothing.

B then goes fullscreen: it fills the display on a new space after its own, and
a click at the top right, where the workbench's bar lies on every other space,
is B's -- the bar is not on a fullscreen space (Regression: #374, a fullscreen
window under the topmost bar). FULLSCREEN_WITH_BAR fits it below the bar's
strip. Clearing the flag ends that space and gives B its space, size and place
back: a click on its old spot is B's again (Regression: #375, a window left
centred instead of restored). B's maximize button fills the area below the
strip, not the display (the root cause of #374). Removing B's space moves B to
the nearest plain space before it.

Without system.control, /examples/probes/spaces_unprivileged has the space requests
and the shell's window flags refused GFX.PERMISSION.

Every click presses only once /sys/gfx/pointer reports the pointer on its
target (GuestPointer, scripts/qemu_test_framework.py).
"""

import os
import re
import sys
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    GuestPointer,
    QemuSession,
    await_desktop_apps,
    default_config,
    requires_package,
)

DESKTOP_SIZE = re.compile(rb"\[workbench\] desktop (\d+)x(\d+)")
INFO = re.compile(rb"\[test\] spaces info (\d+) (\d+)")
READY = re.compile(rb"\[test\] spaces ready click (\d+) (\d+)")
FULLSCREEN = re.compile(
    rb"\[test\] spaces fullscreen (\d+)x(\d+) info (\d+) (\d+) click (\d+) (\d+)"
)
WITH_BAR = re.compile(rb"\[test\] spaces with bar (\d+)x(\d+)")
RESTORED = re.compile(
    rb"\[test\] spaces restored info (\d+) (\d+)\r?\n.*?\[test\] spaces restored click (\d+) (\d+)",
    re.S,
)
MAXIMIZE = re.compile(rb"\[test\] spaces maximize (\d+) (\d+)")
MAXIMIZED = re.compile(rb"\[test\] spaces maximized (\d+)x(\d+)")
REMOVED = re.compile(rb"\[test\] spaces removed info (\d+) (\d+)")
SPACE_SHOWN = re.compile(rb"\[gfx\] space (\d+) of (\d+)")

# The workbench's bar: a 28 px strip at the top (ui_app_open_menu_bar), kept
# with GFX_WINDOW_FLAG_RESERVE_TOP; and a chromed window's border and title
# bar (gfx_compositor.zig CHROME_BORDER, CHROME_TITLE_H).
BAR_STRIP = 28
CHROME_W = 2
CHROME_H = 24 + 1


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(
    "system/drivers/keyboard.wap", "system/drivers/mouse.wap", on=("x86_64",)
)
@requires_package("system/drivers/virtio_input.wap", on=("aarch64",))
@requires_package(
    "system/services/workbench.wap",
    "/examples/probes/spaces.wap",
    "/examples/probes/spaces_unprivileged.wap",
)
class SpacesTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # Windows need the compositor to own a framebuffer: -nographic would
        # remove the display device.
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        # The demo apps take the focus with their first frame; one landing
        # during the run would take the keys meant for the probe.
        await_desktop_apps(cls.session)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def expect(self, start, needle, what, timeout_s=60):
        if not self.session.expect_from(start, needle, timeout_s=timeout_s):
            self.fail(f"{what}\n--- tail ---\n{self.session.tail()}\n")

    def found(self, start, pattern):
        m = pattern.search(self.session.buf[start:])
        self.assertIsNotNone(m)
        return [int(g) for g in m.groups()]

    def monitor(self):
        mon = self.session.monitor
        if mon is None:
            self.skipTest("QMP monitor not connected")
        return mon

    def display(self):
        """The display's size, as the workbench's desktop reports it."""
        self.expect(0, DESKTOP_SIZE, "the workbench never opened its desktop", 120)
        m = DESKTOP_SIZE.search(self.session.buf)
        return int(m.group(1)), int(m.group(2))

    def click_at(self, x, y):
        """A left click at (x, y), pressed once the guest reports the pointer
        there (GuestPointer)."""
        self.monitor()
        GuestPointer(self.session).click(x, y)

    def ctrl(self, arrow):
        self.monitor().send_key("ctrl", arrow)
        time.sleep(0.3)

    def test_a_spaces_and_fullscreen(self):
        width, height = self.display()
        start = self.session.send_command("spawn /examples/probes/spaces", timeout_s=60)
        self.expect(start, INFO, "SPACE_INFO was not answered")
        _, count0 = self.found(start, INFO)
        self.expect(start, b"[test] spaces created", "SPACE_CREATE failed")
        self.expect(start, READY, "B never opened on the new space")
        spot = self.found(start, READY)
        b_space = count0  # appended after the last

        mark = self.session.mark()
        self.click_at(*spot)
        self.expect(
            mark,
            b"[test] spaces click B",
            "the active space's B did not hear the click",
        )

        mark = self.session.mark()
        self.ctrl("left")
        self.expect(
            mark,
            f"[gfx] space {b_space} of {count0 + 1}".encode(),
            "Ctrl+Left did not switch to the space before",
        )
        self.expect(
            mark,
            f"[test] spaces event {b_space - 1} {count0 + 1}".encode(),
            "an ALL_SPACES window was not told of the switch",
        )
        self.click_at(*spot)
        self.expect(
            mark,
            b"[test] spaces click A",
            "A's space shown, but A did not hear the click",
        )

        mark = self.session.mark()
        self.ctrl("right")
        self.expect(
            mark,
            f"[gfx] space {b_space + 1} of {count0 + 1}".encode(),
            "Ctrl+Right did not switch back",
        )
        self.click_at(*spot)
        self.expect(
            mark,
            b"[test] spaces click B",
            "B's space shown, but B did not hear the click",
        )

        self.expect(mark, b"[test] spaces grab", "GRAB_SPACE_KEYS was not set")
        mark = self.session.mark()
        self.ctrl("left")
        self.expect(
            mark,
            b"[test] spaces key B ctrl-left",
            "a grabbing window did not get Ctrl+Left",
        )
        # Up to the key reaching B: the probe goes fullscreen right after,
        # which switches spaces of its own.
        key_at = self.session.buf.index(b"[test] spaces key B ctrl-left", mark)
        self.assertNotIn(
            b"[gfx] space ",
            self.session.buf[mark:key_at],
            "Ctrl+Left switched spaces although the focused window grabbed it",
        )

        self.expect(
            mark,
            b"[test] spaces refusals",
            "a fullscreen flag combination was not refused",
        )
        self.expect(mark, FULLSCREEN, "B never filled the display")
        fw, fh, active, count, cx, cy = self.found(mark, FULLSCREEN)
        self.assertEqual(
            (fw, fh), (width, height), "a FULLSCREEN window is not the display's size"
        )
        self.assertEqual((active, count), (b_space + 1, count0 + 2))
        # Regression: #374 -- the bar's place is B's on a fullscreen space.
        mark = self.session.mark()
        self.click_at(cx, cy)
        self.expect(
            mark, b"[test] spaces click B", "the bar is shown over a fullscreen window"
        )

        self.expect(mark, WITH_BAR, "FULLSCREEN_WITH_BAR did not fit B below the bar")
        bw, bh = self.found(mark, WITH_BAR)
        self.assertEqual((bw, bh), (width, height - BAR_STRIP))

        # Regression: #375 -- leaving fullscreen gives B its space and place back.
        self.expect(mark, RESTORED, "leaving fullscreen did not restore B")
        active, count, rx, ry = self.found(mark, RESTORED)
        self.assertEqual((active, count), (b_space, count0 + 1))
        self.assertEqual([rx, ry], spot)
        # Regression: #611 -- this click went to the corner the test's moves had
        # not yet left: QEMU folded the moves back from the corner into motion
        # the guest had not read, and the press was made near the corner or
        # lost. click_at presses only once /sys/gfx/pointer reports the target.
        mark = self.session.mark()
        self.click_at(rx, ry)
        self.expect(mark, b"[test] spaces click B", "B is not back on its spot")

        self.expect(mark, MAXIMIZE, "the probe did not ask for the maximize click")
        mx, my = self.found(mark, MAXIMIZE)
        mark = self.session.mark()
        self.click_at(mx, my)
        self.expect(mark, MAXIMIZED, "the maximize button did not maximize B")
        mw, mh = self.found(mark, MAXIMIZED)
        self.assertEqual(
            (mw, mh),
            (width - CHROME_W, height - BAR_STRIP - CHROME_H),
            "a maximized window does not fill the area below the bar",
        )

        self.expect(mark, REMOVED, "removing B's space failed")
        active, count = self.found(mark, REMOVED)
        self.assertEqual((active, count), (b_space - 1, count0))
        self.expect(mark, b"[test] spaces done", "the probe did not finish")

    def test_b_shell_requests_need_system_control(self):
        start = self.session.send_command(
            "spawn /examples/probes/spaces_unprivileged refused", timeout_s=60
        )
        self.expect(
            start,
            b"[test] spaces unprivileged refused",
            "a process without system.control was not refused",
        )

    def test_c_pointer_reads_back_a_relative_move(self):
        # /sys/gfx/pointer reports a relative move exactly: one move from a
        # read position, released by QEMU and applied by the guest, is read
        # back as that position plus the move. No correction is sent.
        self.monitor()
        pointer = GuestPointer(self.session)
        x, y = pointer.read()
        width, height = self.display()
        dx = -37 if x >= width // 2 else 37
        dy = -21 if y >= height // 2 else 21
        pointer.move(dx, dy)
        deadline = time.time() + 30
        self.assertEqual(pointer.settle((x + dx, y + dy), deadline), (x + dx, y + dy))


if __name__ == "__main__":
    unittest.main()

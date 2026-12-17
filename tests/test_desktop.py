"""The desktop: the compositor's bottom window layer and the workbench's
desktop window on it.

/boot/apps/desktop_layer (examples/c/desktop_layer) opens a BOTTOM window D
and an ordinary window N overlapping it, checks that BOTTOM is refused
together with TOPMOST and with SYSTEM_MODAL and that D can be focused, and
prints where to click. The pointer then clicks the overlap, D alone, and the
overlap again: N hears the first and the last, so neither focusing D nor
clicking it raised it above N; D hears the middle one (GFX_WINDOW_FLAG_BOTTOM,
docs/architecture/20-graphics-framebuffer-and-compositor.md).

The probe ends with N focused. The click that follows, on an empty part of
the workbench's desktop, takes the focus from N's window before the compositor
has reaped it, so a FOCUS_LOST is queued for the ended probe; that event must
not hold up the events of every other window (Regression: #590). The desktop
hears the click and the keys after it: Down selects Computer, Enter opens it in
the explorer. So these tests run in order, a then b then c.

The workbench opens its desktop at start: Computer, User files (the desktop
directory is on the user volume, which ships one), then the entries of
/user/desktop. A folder made in /user/desktop appears and opens the same way.
A document made there opens in the app whose manifest claims its extension:
/boot/apps/launch_probe claims `.lpd` (#527), and is started on it.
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
    QemuSession,
    await_desktop_apps,
    default_config,
    requires_package,
)

READY = re.compile(
    rb"\[test\] desktop layer ready overlap (\d+) (\d+) only (\d+) (\d+)"
)
DESKTOP_SIZE = re.compile(rb"\[workbench\] desktop (\d+)x(\d+)")
EXPLORER_STARTED = re.compile(rb"\[workbench\] launch explorer\.wap: [1-9]\d*")


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(
    "system/drivers/keyboard.wap", "system/drivers/mouse.wap", on=("x86_64",)
)
@requires_package("system/drivers/virtio_input.wap", on=("aarch64",))
@requires_package(
    "system/services/workbench.wap",
    "system/utils/explorer.wap",
    "apps/desktop_layer.wap",
    "apps/open_probe.wap",
    "apps/launch_probe.wap",
)
class DesktopTest(unittest.TestCase):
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
        # after the desktop was clicked would take the keys meant for it.
        await_desktop_apps(cls.session)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def expect(self, start, needle, what, timeout_s=60):
        if not self.session.expect_from(start, needle, timeout_s=timeout_s):
            self.fail(f"{what}\n--- tail ---\n{self.session.tail()}\n")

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

    def pointer_to(self, x, y):
        """Move the pointer to screen (x, y): to the bottom-right corner first,
        where the compositor clamps it at (width - 1, height - 1), then back
        there in small relative steps. Every target lies near that corner, so
        the way back is short: a relative move the guest drops under load
        (TCG) shifts the pointer by its step, and fewer steps drop fewer."""
        mon = self.monitor()
        width, height = self.display()

        def move(dx, dy, step):
            while dx or dy:
                sx = max(-step, min(step, dx))
                sy = max(-step, min(step, dy))
                mon.hmp(f"mouse_move {sx} {sy}")
                dx -= sx
                dy -= sy
                time.sleep(0.03)

        move(4096, 4096, 256)
        time.sleep(0.2)
        move(x - (width - 1), y - (height - 1), 16)
        time.sleep(0.3)

    def click(self):
        """A left click, held long enough that a busy guest sees the press and
        the release apart, and short of the compositor's click limit
        (POINTER_GESTURE_CLICK_TICKS, 400 ms)."""
        mon = self.monitor()
        mon.hmp("mouse_button 1")
        time.sleep(0.15)
        mon.hmp("mouse_button 0")
        time.sleep(0.4)

    def key(self, qcode):
        self.monitor().key_press(qcode)
        time.sleep(0.15)

    def test_a_bottom_window_stays_below(self):
        self.monitor()
        start = self.session.send_command(
            "spawn /boot/apps/desktop_layer", timeout_s=60
        )
        self.expect(
            start, b"[test] desktop layer refuses topmost", "BOTTOM with TOPMOST"
        )
        self.expect(
            start, b"[test] desktop layer refuses modal", "BOTTOM with SYSTEM_MODAL"
        )
        self.expect(start, b"[test] desktop layer focusable", "FOCUS_WINDOW on D")
        self.expect(start, READY, "the probe never placed its windows")
        m = READY.search(self.session.buf[start:])
        overlap = (int(m.group(1)), int(m.group(2)))
        only = (int(m.group(3)), int(m.group(4)))

        mark = self.session.mark()
        self.pointer_to(*overlap)
        self.click()
        self.expect(mark, b"[test] desktop layer click N", "the overlap is N's")

        mark = self.session.mark()
        self.pointer_to(*only)
        self.click()
        self.expect(
            mark, b"[test] desktop layer click D", "D alone did not hear its click"
        )

        mark = self.session.mark()
        self.pointer_to(*overlap)
        self.click()
        self.expect(
            mark,
            b"[test] desktop layer click N",
            "a click on D raised it above N",
        )
        self.expect(start, b"[test] desktop layer done", "the probe did not finish")

    def corner(self):
        """An empty part of the desktop: below and right of every window."""
        width, height = self.display()
        return width - 24, height - 24

    def test_b_input_reaches_the_desktop_after_a_process_ended(self):
        # Regression: #590 -- right after test_a's probe ended with its window
        # focused, the FOCUS_LOST this click queues for it stalled every
        # client's events: the desktop heard neither the click nor the keys.
        corner = self.corner()
        self.expect(
            0,
            b"[workbench] desktop: 2 items",
            "the desktop does not show Computer and User files",
            120,
        )
        mark = self.session.mark()
        self.pointer_to(*corner)
        self.click()
        self.key("down")  # selects the first item, Computer
        self.key("ret")
        self.expect(
            mark, b"[workbench] desktop open Computer", "Enter did not open Computer"
        )
        self.expect(mark, EXPLORER_STARTED, "the explorer did not start for Computer")

    def test_c_a_new_folder_appears_and_opens(self):
        corner = self.corner()
        mark = self.session.mark()
        self.session.send_command("mkdir /user/desktop/Projects", timeout_s=60)
        self.expect(
            mark,
            b"[workbench] desktop: 3 items",
            "a folder made in /user/desktop never appeared",
            60,
        )

        mark = self.session.mark()
        self.pointer_to(*corner)
        self.click()
        for _ in range(3):  # Computer, User files, Projects
            self.key("down")
        self.key("ret")
        # A FAT volume without long names lists the folder in capitals.
        self.expect(
            mark,
            re.compile(rb"\[workbench\] desktop open (?i:projects)\r?\n"),
            "Enter did not open the folder",
        )
        self.expect(mark, EXPLORER_STARTED, "the explorer did not start for the folder")

    def test_d_a_document_opens_in_its_app(self):
        corner = self.corner()
        mark = self.session.mark()
        self.session.send_command(
            "spawn /boot/apps/open_probe write /user/desktop/note.lpd", timeout_s=60
        )
        self.expect(
            mark, b"[test] open_probe wrote /user/desktop/note.lpd", "no document made"
        )
        self.expect(
            mark,
            b"[workbench] desktop: 4 items",
            "the document made in /user/desktop never appeared",
            60,
        )

        mark = self.session.mark()
        self.pointer_to(*corner)
        self.click()
        for _ in range(4):  # Computer, User files, Projects, the document
            self.key("down")
        self.key("ret")
        # A FAT volume without long names lists the file in capitals.
        self.expect(
            mark,
            re.compile(rb"\[workbench\] desktop open (?i:note\.lpd)\r?\n"),
            "Enter did not open the document",
        )
        self.expect(
            mark,
            re.compile(rb"\[test\] launch_probe argv=\[/user/desktop/(?i:note\.lpd)\]"),
            "launch_probe was not started on the document",
        )


if __name__ == "__main__":
    unittest.main()

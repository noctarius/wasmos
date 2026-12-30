"""Keys reach the gfx window that has the focus.

gfx_smoke, which sysinit starts beside the shell, opens three raw windows,
echoes every key event they get ("[test] gfx smoke event key cp=<code point>
sc=<scancode> flags=<flags>") and reports each of them gaining the focus ("[test] gfx smoke
window N focused"), and where the third one's content is ("[test] gfx smoke
window 3 at X Y").

A click on the third window's title bar focuses it: the test clicks along the
left end of the title bar, which the libui demo (opened after it, on top)
leaves visible, until gfx_smoke reports the focus. Keys typed through the monitor
then reach gfx_smoke as GFX_EVENT_KEY: the keyboard input path (keyboard
driver -> vt -> compositor -> focused window), which funnels every key through
the vt's single decoder.

The pointer is placed with GuestPointer (scripts/qemu_test_framework.py), so a
click presses only where /sys/gfx/pointer reads its target. The test needs a
display device but no host window: `display = "none"`.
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

from qemu_test_framework import (
    DEMO_APPS,
    GuestPointer,
    QemuSession,
    await_desktop_apps,
    default_config,
    requires_package,
)

LOCATED = re.compile(rb"\[test\] gfx smoke window 3 at (-?\d+) (-?\d+)\r?\n")
FOCUSED = b"[test] gfx smoke window 3 focused"
KEY = re.compile(rb"\[test\] gfx smoke event key cp=(\d+) sc=(\d+) flags=(\d+)\r?\n")
# gfx_compositor CHROME_TITLE_H is 24 and the content starts below it and the
# 1-pixel border: the title bar's middle row is 12 pixels above the content.
TITLE_ABOVE = 12
# Distances from the content's left edge to try along the title bar. A window
# opened later starts 20 pixels further right and lower (gfx_compositor offsets
# each new window by (z & 0xF) * 20), so the left end stays visible.
TITLE_FROM_LEFT = (8, 4, 14)
FOCUS_TIMEOUT_S = 10
KEY_TIMEOUT_S = 20


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(*DEMO_APPS)
class GfxKeyboardTest(unittest.TestCase):
    """Keyboard input is delivered to the focused gfx window."""

    session: QemuSession
    origin: tuple = ()

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)
        await_desktop_apps(cls.session)
        if cls.session.expect_from(0, LOCATED, timeout_s=60):
            m = LOCATED.search(bytes(cls.session.buf))
            cls.origin = (int(m.group(1)), int(m.group(2)))

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _focus_window_3(self) -> None:
        pointer = GuestPointer(self.session)
        y = self.origin[1] - TITLE_ABOVE
        tried = []
        for offset in TITLE_FROM_LEFT:
            x = self.origin[0] + offset
            mark = self.session.mark()
            pointer.click(x, y)
            tried.append((x, y))
            if self.session.expect_from(mark, FOCUSED, timeout_s=FOCUS_TIMEOUT_S):
                return
        self.fail(
            f"no click on window 3's title bar at {tried} focused it\n"
            f"--- tail ---\n{self.session.tail()}\n"
        )

    def test_keypress_reaches_focused_window(self) -> None:
        self.assertTrue(
            self.origin,
            "gfx_smoke never reported where window 3 is\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        mon = self.session.monitor
        self.assertIsNotNone(mon, "the monitor is not connected")
        self._focus_window_3()
        mark = self.session.mark()
        mon.hmp("sendkey a")
        self.assertTrue(
            self.session.expect_from(mark, KEY, timeout_s=KEY_TIMEOUT_S),
            "a key typed with window 3 focused never reached gfx_smoke\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        # GFX_EVENT_KEY: arg1 the code point, arg3 the scancode, the press
        # first (flags bit0).
        m = KEY.search(bytes(self.session.buf), mark)
        self.assertEqual(
            (int(m.group(1)), int(m.group(2)), int(m.group(3)) & 1),
            (ord("a"), 0x1E, 1),
            f"the press of A arrived as {m.group(0)!r}",
        )


if __name__ == "__main__":
    unittest.main()

"""A click on a libui button fires it; a press released elsewhere does not.

gfx_smoke, which sysinit starts beside the shell, opens a libui component demo
and reports where it is: its content origin and the bounds of its button and
checkbox in window coordinates ("[test] libui demo at X Y button X Y W H
checkbox X Y W H"). Every click a component's action takes is reported as
"[test] libui demo click id=I n=N".

What is pinned:
  click         a press and a release on the button fire its action once: the
                pointer path from the mouse driver through the compositor's
                event queue to libui's press/release state machine
  release off   a press on the button released over the checkbox, another
                clickable component, fires neither: libui fires a component
                only when the release lands on the one that took the press.
                A click on the button afterwards fires it, so the silence
                before was not a lost pointer.

The pointer is placed with GuestPointer (scripts/qemu_test_framework.py): a
relative move is only where the pointer is once the guest says so, and a click
presses only when /sys/gfx/pointer reads its target.

sysinit starts the calculator beside gfx_smoke, so its window may open after
the demo's and cover the button. A click on the demo's title bar raises the
demo first: a window opened later is placed at least 20 pixels lower
(gfx_compositor offsets each new window by (z & 0xF) * 20), below the title
bar's middle row, so that row is never covered. The test needs a display
device but no host window: `display = "none"`.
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

LOCATED = re.compile(
    rb"\[test\] libui demo at (-?\d+) (-?\d+) button (\d+) (\d+) (\d+) (\d+) "
    rb"checkbox (\d+) (\d+) (\d+) (\d+)\r?\n"
)
CLICK = re.compile(rb"\[test\] libui demo click id=(\d+) n=(\d+)\r?\n")
# gfx_compositor CHROME_TITLE_H is 24 and the content starts below it and the
# 1-pixel border: the title bar's middle row is 12 pixels above the content.
TITLE_ABOVE = 12
# Where along the title bar to click: clear of the title's close and maximize
# buttons at its right end.
TITLE_FROM_LEFT = 40
# How long a click's report may take to reach the console.
CLICK_TIMEOUT_S = 20
# How long a press released off the button is watched for a click it must not
# fire.
SILENCE_S = 3


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(*DEMO_APPS)
class LibuiClickTest(unittest.TestCase):
    """Clicks reach libui components and fire only a complete click."""

    session: QemuSession
    title: tuple = ()
    button: tuple = ()
    checkbox: tuple = ()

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
            x, y = int(m.group(1)), int(m.group(2))
            bx, by, bw, bh = (int(m.group(i)) for i in range(3, 7))
            cx, cy, cw, ch = (int(m.group(i)) for i in range(7, 11))
            cls.title = (x + TITLE_FROM_LEFT, y - TITLE_ABOVE)
            cls.button = (x + bx + bw // 2, y + by + bh // 2)
            cls.checkbox = (x + cx + cw // 2, y + cy + ch // 2)

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def setUp(self) -> None:
        self.assertTrue(
            self.button,
            "the libui demo never reported where it is\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertIsNotNone(self.session.monitor, "the monitor is not connected")
        self.pointer = GuestPointer(self.session)
        # Raise the demo above any window opened after it.
        self.pointer.click(*self.title)

    def _click_on_button(self, what: str) -> int:
        """Click the button; returns the mark the click's report follows."""
        mark = self.session.mark()
        self.pointer.click(*self.button)
        self.assertTrue(
            self.session.expect_from(mark, CLICK, timeout_s=CLICK_TIMEOUT_S),
            f"{what}: a click on the button at {self.button} fired nothing\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        return mark

    def test_a_click_on_the_button_fires_it(self) -> None:
        mark = self._click_on_button("the first click")
        self.session._pump(1.0)
        fired = CLICK.findall(bytes(self.session.buf[mark:]))
        self.assertEqual(
            len(fired), 1, f"one click fired the action {len(fired)} times: {fired}"
        )

    def test_b_a_press_released_off_the_button_fires_nothing(self) -> None:
        self.pointer.move_to(*self.button)
        mark = self.session.mark()
        dx = self.checkbox[0] - self.button[0]
        dy = self.checkbox[1] - self.button[1]
        end = self.pointer.drag(dx, dy)
        self.assertEqual(
            end,
            self.checkbox,
            f"the drag from the button stopped at {end}, not on the checkbox",
        )
        self.session._pump(SILENCE_S)
        self.assertIsNone(
            CLICK.search(bytes(self.session.buf[mark:])),
            "a press on the button released over the checkbox fired an action\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self._click_on_button("after the press released off it")


if __name__ == "__main__":
    unittest.main()

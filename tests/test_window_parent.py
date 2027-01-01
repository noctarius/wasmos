"""GFX_IPC_SET_WINDOW_PARENT: a window transient for another.

/examples/probes/window_parent (examples/zig/window_parent) opens two windows of its
own and makes the second transient for the first, the shape a dialog of one
process takes over another's window (the file chooser over the app that asked
for it; docs/architecture/20-graphics-framebuffer-and-compositor.md). Each
stage prints a marker:

  self refused    a window cannot be its own parent
  linked          B becomes transient for A
  cycle refused   A cannot then become transient for B
  child takes focus
                  focusing A gives the focus to its visible child B, so a
                  dialog stays in front of what it belongs to
  hidden child returns focus
                  hiding the focused B gives the focus back to A, so an app
                  keeps the keyboard once its dialog is done
  foreign refused a window of another process that never allowed it
                  (GFX_IPC_ALLOW_TRANSIENT) cannot be made a parent: a
                  process could otherwise take that window's focus, and the
                  keys typed into it, for good

Regression: review of #541 -- any process could make its window transient
for any other's, and every focus of the victim's window then went to it.
"""

import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package("/examples/probes/window_parent.wap")
class WindowParentTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # Windows need the compositor to own a framebuffer: -nographic would
        # remove the display device.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=200, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_a_transient_window_stays_with_its_parent(self):
        start = self.session.send_command(
            "spawn /examples/probes/window_parent", timeout_s=60
        )
        for needle in (
            b"[test] window parent self refused",
            b"[test] window parent linked",
            b"[test] window parent cycle refused",
            b"[test] window parent child takes focus",
            b"[test] window parent hidden child returns focus",
            b"[test] window parent foreign refused",
            b"[test] window parent done",
        ):
            if not self.session.expect_from(start, needle, timeout_s=60):
                self.fail(
                    f"{needle!r} never arrived -- the stage before it broke.\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )


if __name__ == "__main__":
    unittest.main()

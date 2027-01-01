"""GFX_WINDOW_FLAG_SYSTEM_MODAL: one window over a frozen, blurred screen.

/examples/probes/system_modal (examples/zig/system_modal, holding system.control)
opens window A and focuses it, then window M, and makes M system-modal:

  takes focus    M itself gets the focus the moment it becomes modal, though
                 it has a visible transient window C, which otherwise takes
                 M's focus and is neither painted nor hit while M is modal
                 (Regression: review of #582)
  holds focus    focusing A is refused GFX.BUSY while M is modal
  is alone       a second modal window is refused GFX.BUSY
  lifted         clearing the flag gives the focus back to A

It then makes M modal again and ends with it up; the compositor must lift the
modal state when the process goes ("[gfx] system modal lifted" a second time),
or every window would stay unreachable.

While `system_modal pair` keeps a modal window up, the process it starts
(`system_modal_unprivileged outside`) cannot focus a window of its own: the
modal window is in charge of every process, not only the one that raised it.
The holder then ends with its window up, and the modal state is lifted.

/examples/probes/system_modal_unprivileged (the same source, no system.control)
opens a window -- which it can focus, so nothing was left modal -- and asking
for the flag is refused GFX.PERMISSION: the flag takes every input and blanks
the screen, which only the system may do (the workbench's launch confirmation,
#557).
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

from qemu_test_framework import (
    QemuSession,
    await_desktop_apps,
    default_config,
    requires_package,
)


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(
    "/examples/probes/system_modal.wap",
    "/examples/probes/system_modal_unprivileged.wap",
)
class SystemModalTest(unittest.TestCase):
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
        # The demo apps sysinit starts take the focus with their first frame;
        # one landing after the probe focused its window would be the window
        # the focus returns to when the modal state lifts.
        await_desktop_apps(cls.session)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def expect_all(self, start, needles):
        for needle in needles:
            if not self.session.expect_from(start, needle, timeout_s=60):
                self.fail(
                    f"{needle!r} never arrived -- the stage before it broke.\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )

    def test_a_modal_window_holds_the_screen_until_it_goes(self):
        start = self.session.send_command(
            "spawn /examples/probes/system_modal", timeout_s=60
        )
        self.expect_all(
            start,
            (
                b"[gfx] system modal window",
                b"[test] system modal takes focus",
                b"[test] system modal holds focus",
                b"[test] system modal is alone",
                b"[gfx] system modal lifted",
                b"[test] system modal lifted",
                b"[test] system modal done",
            ),
        )
        # The process ended with M modal: its windows are reclaimed and the
        # modal state with them.
        if not self.session.await_output(
            b"[gfx] system modal lifted", timeout_s=60, count=2
        ):
            self.fail(
                "the modal window outlived its process: the screen stayed blocked\n"
                f"--- tail ---\n{self.session.tail()}\n"
            )

        # Another process, while a modal window of someone else's is up: the
        # holder starts it and waits for it, then ends with its window up.
        start = self.session.send_command(
            "spawn /examples/probes/system_modal pair", timeout_s=60
        )
        self.expect_all(
            start,
            (
                b"[test] system modal holding",
                b"[test] system modal outside refused",
            ),
        )
        if not self.session.await_output(
            b"[gfx] system modal lifted", timeout_s=60, count=3
        ):
            self.fail(
                "the held modal window outlived its process\n"
                f"--- tail ---\n{self.session.tail()}\n"
            )

        start = self.session.send_command(
            "spawn /examples/probes/system_modal_unprivileged refused", timeout_s=60
        )
        self.expect_all(
            start,
            (
                b"[test] system modal refused",
                b"[test] system modal done",
            ),
        )


if __name__ == "__main__":
    unittest.main()

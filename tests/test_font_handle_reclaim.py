"""A font client's handles are released when it ends.

Regression: 2026-12-05-font-handles-never-reclaimed -- the font service kept
every handle it ever opened in a fixed 16-entry table and freed none of them:
there is no close request, and a client that ended left its handles behind.
Every libui window opens one, so after a session had opened about a dozen
windows (the desktop's own apps take several at boot) every further app failed
to open a font with WASMOS_ERR_FONT_BUSY, and libui's ui_init gave up on its
window.

font_probe opens one handle and exits. Run more times than the table ever held,
every run must still get a handle.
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

from qemu_test_framework import QemuSession, default_config, requires_driver

# More clients than the old fixed table had entries, on top of the handles the
# desktop's own windows hold.
RUNS = 24
HANDLE_OK = re.compile(rb"font-probe: handle \d+")
OUTCOME = re.compile(rb"font-probe: (handle \d+|open failed -?\d+|no font service)")


@requires_driver("WASMOS_DRV_VIRTIO_GPU", on=("aarch64",))
class FontHandleReclaimTest(unittest.TestCase):
    session: QemuSession

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device, and without it the compositor
        # and the libui apps that hold handles at boot never start.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.addClassCleanup(cls._stop_session)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)

    @classmethod
    def _stop_session(cls):
        try:
            cls.session.send("halt")
        except RuntimeError:
            pass
        cls.session.close()

    def test_handles_of_ended_clients_are_released(self):
        for run in range(1, RUNS + 1):
            start = self.session.send_command("font_probe")
            self.assertTrue(
                self.session.expect_from(start, OUTCOME, timeout_s=30),
                f"run {run}: font_probe reported nothing\n"
                f"--- tail ---\n{self.session.tail()}\n",
            )
            output = bytes(self.session.buf[start:])
            self.assertRegex(
                output,
                HANDLE_OK,
                f"run {run} of {RUNS} could not open a font handle: the handles "
                f"of the clients before it were not released",
            )


if __name__ == "__main__":
    unittest.main()

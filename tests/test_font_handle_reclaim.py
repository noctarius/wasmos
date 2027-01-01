"""A font client's handles are released when it ends.

Regression: 2026-12-05-font-handles-never-reclaimed -- the font service kept
every handle it ever opened in a fixed 16-entry table and freed none of them:
there is no close request, and a client that ended left its handles behind.
Every libui window opens one, so after a session had opened about a dozen
windows (the desktop's own apps take several at boot) every further app failed
to open a font with WASMOS_ERR_FONT_BUSY, and libui's ui_init gave up on its
window.

font_probe opens one handle and exits, or, given a handle id, asks the service
about that handle. The reclaim itself is observed directly: once the client
that opened a handle has ended, asking about it from another client answers
WASMOS_ERR_FONT_INVALID (no such handle) rather than WASMOS_ERR_FONT_PERMISSION
(a live handle someone else owns). A second case runs more clients than the
old table ever held; the table now grows, so that case alone would pass even
without the reclaim, and guards against running out instead.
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

# More clients than the old fixed table had entries, on top of the handles the
# desktop's own windows hold.
RUNS = 24
HANDLE_OK = re.compile(rb"font-probe: handle \d+\r?\n")
HANDLE_ID = re.compile(rb"font-probe: handle (\d+)\r?\n")
# Each outcome is matched to its line end: a serial read can stop inside a
# number, and an unanchored match would take the digits read so far.
OUTCOME = re.compile(
    rb"font-probe: (handle \d+|open failed -?\d+|metrics -?\d+|"
    rb"request failed -?\d+|no font service)\r?\n"
)
METRICS = re.compile(rb"font-probe: metrics (-?\d+)\r?\n")
# Packed font-domain codes (abi/errors.yaml: font is domain 12; INVALID is code
# 1, PERMISSION code 2); a packed code is -((domain << 16) | code).
FONT_INVALID = -((12 << 16) | 1)
FONT_PERMISSION = -((12 << 16) | 2)


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package("/examples/probes/font_probe.wap")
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

    def _run_probe(self, cmd: str) -> bytes:
        start = self.session.send_command(cmd)
        self.assertTrue(
            self.session.expect_from(start, OUTCOME, timeout_s=30),
            f"'{cmd}' reported nothing\n--- tail ---\n{self.session.tail()}\n",
        )
        return bytes(self.session.buf[start:])

    def test_an_ended_clients_handle_is_freed(self):
        """The handle of a client that has ended no longer exists."""
        opened = HANDLE_ID.search(self._run_probe("font_probe"))
        self.assertIsNotNone(opened, "the first probe could not open a handle")
        handle = int(opened.group(1))
        answer = METRICS.search(self._run_probe(f"font_probe {handle}"))
        self.assertIsNotNone(answer, "the second probe got no answer about the handle")
        status = int(answer.group(1))
        self.assertNotEqual(
            status,
            FONT_PERMISSION,
            f"handle {handle} still exists after the client that opened it ended",
        )
        self.assertEqual(status, FONT_INVALID, f"unexpected status {status}")

    def test_clients_keep_getting_handles(self):
        """More clients than the old 16-entry table held, one after another."""
        for run in range(1, RUNS + 1):
            self.assertRegex(
                self._run_probe("font_probe"),
                HANDLE_OK,
                f"run {run} of {RUNS} could not open a font handle",
            )


if __name__ == "__main__":
    unittest.main()

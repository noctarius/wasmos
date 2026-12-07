"""The graphical terminal hosts a shell on a vt pseudo slot.

terminal is a libui window whose content is the slot's grid, so nothing the
shell inside it prints reaches a serial line. The terminal's own console --
the slot it was started from -- is the observable channel: once the window is
open, it opens a pseudo slot, lends the vt its grid, spawns cli.wap pinned to
the slot and reports "[terminal] session on slot <n>, shell pid <p>". A failed
step reports "[terminal] <step> failed: <status>" and closes the window.
`ps` then shows whether that shell is still running.

Regression: the shell exited the moment it started ("[pm] refused
system.control to cli: the requester holds neither it nor spawn.grant"): the
process manager grants a child only capabilities its spawner holds, and the
terminal held none of the shell's, so the session line appeared and the shell
was already gone. It cost every session its shell.

Why this test needs a DISPLAY: the terminal opens a compositor window before it
talks to the vt, and without a framebuffer the compositor has no window to give
it. `display = "none"` keeps the display device without opening a host window.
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

SESSION = re.compile(rb"\[terminal\] session on slot (\d+), shell pid (\d+)")
STEP_FAILED = re.compile(rb"\[terminal\] [^\r\n]* failed: -?\d+")
SHELL_EXITED = b"[terminal] shell exited"


def ps_row(pid: int, name: str) -> "re.Pattern[bytes]":
    """A `ps` table row: the pid first, the name last."""
    return re.compile(rb"(?m)^\s*%d\s+\d+\s.*\s%s\r?$" % (pid, name.encode()))


@requires_driver("WASMOS_DRV_VIRTIO_GPU", on=("aarch64",))
class TerminalTest(unittest.TestCase):
    """terminal opens a pseudo slot and starts a shell on it."""

    session: QemuSession

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device; without it the compositor
        # never owns a framebuffer and the terminal never gets a window.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_starts_a_shell_on_a_pseudo_slot(self):
        """The session line names a slot past the fixed four and a live shell."""
        start = self.session.send_command("spawn terminal")
        found = self.session.expect_from(start, SESSION, timeout_s=90)
        output = bytes(self.session.buf[start:])
        failed = STEP_FAILED.search(output)
        self.assertIsNone(
            failed,
            f"a terminal step failed: {failed.group(0) if failed else b''!r}\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            found,
            f"the terminal never reported its session\n--- tail ---\n{self.session.tail()}\n",
        )
        match = SESSION.search(output)
        self.assertGreaterEqual(int(match.group(1)), 4, "the slot is not a pseudo slot")
        pid = int(match.group(2))
        self.assertGreater(pid, 0)

        listed = self.session.send_command("ps", timeout_s=20)
        running = self.session.expect_from(listed, ps_row(pid, "cli"), timeout_s=20)
        self.assertNotIn(
            SHELL_EXITED,
            bytes(self.session.buf[start:]),
            f"the shell exited\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            running,
            f"ps shows no shell with pid {pid}\n--- tail ---\n{self.session.tail()}\n",
        )


if __name__ == "__main__":
    unittest.main()

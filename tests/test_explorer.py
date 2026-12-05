"""The graphical file explorer reads the VFS through fs-manager's client protocol.

explorer is a libui window, so what it shows is not on any serial line. Started
with -v it also writes every status line to its console as
"explorer: <path>: <status>", and that is the observable channel here: a listing
reports "<n> item(s)", a failure reports what failed.

Regression: 2026-12-05-explorer-chdir-without-buffer -- fs-manager's CHDIR
carries its target in a client-owned transfer buffer and answers the resolved
working directory back into it, so a CHDIR that names no buffer is refused.
explorer still sent its "go to the root" CHDIR with no buffer (arg2 = arg3 = 0),
every startup failed with "FS unavailable", and the window never listed
anything.

Why this test needs a DISPLAY: explorer opens a compositor window before it
touches the filesystem, and without a framebuffer the compositor has no window
to give it. `display = "none"` keeps the display device without opening a host
window.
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

# A successful listing of the root, as explorer -v reports it.
ROOT_LISTED = re.compile(rb"explorer: /: \d+ items?")
# A successful listing of /boot, under the canonical path fs-manager resolved.
BOOT_LISTED = re.compile(rb"explorer: /boot: \d+ items?")
# What explorer reported when its first CHDIR was refused.
FS_UNAVAILABLE = b"FS unavailable"


@requires_driver("WASMOS_DRV_VIRTIO_GPU", on=("aarch64",))
class ExplorerTest(unittest.TestCase):
    """explorer lists the VFS it is started in."""

    session: QemuSession

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device; without it the compositor
        # never owns a framebuffer and explorer never gets a window.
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

    def test_lists_the_root_at_startup(self):
        """explorer starts at the VFS root and lists it."""
        start = self.session.send_command("spawn explorer -v")
        listed = self.session.expect_from(start, ROOT_LISTED, timeout_s=60)
        output = bytes(self.session.buf[start:])
        self.assertNotIn(
            FS_UNAVAILABLE,
            output,
            f"explorer could not change to the root directory\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            listed,
            f"explorer never reported a listing of /\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_opens_the_directory_it_is_started_in(self):
        """A start directory reaches fs-manager as a CHDIR with a path, and the
        window shows the path fs-manager resolved it to: a trailing slash and a
        doubled one are gone."""
        start = self.session.send_command("spawn explorer -v //boot/")
        listed = self.session.expect_from(start, BOOT_LISTED, timeout_s=60)
        self.assertTrue(
            listed,
            f"explorer never reported a listing of /boot\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )


if __name__ == "__main__":
    unittest.main()

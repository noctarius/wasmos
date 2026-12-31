"""Symbolic links on a WFS volume, stored on disk and followed by fs-manager.

WFS records a link as an object of type WFS_TYPE_SYMLINK whose content is the
target (docs/WFS_WASMOS_FILE_SYSTEM.md §20): inline in the record up to 144
bytes, in a block beyond. The driver never follows one. Its walk stops there
and answers with a redirect, and fs-manager splices the target in and routes
the result again (docs/architecture/18-filesystem-stack.md, "Symbolic Links").
These cases pin what that means on a real volume:

- links the host formatter put in the image read through, the 165-byte one
  from a block (scripts/wfs/hello-near, scripts/wfs/hello-far),
- `ls` marks them and names their targets,
- a link made on WFS leads off the volume, into tmpfs and FAT,
- a link to /wfs/nested reaches the tmpfs mounted THERE, not the directory WFS
  holds under it, which is why a backend never follows a link itself,
- the links survive an unmount, fsck.wfs finds the volume consistent with them
  in it, and they read the same after the volume is mounted again.

The cases share one session and run in name order: the last one unmounts the
volume the others wrote to.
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

from qemu_test_framework import QemuSession, default_config, wfs_block_id

PROMPT = b"wamos> "
# Content of scripts/wfs/hello.txt, which both image links name.
HELLO_TEXT = b"hello from the WFS volume"
# The first line of the boot script on the FAT volume.
SYSINIT_FIRST_LINE = b"# sysinit.rc -- boot-time service startup script"
# scripts/wfs/nested/covered.txt, which the tmpfs at /wfs/nested covers.
COVERED_TEXT = b"exists only to be covered"
DEVICE = wfs_block_id()


class WfsSymlinkTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _run(self, cmd: str, timeout_s: int = 30) -> bytes:
        """Send `cmd` and return what it printed before the next prompt, with
        line endings normalized to '\n'."""
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        out = bytes(self.session.buf[start:])
        cut = out.index(PROMPT)
        line_start = out.rfind(b"\n", 0, cut)
        return out[: line_start + 1 if line_start >= 0 else 0].replace(b"\r\n", b"\n")

    def _ok(self, cmd: str, timeout_s: int = 30) -> bytes:
        """Run `cmd` and fail on any refusal it printed."""
        out = self._run(cmd, timeout_s=timeout_s)
        for refusal in (b"failed", b"usage:", b"ln:", b"refused"):
            self.assertNotIn(refusal, out, f"'{cmd}' was refused\n{out!r}")
        return out

    def test_1_links_from_the_image_read_their_target(self):
        """The formatter's links: one inline, one whose target fills a block."""
        out = self._run("cat /wfs/hello-near")
        self.assertIn(HELLO_TEXT, out, f"inline target\n{out!r}")
        out = self._run("cat /wfs/hello-far")
        self.assertIn(HELLO_TEXT, out, f"165-byte target, stored in a block\n{out!r}")

    def test_2_ls_marks_links_and_names_their_targets(self):
        self._ok("cd /wfs")
        listing = self._run("ls")
        self.assertIn(b"hello-near@ -> hello.txt", listing, f"listing\n{listing!r}")
        self.assertIn(
            b"hello-far@ -> a-directory-name-past-fifteen-bytes/../",
            listing,
            f"listing\n{listing!r}",
        )
        self.assertIn(
            b"\nhello.txt\n", b"\n" + listing, f"the target is a file\n{listing!r}"
        )
        self._ok("cd /")

    def test_3_a_link_on_wfs_leads_off_the_volume(self):
        """Targets on tmpfs and FAT: fs-manager routes them, not the driver."""
        self._ok("mkdir -p /tmp/wsl/inner")
        self._ok("ln -s /tmp/wsl /wfs/to_tmp")
        self._ok("ln -s /wasmos/system/sysinit.rc /wfs/to_boot")
        out = self._run("cat /wfs/to_boot")
        self.assertIn(
            SYSINIT_FIRST_LINE, out, f"read through a WFS link into FAT\n{out!r}"
        )
        self._ok("cd /wfs/to_tmp")
        self.assertIn(b"/wfs/to_tmp\n", self._run("pwd"), "the logical path")
        self.assertIn(b"/tmp/wsl\n", self._run("pwd -P"), "the physical path")
        listing = self._run("ls")
        self.assertIn(b"inner/", listing, f"the tmpfs directory\n{listing!r}")
        self._ok("cd /")

    def test_4_a_link_to_a_nested_mount_reaches_the_mount(self):
        """`nested` inside the volume is covered by a tmpfs mount.

        A driver that followed the link itself would land in its own
        directory and find covered.txt; through fs-manager it lands in the
        tmpfs.
        """
        self._ok("mkdir /wfs/nested/only_in_tmpfs")
        self._ok("ln -s nested /wfs/to_nested")
        self._ok("cd /wfs/to_nested")
        self.assertIn(b"/wfs/nested\n", self._run("pwd -P"), "standing in the mount")
        listing = self._run("ls")
        self.assertIn(b"only_in_tmpfs/", listing, f"the tmpfs content\n{listing!r}")
        self.assertNotIn(b"covered.txt", listing, f"the covered directory\n{listing!r}")
        out = self._run("cat /wfs/to_nested/covered.txt")
        self.assertNotIn(COVERED_TEXT, out, f"read the covered file\n{out!r}")
        # The read was refused, not merely silent: `cat` prints a bare
        # "fs failed" for any refusal, and NOT_FOUND is the only one a tmpfs
        # without the file gives.
        self.assertIn(b"failed", out, f"the read was not refused\n{out!r}")
        self._ok("cd /")

    def test_5_links_survive_an_unmount_and_check_consistent(self):
        """Unmount, check, mount again: the links are on disk, not in memory."""
        self._ok("cd /")
        out = self._run("umount /wfs/nested", timeout_s=40)
        self.assertIn(b"unmounted", out, f"the nested mount\n{out!r}")
        out = self._run("umount /wfs", timeout_s=40)
        self.assertIn(b"unmounted", out, f"the volume\n{out!r}")
        out = self._run(f"fsck.wfs {DEVICE}", timeout_s=60)
        self.assertIn(b"[fsck.wfs] consistent", out, f"fsck over the links\n{out!r}")
        out = self._run(f"mount -t wfs /wfs {DEVICE}", timeout_s=40)
        self.assertIn(b"mount: mounted", out, f"mounted again\n{out!r}")

        out = self._run("cat /wfs/hello-far")
        self.assertIn(HELLO_TEXT, out, f"the image link after the remount\n{out!r}")
        out = self._run("cat /wfs/to_boot")
        self.assertIn(SYSINIT_FIRST_LINE, out, f"a link made at runtime\n{out!r}")
        self._ok("cd /wfs")
        listing = self._run("ls")
        self.assertIn(b"to_tmp@ -> /tmp/wsl", listing, f"listing\n{listing!r}")
        self.assertIn(b"to_nested@ -> nested", listing, f"listing\n{listing!r}")
        self._ok("cd /")


if __name__ == "__main__":
    unittest.main()

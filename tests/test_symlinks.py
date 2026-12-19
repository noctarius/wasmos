"""Symbolic links, resolved by fs-manager across mounts.

A backend stores a link and never follows one: its walk stops at the link and
answers with a redirect carrying the target, and fs-manager splices the target
into the path and routes the result again -- possibly to another filesystem
(docs/architecture/18-filesystem-stack.md, "Symbolic Links"). These cases pin
what that buys and what it refuses, as a user sees it from the shell:

- a link in the tmpfs root leads into the FAT volume at /boot, and a file read
  through it is the file at its target,
- `ls` marks a link and names its target, including a dangling one,
- a cycle ends in SYMLINK_LOOP instead of hanging,
- `cd` through a link keeps the LOGICAL path (`pwd`), while fs-manager stands in
  the PHYSICAL one (`pwd -P`), and `..` returns the way it came,
- a filesystem with no link type (FAT) refuses to create one.

One session serves every case; each works in a directory of its own under /tmp,
so no case depends on another's leftovers or on the order unittest picks.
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

from qemu_test_framework import QemuSession, default_config

PROMPT = b"wamos> "
# The first line of the boot script on the FAT volume: a file that exists on
# every build and is plain text, so reading it through a link is checkable.
SYSINIT_FIRST_LINE = b"# sysinit.rc -- boot-time service startup script"
# WASMOS_ERR_FS_NOT_FOUND as wasmos_strerror decodes it (abi/errors.yaml).
NOT_FOUND_TEXT = b"path component or target entry does not exist"


class SymlinkTest(unittest.TestCase):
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
        """Send `cmd` and return what it printed before the next prompt.

        The prompt carries the working directory ("/tmp/x wamos> "), so the
        output ends at the start of the line holding the next prompt. Line
        endings are normalized to '\n'.
        """
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        out = bytes(self.session.buf[start:])
        cut = out.index(PROMPT)
        line_start = out.rfind(b"\n", 0, cut)
        return out[: line_start + 1 if line_start >= 0 else 0].replace(b"\r\n", b"\n")

    def _ok(self, cmd: str) -> bytes:
        """Run `cmd` and fail on any refusal it printed."""
        out = self._run(cmd)
        for refusal in (b"failed", b"usage:", b"ln:"):
            self.assertNotIn(refusal, out, f"'{cmd}' was refused\n{out!r}")
        return out

    def test_a_link_into_another_mount_reads_the_target(self):
        """A tmpfs link to a FAT directory reads the FAT file behind it."""
        self._ok("mkdir -p /tmp/sl_cross")
        self._ok("ln -s /boot/system /tmp/sl_cross/sys")
        out = self._run("cat /tmp/sl_cross/sys/sysinit.rc")
        self.assertIn(SYSINIT_FIRST_LINE, out, f"read through the link\n{out!r}")

    def test_a_relative_target_resolves_from_the_links_directory(self):
        """`../b/f` in /tmp/sl_rel/a names /tmp/sl_rel/b/f, not a path from the cwd."""
        self._ok("mkdir -p /tmp/sl_rel/a /tmp/sl_rel/b")
        self._ok("ln -s /boot/system/sysinit.rc /tmp/sl_rel/b/f")
        self._ok("ln -s ../b/f /tmp/sl_rel/a/rel")
        self._ok("cd /")
        out = self._run("cat /tmp/sl_rel/a/rel")
        self.assertIn(SYSINIT_FIRST_LINE, out, f"two hops, one relative\n{out!r}")

    def test_ls_marks_a_link_and_names_its_target(self):
        """`ls` shows `name@ -> target`, a dangling link included."""
        self._ok("mkdir -p /tmp/sl_ls")
        self._ok("ln -s /boot/system /tmp/sl_ls/sys")
        self._ok("ln -s /nowhere/at/all /tmp/sl_ls/dangling")
        # '@' is legal in names: the listing marks a link with "/@", which no
        # name can contain, so neither of these is mistaken for the other.
        self._ok("mkdir /tmp/sl_ls/mail@")
        self._ok("ln -s /boot/system /tmp/sl_ls/at@")
        self._ok("cd /tmp/sl_ls")
        listing = self._run("ls")
        self.assertIn(b"sys@ -> /boot/system", listing, f"listing\n{listing!r}")
        self.assertIn(b"dangling@ -> /nowhere/at/all", listing, f"listing\n{listing!r}")
        self.assertIn(b"\nmail@/\n", b"\n" + listing, f"listing\n{listing!r}")
        self.assertIn(b"at@@ -> /boot/system", listing, f"listing\n{listing!r}")

    def test_a_dangling_link_is_not_found(self):
        """Following a link whose target is missing is NOT_FOUND for the target.

        Observed through `cd`, which prints the decoded reason; the shell stays
        where it was.
        """
        self._ok("mkdir -p /tmp/sl_dangle")
        self._ok("ln -s /tmp/sl_dangle/missing /tmp/sl_dangle/l")
        self._ok("cd /tmp/sl_dangle")
        out = self._run("cd l")
        self.assertIn(b"fs failed: " + NOT_FOUND_TEXT, out, f"dangling link\n{out!r}")
        self.assertIn(b"/tmp/sl_dangle\n", self._run("pwd"))
        self._ok("cd /")

    def test_a_cycle_ends_in_symlink_loop(self):
        """Two links naming each other are refused after the hop limit, not followed forever."""
        self._ok("mkdir -p /tmp/sl_loop")
        self._ok("ln -s /tmp/sl_loop/b /tmp/sl_loop/a")
        self._ok("ln -s /tmp/sl_loop/a /tmp/sl_loop/b")
        out = self._run("cd /tmp/sl_loop/a")
        self.assertIn(b"symbolic links than the hop limit", out, f"loop\n{out!r}")
        # The shell still answers: the loop ended in fs-manager, not in a hang.
        self._ok("cd /")

    def test_cd_through_a_link_keeps_the_logical_path(self):
        """`pwd` shows the path as walked, `pwd -P` where it leads, `..` returns."""
        self._ok("mkdir -p /tmp/sl_cd")
        self._ok("ln -s /boot/system /tmp/sl_cd/sys")
        self._ok("cd /tmp/sl_cd/sys")
        self.assertIn(b"/tmp/sl_cd/sys\n", self._run("pwd"))
        self.assertIn(b"/boot/system\n", self._run("pwd -P"))
        # fs-manager stands in the physical directory: a relative path from
        # here is resolved there.
        out = self._run("cat sysinit.rc")
        self.assertIn(SYSINIT_FIRST_LINE, out, f"relative read in the target\n{out!r}")
        # `..` removes the last component as typed, back to the link's directory.
        self._ok("cd ..")
        self.assertIn(b"/tmp/sl_cd\n", self._run("pwd"))
        self.assertIn(b"/tmp/sl_cd\n", self._run("pwd -P"))
        # `cd -P` adopts the physical path.
        self._ok("cd -P sys")
        self.assertIn(b"/boot/system\n", self._run("pwd"))
        self._ok("cd /")

    def test_fat_refuses_to_create_a_link(self):
        """FAT has no link type: SYMLINK is unsupported, and nothing is created."""
        out = self._run("ln -s /tmp /boot/sl_fat_link")
        self.assertIn(b"ln: /boot/sl_fat_link:", out, f"ln on FAT\n{out!r}")
        self.assertIn(b"unsupported", out.lower(), f"ln on FAT\n{out!r}")
        self._ok("cd /boot")
        self.assertNotIn(b"sl_fat_link", self._run("ls"))
        self._ok("cd /")


if __name__ == "__main__":
    unittest.main()

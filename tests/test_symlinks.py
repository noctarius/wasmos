"""Symbolic links, resolved by fs-manager across mounts.

A backend stores a link and never follows one: its walk stops at the link and
answers with a redirect carrying the target, and fs-manager splices the target
into the path and routes the result again -- possibly to another filesystem
(docs/architecture/18-filesystem-stack.md, "Symbolic Links"). These cases pin
what that buys and what it refuses, as a user sees it from the shell:

- a link in the tmpfs root leads into the system volume at /wasmos, and a file
  read through it is the file at its target,
- `ls` marks a link and names its target, including a dangling one,
- a cycle ends in SYMLINK_LOOP instead of hanging,
- `cd` through a link keeps the LOGICAL path (`pwd`), while fs-manager stands in
  the PHYSICAL one (`pwd -P`), and `..` returns the way it came,
- a filesystem with no link type (FAT) refuses to create one,
- `mount` and `umount` through a link act on the physical directory (#628),
- a rename whose paths start on two mounts but resolve onto one is done, and
  one that really spans two mounts is still refused (#632).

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

from qemu_test_framework import QemuSession, default_config, requires_package

PROMPT = b"wamos> "
# The first line of the boot script on the system volume: a file that exists on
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
        self._ok("ln -s /wasmos/system /tmp/sl_cross/sys")
        out = self._run("cat /tmp/sl_cross/sys/sysinit.rc")
        self.assertIn(SYSINIT_FIRST_LINE, out, f"read through the link\n{out!r}")

    def test_a_relative_target_resolves_from_the_links_directory(self):
        """`../b/f` in /tmp/sl_rel/a names /tmp/sl_rel/b/f, not a path from the cwd."""
        self._ok("mkdir -p /tmp/sl_rel/a /tmp/sl_rel/b")
        self._ok("ln -s /wasmos/system/sysinit.rc /tmp/sl_rel/b/f")
        self._ok("ln -s ../b/f /tmp/sl_rel/a/rel")
        self._ok("cd /")
        out = self._run("cat /tmp/sl_rel/a/rel")
        self.assertIn(SYSINIT_FIRST_LINE, out, f"two hops, one relative\n{out!r}")

    def test_ls_marks_a_link_and_names_its_target(self):
        """`ls` shows `name@ -> target`, a dangling link included."""
        self._ok("mkdir -p /tmp/sl_ls")
        self._ok("ln -s /wasmos/system /tmp/sl_ls/sys")
        self._ok("ln -s /nowhere/at/all /tmp/sl_ls/dangling")
        # '@' is legal in names: the listing marks a link with "/@", which no
        # name can contain, so neither of these is mistaken for the other.
        self._ok("mkdir /tmp/sl_ls/mail@")
        self._ok("ln -s /wasmos/system /tmp/sl_ls/at@")
        self._ok("cd /tmp/sl_ls")
        listing = self._run("ls")
        self.assertIn(b"sys@ -> /wasmos/system", listing, f"listing\n{listing!r}")
        self.assertIn(b"dangling@ -> /nowhere/at/all", listing, f"listing\n{listing!r}")
        self.assertIn(b"\nmail@/\n", b"\n" + listing, f"listing\n{listing!r}")
        self.assertIn(b"at@@ -> /wasmos/system", listing, f"listing\n{listing!r}")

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
        self._ok("ln -s /wasmos/system /tmp/sl_cd/sys")
        self._ok("cd /tmp/sl_cd/sys")
        self.assertIn(b"/tmp/sl_cd/sys\n", self._run("pwd"))
        self.assertIn(b"/wasmos/system\n", self._run("pwd -P"))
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
        self.assertIn(b"/wasmos/system\n", self._run("pwd"))
        self._ok("cd /")

    def test_fat_refuses_to_create_a_link(self):
        """FAT has no link type: SYMLINK is unsupported, and nothing is created.
        On /user, a writable FAT mount: /boot is read-only and refuses it as a
        write first (tests/test_boot_read_only.py)."""
        out = self._run("ln -s /tmp /user/sl_fat_link")
        self.assertIn(b"ln: /user/sl_fat_link:", out, f"ln on FAT\n{out!r}")
        self.assertIn(b"unsupported", out.lower(), f"ln on FAT\n{out!r}")
        self._ok("cd /user")
        self.assertNotIn(b"sl_fat_link", self._run("ls"))
        self._ok("cd /")

    @requires_package("system/utils/mount.wap", "system/utils/umount.wap")
    def test_a_mount_through_a_link_is_placed_on_its_target(self):
        """Regression: #628. `mount` through a link places the mount on the
        directory the link leads to, where every lookup through the link
        arrives; `umount` through the link removes it."""
        self._ok("mkdir -p /tmp/mnt628/real")
        self._ok("ln -s /tmp/mnt628/real /tmp/mnt628/l")
        self._ok("mount -t tmpfs /tmp/mnt628/l")
        table = self._run("mount")
        self.assertIn(
            b"/tmp/mnt628/real", table, f"the mount is on the target\n{table!r}"
        )
        self.assertNotIn(b"/tmp/mnt628/l", table, f"not on the link\n{table!r}")
        self._ok("mkdir /tmp/mnt628/l/inside")
        listing = self._ls("/tmp/mnt628/real")
        self.assertIn(b"inside", listing, f"the link reaches the mount\n{listing!r}")
        out = self._ok("umount /tmp/mnt628/l")
        self.assertIn(b"unmounted", out, f"umount through the link\n{out!r}")
        table = self._run("mount")
        self.assertNotIn(b"/tmp/mnt628/real", table, f"the mount is gone\n{table!r}")
        listing = self._ls("/tmp/mnt628/real")
        self.assertNotIn(
            b"inside", listing, f"what the mount held went with it\n{listing!r}"
        )

    def _ls(self, path: str) -> bytes:
        """List `path` (the shell's `ls` lists the working directory), then
        return to "/" so no case is left standing inside a mount."""
        self._ok(f"cd {path}")
        listing = self._run("ls")
        self._ok("cd /")
        return listing

    def _probe(self, args: str, done: bytes) -> bytes:
        """Spawn open_probe with `args` and return its whole line starting
        `done` (expect_line_from)."""
        start = self.session.send_command(
            f"spawn /examples/probes/open_probe {args}", timeout_s=30
        )
        line = self.session.expect_line_from(start, done, timeout_s=30)
        if line is None:
            self.fail(
                f"open_probe {args} never reported\n--- tail ---\n{self.session.tail()}\n"
            )
        return line

    @requires_package("system/utils/mount.wap", "/examples/probes/open_probe.wap")
    def test_a_rename_through_a_link_onto_one_mount_is_done(self):
        """Regression: #632. Two paths that start on different mounts as
        written but resolve onto one are renamed; two that really span two
        mounts are refused."""
        self._ok("mkdir -p /tmp/ren632/m")
        self._ok("mount -t tmpfs /tmp/ren632/m")
        self._ok("mkdir /tmp/ren632/m/d")
        self._ok("ln -s /tmp/ren632/m/d /tmp/ren632/l")
        self._probe(
            "write /tmp/ren632/m/d/a", b"[test] open_probe wrote /tmp/ren632/m/d/a"
        )
        line = self._probe(
            "rename /tmp/ren632/m/d/a /tmp/ren632/l/b",
            b"[test] open_probe rename /tmp/ren632/m/d/a /tmp/ren632/l/b:",
        )
        self.assertIn(b": ok", line, "a destination through a link onto the same mount")
        line = self._probe(
            "rename /tmp/ren632/l/b /tmp/ren632/m/c",
            b"[test] open_probe rename /tmp/ren632/l/b /tmp/ren632/m/c:",
        )
        self.assertIn(b": ok", line, "a source through a link onto the same mount")
        listing = self._ls("/tmp/ren632/m")
        self.assertIn(b"c", listing.split(), f"the file arrived\n{listing!r}")
        # Both paths route to the root as written and resolve onto the mount.
        self._ok("ln -s /tmp/ren632/m /tmp/ren632/l2")
        line = self._probe(
            "rename /tmp/ren632/l2/c /tmp/ren632/l/e",
            b"[test] open_probe rename /tmp/ren632/l2/c /tmp/ren632/l/e:",
        )
        self.assertIn(b": ok", line, "two links in one mount, onto another")
        listing = self._ls("/tmp/ren632/m/d")
        self.assertIn(b"e", listing.split(), f"the file arrived\n{listing!r}")
        line = self._probe(
            "rename /tmp/ren632/m/d/e /tmp/ren632/e",
            b"[test] open_probe rename /tmp/ren632/m/d/e /tmp/ren632/e:",
        )
        self.assertIn(b": failed", line, "two mounts stay two mounts")


if __name__ == "__main__":
    unittest.main()

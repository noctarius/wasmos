"""/boot is read-only and holds only the bootstrap set.

docs/architecture/42-system-volumes-and-search-paths.md, step 3 of the
Migration Plan (#1256). The ESP carries what the firmware and the kernel read
before /wasmos mounts -- the EFI loader, kernel.elf, kernel.cmdline,
initfs.img and startup.nsh -- and the initfs rule mounts it read-only
(ENV{FSTYPE}="fat", ENV{RO}="1"). The rule asks fs-manager for the mount with
`ro=1` in the mount descriptor, and fs-fat, started with `ro=1`, refuses every
request that would change the volume with WASMOS_ERR_FS_READ_ONLY when it
arrives, so no write reaches the device
(docs/architecture/18-filesystem-stack.md, "Read-Only Mounts"). The harness
attaches the ESP as `fat:<esp>` under a snapshot=on overlay, never `fat:rw:`.

The same key reaches any mount fs-manager places, from another rule or from
`mount -o ro`; a type whose backend has no read-only mode is refused
fs.MOUNT_FSTYPE.
"""

import os
import sys
import unittest
from dataclasses import replace

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    command_output_lines,
    default_config,
    requires_package,
)

# The probe whose `create` mode opens a path O_WRONLY|O_CREAT|O_TRUNC with
# libc and prints the packed code's name.
FSC_PROBE = "/examples/probes/fsc_probe.wap"
# What the CLI's utilities print for WASMOS_ERR_FS_READ_ONLY: the first words
# of its description in abi/errors.yaml (wasmos_strerror).
READ_ONLY_TEXT = b"the volume is mounted read-only"
BOOTSTRAP_FILES = (b"kernel.elf", b"kernel.cmdline", b"initfs.img", b"startup.nsh")
RULES = os.path.join("system", "devmgr", "rules", "default.rules")
USER_RULE = 'ENV{MOUNT}="/user", ENV{FSTYPE}="fat"'


class _Session(unittest.TestCase):
    session: QemuSession | None = None

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def _run(self, cmd: str, timeout_s: int = 30) -> bytes:
        assert self.session is not None
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s),
            f"{cmd!r} never returned to the prompt\n--- tail ---\n{self.session.tail()}\n",
        )
        return bytes(self.session.buf[start:])

    def _lines(self, cmd: str, timeout_s: int = 30) -> list[bytes]:
        return command_output_lines(self._run(cmd, timeout_s))

    def _create(self, path: str) -> bytes:
        out = self._run(f"{FSC_PROBE} create {path}", timeout_s=60)
        self.assertIn(b"[fsc] create status=", out, f"the probe did not run\n{out!r}")
        return out


@requires_package("/examples/probes/fsc_probe.wap")
class BootReadOnlyTest(_Session):
    """The shipped configuration: /boot mounted read-only by the initfs rule,
    through fs-manager; setUpClass waits for the mount, which the prompt does
    not."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.session = QemuSession(default_config(), timeout_s=150)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_boot_mount()

    def test_boot_holds_only_the_bootstrap_set(self):
        """`ls /boot` lists the bootstrap files and the EFI directory, and no
        system tree: packages and configuration are on /wasmos."""
        self._run("cd /boot")
        listing = b"\n".join(self._lines("ls")).lower()
        self._run("cd /")
        for name in BOOTSTRAP_FILES:
            self.assertIn(name, listing, f"{name!r} missing from /boot\n{listing!r}")
        self.assertIn(b"efi", listing, f"no EFI directory on /boot\n{listing!r}")
        for name in (b"system", b"apps", b"examples"):
            self.assertNotIn(name, listing, f"/boot still holds {name!r}\n{listing!r}")

    def test_the_driver_reports_the_mount_read_only(self):
        """fs-fat was started with `ro=1` and says so when it registers."""
        assert self.session is not None
        self.assertTrue(
            self.session.expect_from(
                0, b"[fat] mount=/boot is read-only", timeout_s=10
            ),
            f"/boot did not mount read-only\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_a_new_file_on_boot_is_refused(self):
        """An OPEN that creates a file completes fs.READ_ONLY, and no file
        appears."""
        out = self._create("/boot/ro_new.txt")
        self.assertIn(
            b"[fsc] create status=fs.READ_ONLY", out, out.decode(errors="replace")
        )
        self._run("cd /boot")
        listing = b"\n".join(self._lines("ls")).lower()
        self._run("cd /")
        self.assertNotIn(b"ro_new", listing, f"the file was created\n{listing!r}")

    def test_a_bootstrap_file_cannot_be_opened_for_writing(self):
        """An OPEN of kernel.cmdline for writing and truncating completes
        fs.READ_ONLY, and the file still reads back whole."""
        out = self._create("/boot/kernel.cmdline")
        self.assertIn(
            b"[fsc] create status=fs.READ_ONLY", out, out.decode(errors="replace")
        )
        out = self._run("cat /boot/kernel.cmdline")
        self.assertIn(
            b"system.volume=", out, f"kernel.cmdline no longer reads\n{out!r}"
        )

    def test_a_directory_on_boot_is_refused(self):
        """MKDIR completes fs.READ_ONLY: the mkdir utility prints the code's
        description."""
        out = self._run("mkdir /boot/ro_dir")
        self.assertIn(b"mkdir: /boot/ro_dir: " + READ_ONLY_TEXT, out, f"mkdir\n{out!r}")

    def test_a_type_without_a_read_only_mode_is_refused(self):
        """`mount -o ro` carries `ro=1` to fs-manager, which refuses it for
        tmpfs, whose backend has no read-only mode, and places nothing."""
        out = self._run("mount -t tmpfs -o ro /ro_tmp", timeout_s=40)
        self.assertIn(b"mount: mount: fs.MOUNT_FSTYPE", out, f"mount -o ro\n{out!r}")
        out = self._run("mount")
        self.assertNotIn(b"/ro_tmp", out, f"the refused mount was placed\n{out!r}")


def _user_rule_read_only(tree: str) -> None:
    """Rewrites the system tree's /user rule to mount it read-only
    (QemuConfig.volume_prepare)."""
    path = os.path.join(tree, RULES)
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if USER_RULE not in text:
        raise AssertionError(
            f"{RULES} no longer carries the /user rule this test changes"
        )
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(text.replace(USER_RULE, USER_RULE + ', ENV{RO}="1"'))


@requires_package("/examples/probes/fsc_probe.wap")
class FstypeRuleReadOnlyTest(_Session):
    """ENV{RO} on a rule naming ENV{FSTYPE}: device-manager asks fs-manager for
    the mount with `ro=1`, and fs-manager spawns fs-fat with it."""

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cls.session = QemuSession(
            replace(cfg, volume_prepare=_user_rule_read_only), timeout_s=150
        )
        cls.session.start()
        cls.session.require_prompt()
        # /user is a device-manager mount, not a boot unit, so the prompt can
        # come before its backend registers.
        cls.session.expect_from(
            0, b"[fat] fs.backend registered mount=/user", timeout_s=60
        )

    def test_the_mount_is_read_only(self):
        """A create on /user completes fs.READ_ONLY, and its files still
        read."""
        assert self.session is not None
        self.assertIn(
            b"[fat] mount=/user is read-only",
            bytes(self.session.buf),
            f"/user did not mount read-only\n--- tail ---\n{self.session.tail()}\n",
        )
        out = self._create("/user/ro_new.txt")
        self.assertIn(
            b"[fsc] create status=fs.READ_ONLY", out, out.decode(errors="replace")
        )
        out = self._run("cat /user/smoke.txt")
        self.assertIn(b"WASMOS-WRITE-SMOKE", out, f"/user no longer reads\n{out!r}")


if __name__ == "__main__":
    unittest.main()

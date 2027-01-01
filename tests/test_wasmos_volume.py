"""The system volume: wasmos.img mounts at /wasmos, serves the staged tree, and
the system runs from it.

docs/architecture/42-system-volumes-and-search-paths.md, steps 1 and 2 of the
Migration Plan. The build stages wasmos/ beside esp/ with the system packages
and configuration under the ESP's relative paths, formats it into wasmos.img
with a fixed uuid and writes that uuid into kernel.cmdline as
`system.volume=`. device-manager marks the volume carrying it (ATTR{system})
and the initfs rule mounts it at /wasmos with fs-wfs from the initfs. The
harness attaches the image over virtio-blk at SYSTEM_VIRTIO_BLK_ADDR on every
architecture.

Kernel init waits for /wasmos and spawns sysinit from it; the ESP holds only
the bootstrap set (step 3, tests/test_boot_read_only.py). What this proves is
the mount, its content -- the system packages are on the volume, readable
through fs-wfs, under the paths the build staged -- and that a boot whose
/wasmos never mounts panics as init_no_system_mount, naming the uuid it
looked for.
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
    SYSTEM_VIRTIO_BLK_ADDR,
    QemuSession,
    command_output_lines,
    default_config,
    skip_unless_built,
    system_tree_dir,
    system_volume_uuid,
)

# The virtio-blk unit of the system disk: (slot << 3) | function.
SYSTEM_UNIT = int(SYSTEM_VIRTIO_BLK_ADDR.split(".")[0], 16) << 3
# Packages every configuration stages under system/services: the vt and sysinit
# are what init and the console cannot boot without.
SERVICES = (b"vt.wap", b"sysinit.wap")


class WasmosVolumeTest(unittest.TestCase):
    """The system volume mounts at /wasmos and lists the staged packages."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        skip_unless_built(cfg.system_image, reason="the system volume image")
        cls.session = QemuSession(cfg, timeout_s=150)
        cls.session.start()
        cls.session.require_prompt()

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

    def test_the_system_volume_is_selected_by_the_command_line_uuid(self):
        """The /wasmos rule matched the volume on the system disk: the one
        whose uuid `system.volume=` names, not merely the first WFS volume."""
        assert self.session is not None
        needle = (
            f"volume rule queued mount=/wasmos id=volume:block:virtio-blk:{SYSTEM_UNIT} "
        ).encode()
        self.assertIn(
            needle,
            bytes(self.session.buf),
            f"/wasmos was not selected on the system disk (unit {SYSTEM_UNIT})\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_the_system_services_are_on_the_volume(self):
        """`ls /wasmos/system/services` lists the staged packages: the tree
        mkfs_wfs populated the image from, read through fs-wfs."""
        self._run("cd /wasmos/system/services")
        listing = self._run("ls")
        self._run("cd /")
        for name in SERVICES:
            self.assertIn(
                name,
                listing,
                f"{name!r} missing from /wasmos/system/services\n{listing!r}",
            )

    def _output(self, cmd: str) -> list[bytes]:
        """The lines `cmd` printed, as a terminal shows them, without the
        `[tag] ...` log lines services and the runtime write to the same
        console (command_output_lines)."""
        return command_output_lines(self._run(cmd))

    def test_configuration_reads_back_from_the_volume(self):
        """A configuration file holds on /wasmos what the build staged: the net
        interfaces file generated from Kconfig, read through fs-wfs and
        compared with the staged tree's copy line by line, whitespace at the
        ends of a line aside (the console renders it)."""
        system = self._output("cat /wasmos/system/net/interfaces")
        with open(
            os.path.join(system_tree_dir(), "system", "net", "interfaces"), "rb"
        ) as f:
            staged = [line.strip() for line in f.read().splitlines() if line.strip()]
        self.assertTrue(
            any(b"Generated from Kconfig" in line for line in system),
            f"/wasmos copy unreadable\n{system!r}",
        )
        self.assertEqual(
            [line.strip() for line in system if line.strip()],
            staged,
            "/wasmos/system/net/interfaces differs from the staged file",
        )


class SystemVolumeMissingTest(unittest.TestCase):
    """A boot without the system disk panics init_no_system_mount once init's
    bounded wait for /wasmos ends (INIT_SYSTEM_MOUNT_TIMEOUT_MS, 60 s), and the
    log names the uuid `system.volume=` gave, so a volume that never appeared
    reads differently from a mount fs-manager refused. There is no rescue shell
    (doc 42, Decision 9)."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cls.uuid = system_volume_uuid(cfg.esp_dir)
        # A path that does not exist: the harness attaches no system disk.
        cfg.system_image = os.path.join(cfg.esp_dir, "no-such-wasmos.img")
        cls.session = QemuSession(cfg, timeout_s=240, echo=False, panic_is_fatal=False)
        cls.session.start()
        cls.session.expect(b"init_no_system_mount", timeout_s=200)

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def test_the_boot_panics_naming_the_missing_volume(self) -> None:
        assert self.session is not None
        buf = bytes(self.session.buf)
        self.assertIn(
            b"KERNEL PANIC", buf, f"no panic\n--- tail ---\n{self.session.tail()}\n"
        )
        self.assertIn(
            b"init_no_system_mount",
            buf,
            f"the panic does not name the missing system mount\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertIn(
            b"[init] looked for the volume system.volume=" + self.uuid.encode(),
            buf,
            f"the log does not name the uuid it looked for\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertNotIn(
            b"spawning sysinit", buf, "sysinit was spawned without /wasmos"
        )


if __name__ == "__main__":
    unittest.main()

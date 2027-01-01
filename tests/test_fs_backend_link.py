"""fs-manager reaches every filesystem backend over completion channels.

docs/architecture/33-completion-ports.md, "The backend link": fs-manager opens
a control, an ipc and a data channel to each backend at its first sighting,
asks BACKEND_INFO on control, makes the mount point and only then publishes
the mount, so a listing of the parent answered after MOUNT shows it. A
backend that ends takes its channels with it, and its successor is a new
endpoint, opened again. An unmount quiesces the backend after its last
request has ended.
"""

import os
import re
import sys
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config

PROBE_MOUNT = "/lnkmnt"
UNIT = f"fs_tmpfs@{PROBE_MOUNT}"
# One `svc list` row: UNIT, STATE, PID, RESTARTS, then LAST.
LIST_ROW = re.compile(r"^\S+ +[a-z]+ +[0-9]+ +[0-9]+ +\S")
# What fs-manager logs when a backend's channels did not come up.
LINK_FAILURES = (
    b"channel open failed",
    b"channel open refused",
    b"has not accepted its channels",
    b"did not answer BACKEND_INFO",
)


class FsBackendLinkTest(unittest.TestCase):
    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=180)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_boot_mount()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def _run(self, cmd: str, timeout_s: int = 30) -> str:
        assert self.session is not None
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s),
            f"{cmd!r} never returned to the prompt\n--- tail ---\n{self.session.tail()}\n",
        )
        return self.session.buf[start:].decode("utf-8", errors="replace")

    def _units(self) -> dict:
        return {
            line.split()[0]: line.split()[1:]
            for line in self._run("svc list").splitlines()
            if LIST_ROW.match(line)
        }

    def _ls(self, path: str) -> str:
        # `ls` is a shell built-in listing the working directory.
        self._run(f"cd {path}")
        listing = self._run("ls")
        self._run("cd /")
        return listing

    def _no_link_failures(self) -> None:
        assert self.session is not None
        for needle in LINK_FAILURES:
            self.assertNotIn(
                needle,
                bytes(self.session.buf),
                f"fs-manager reported {needle!r}\n--- tail ---\n{self.session.tail()}\n",
            )

    def test_1_every_boot_backend_is_reached_by_channel(self):
        # The boot reached the prompt, which needs modules read through
        # fs-manager from the boot backends, and none of their links failed.
        out = self._run("mount")
        for mount in ("/boot", "/home/user"):
            self.assertIn(mount, out, f"{mount} is not mounted:\n{out}")
        self._no_link_failures()

    def test_2_a_listing_after_mount_shows_the_mount_point(self):
        out = self._run(f"mount -t tmpfs {PROBE_MOUNT}", timeout_s=40)
        self.assertIn("mount: mounted", out, out)
        listing = self._ls("/")
        self.assertIn(
            PROBE_MOUNT.lstrip("/"),
            listing,
            f"the mount point is missing from the listing answered after MOUNT:\n{listing}",
        )
        self._run(f"mkdir {PROBE_MOUNT}/d1")
        self.assertIn("d1", self._ls(PROBE_MOUNT), "the new mount does not serve")

    def test_3_a_killed_backend_is_opened_again_at_its_new_endpoint(self):
        units = self._units()
        self.assertIn(UNIT, units, f"{UNIT} is not a unit: {sorted(units)}")
        before = units[UNIT]
        manager = units["fs-manager"]
        out = self._run(f"svc kill {UNIT}")
        self.assertIn(f"svc: killing {UNIT}", out)
        deadline = time.time() + 30
        served = ""
        while time.time() < deadline:
            row = self._units().get(UNIT, [])
            if row and row[0] in ("running", "stable") and row[1] != before[1]:
                self._run(f"mkdir {PROBE_MOUNT}/d2")
                served = self._ls(PROBE_MOUNT)
                if "d2" in served:
                    break
            time.sleep(0.5)
        self.assertIn("d2", served, "the successor's mount does not serve")
        self.assertEqual(
            self._units()["fs-manager"][1], manager[1], "fs-manager restarted"
        )
        self._no_link_failures()

    def test_4_an_unmount_quiesces_the_backend(self):
        out = self._run(f"umount {PROBE_MOUNT}", timeout_s=40)
        self.assertIn(f"umount: {PROBE_MOUNT} unmounted", out, out)
        assert self.session is not None
        self.assertNotIn(
            b"unmount: backend did not quiesce",
            bytes(self.session.buf),
            "the quiesce was not answered",
        )
        self.assertNotIn(UNIT, self._units(), "the unmount left the unit behind")


if __name__ == "__main__":
    unittest.main()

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


@requires_package("/examples/probes/fs_open_smoke.wap")
class FsOpenSmokeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _cmd_expect(self, cmd: str, needles: list[bytes], timeout_s: int = 20) -> None:
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        for needle in needles:
            ok = self.session.expect_from(start, needle, timeout_s=timeout_s)
            if not ok:
                self.fail(
                    f"Expected output not found for '{cmd}': {needle!r}\n--- tail ---\n{self.session.tail()}\n"
                )
        ok = self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s)
        if not ok:
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )

    def test_exec_fs_open_smoke(self):
        """fs_open_smoke reads /user/large.txt (userfs/large.txt) across
        several clusters: /user is the writable FAT volume of user.img, and the
        FAT coverage /boot gave before it was read-only
        (docs/architecture/42-system-volumes-and-search-paths.md)."""
        self._cmd_expect("cd /", [b"/ wamos>"])
        self._cmd_expect("fs_open_smoke", [b"fs-open-smoke: ok"], timeout_s=30)

    def test_cat_a_fat_file_by_absolute_path(self):
        """`cat` a file on the FAT /user volume, named absolutely.

        The absolute form is the one that does not depend on a spawned utility
        inheriting anything, so it isolates the read path from the working
        directory question below.
        """
        self._cmd_expect("cd /", [b"/ wamos>"])
        self._cmd_expect("cat /user/smoke.txt", [b"WASMOS-WRITE-SMOKE"], timeout_s=30)

    def test_cat_a_fat_file_by_relative_name(self):
        """`cat` the same file from inside /user, named relatively.

        This is the case that decides whether a spawned utility resolves against
        the directory its spawner stood in. `cat` is a separate process, so the
        name it is given has to be resolved against a working directory it did
        not set itself.
        """
        self._cmd_expect("cd /user", [b"/user wamos>"])
        self._cmd_expect("cat smoke.txt", [b"WASMOS-WRITE-SMOKE"], timeout_s=30)
        self._cmd_expect("cd /", [b"/ wamos>"])


if __name__ == "__main__":
    unittest.main()

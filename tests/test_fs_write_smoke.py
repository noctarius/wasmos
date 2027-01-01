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


@requires_package("/examples/probes/fs_write_smoke.wap")
class FsWriteSmokeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            try:
                cls.session.send("halt")
            except BrokenPipeError:
                pass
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

    def test_exec_fs_write_smoke(self):
        """fs_write_smoke rewrites /user/smoke.txt (userfs/smoke.txt) and
        creates, grows, truncates and removes files beside it: /user is the
        writable FAT volume of user.img, attached under a snapshot=on overlay,
        and /boot is read-only
        (docs/architecture/42-system-volumes-and-search-paths.md)."""
        self._cmd_expect("cat /user/smoke.txt", [b"WASMOS-WRITE-SMOKE"], timeout_s=30)
        self._cmd_expect("cd /", [b"/ wamos>"])
        self._cmd_expect("fs_write_smoke", [b"fs-write-smoke: ok"], timeout_s=60)


if __name__ == "__main__":
    unittest.main()

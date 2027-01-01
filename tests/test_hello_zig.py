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


class HelloZigTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_boot_mount()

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

    def test_exec_hello_zig(self):
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "hello_zig",
            [
                b"Hello from Zig on WASMOS!",
                b"startup.nsh readable: true",
                b"long filename write: true",
                b"long filename unlink: true",
            ],
        )

    def test_arguments_reach_the_guest_whole(self):
        """Regression: #537 -- the argument text was split at every space in the
        guest, so a quoted argument arrived in pieces."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "hello_zig alpha 'two words'",
            [b"arg: alpha", b"arg: two words"],
        )


if __name__ == "__main__":
    unittest.main()

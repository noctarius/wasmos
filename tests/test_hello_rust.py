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


class HelloRustTest(unittest.TestCase):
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

    def test_exec_hello_rust(self):
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "hello_rust",
            [
                b"Hello from Rust on WASMOS!",
                b"startup: pm=true argc=0",
                b"startup.nsh readable: true",
                b"long filename write: true",
                b"long filename unlink: true",
            ],
        )

    def test_startup_contract_reaches_the_guest(self):
        """The Rust port reads its startup values from the spawn-info buffer.

        It used to return the four wasmos_main entry-arg registers, which PM
        fills with zeros (pm_apply_entry_bindings), so `pm=` proves the guest can
        reach its process manager at all and the `arg:` lines prove the argv blob
        is parsed. Both are spawn-info fields; neither is reachable through the
        entry registers."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "hello_rust alpha 'two words' beta",
            [
                # Regression: #537 -- the argument text was split at every
                # space in the guest, so a quoted argument arrived in pieces.
                b"startup: pm=true argc=3",
                b"arg: alpha",
                b"arg: two words",
                b"arg: beta",
            ],
        )


if __name__ == "__main__":
    unittest.main()

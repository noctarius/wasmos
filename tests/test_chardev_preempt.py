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


class ChardevPreemptTest(unittest.TestCase):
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

    def test_exec_chardev_preempt(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect(
            "chardev_preempt",
            [
                b"chardev-preempt: ok",
            ],
        )

    def test_exec_chardev_client(self):
        """The tutorial client prints nothing: its exit status is its whole
        result, 0 when both exchanges were answered as the protocol says."""
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("chardevc", [])
        self._cmd_expect("echo chardevc status=${?}.", [b"chardevc status=0."])


if __name__ == "__main__":
    unittest.main()

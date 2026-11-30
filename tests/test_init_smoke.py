import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_option


@requires_option("WASMOS_BOOT_SELFTESTS")
class InitSmokeTests(unittest.TestCase):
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

    def _cmd_expect(self, cmd: str, needle: bytes, timeout_s: int = 10) -> None:
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        ok = self.session.expect_from(start, needle, timeout_s=timeout_s)
        if not ok:
            self.fail(
                f"Expected output not found for '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        ok = self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s)
        if not ok:
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )

    def test_init_smoke_runs(self):
        self._cmd_expect("init_smoke", b"init-smoke: init done")

    def test_sysinit_starts_configured_targets(self):
        # vt, gfx-compositor and cli are all started by sysinit.rc; their
        # presence in ps proves the full sysinit script completed.
        start = self.session.send_command("ps", timeout_s=10)
        for needle in (b"vt", b"gfx-compositor", b"cli"):
            ok = self.session.expect_from(start, needle, timeout_s=10)
            if not ok:
                self.fail(
                    f"Expected '{needle.decode()}' in ps output.\n--- tail ---\n{self.session.tail()}\n"
                )
        ok = self.session.expect_from(start, b"wamos> ", timeout_s=10)
        if not ok:
            self.fail(
                f"Prompt not found after ps.\n--- tail ---\n{self.session.tail()}\n"
            )


if __name__ == "__main__":
    unittest.main()

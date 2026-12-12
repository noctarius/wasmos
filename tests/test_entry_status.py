"""A module whose entry export returns ends with what it returned.

Regression: #556 -- the process manager set exit status 0 whenever a module's
entry export returned, whatever it returned. A driver whose `initialize()`
failed (its service registration refused, say) therefore exited 0, which
device-manager reads as "declined the device" and retires the device without
a retry: the pl011 serial console never came up on that boot (#554), and the
cause was invisible because the failure itself was never reported.

The entry_status fixture (examples/c/entry_status) is an app the shell waits
for, whose `initialize` entry returns WASMOS_ERR_DRIVER_DEVICE_INIT at once;
the shell's $? is the exit status the process manager reports.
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

from qemu_test_framework import QemuSession, default_config

# WASMOS_ERR_MAKE(WASMOS_ERR_DOMAIN_DRIVER = 7, DEVICE_INIT = 4), abi/errors.yaml.
DEVICE_INIT = -((7 << 16) | 4)


class EntryStatusTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=200, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_a_returned_failure_is_the_exit_status(self):
        start = self.session.send_command("entry_status", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"entry_status did not finish\n--- tail ---\n{self.session.tail()}",
        )
        start = self.session.send_command("echo status=${?}", timeout_s=30)
        expected = f"status={DEVICE_INIT}".encode()
        self.assertTrue(
            self.session.expect_from(start, expected, timeout_s=30),
            f"$? is not {DEVICE_INIT}\n--- tail ---\n{self.session.tail()}",
        )


if __name__ == "__main__":
    unittest.main()

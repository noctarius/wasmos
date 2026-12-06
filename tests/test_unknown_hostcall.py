"""A package importing a host call the kernel does not provide is refused.

The kernel compares a package's function imports with what the runtime that
would run it links (wasm3 or WARP), at spawn admission next to the signature
check, so the refusal comes before a process exists: the spawner is answered
with proc_spawn.UNKNOWN_HOSTCALL, the kernel logs the import by name, and the
guest's own code never runs.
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

REFUSED = (
    "[wasmos-app] refused, imports a host call this kernel does not provide "
    "(wasmos.no_such_hostcall): unknown-hostcall"
)
CLI_REASON = b"imports a host call this kernel does not provide"
STARTED = b"[test] unknown-hostcall started"


class UnknownHostcallTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.session = QemuSession(default_config(), timeout_s=180, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    # Regression: 2026-12-06-unknown-hostcall-starts -- a package importing a
    # host call the kernel does not provide was admitted and started: both
    # runtimes leave such an import unlinked (WARP: "Linking failed for: wasmos
    # no_such_hostcall. Calling this function will lead to a trap."), the guest
    # ran until it reached the call, trapped ("Called function not linked"), and
    # the spawner saw only a process that died with a bare -1.
    def test_a_package_importing_an_unknown_hostcall_is_refused(self) -> None:
        assert self.session is not None
        start = self.session.send_command("spawn /boot/apps/badimprt", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, CLI_REASON, timeout_s=30),
            "the spawner was not told the package imports an unknown host call"
            f"\n--- tail ---\n{self.session.tail()}",
        )
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"no prompt after the refused spawn\n--- tail ---\n{self.session.tail()}",
        )
        self.assertNotIn(STARTED, bytes(self.session.buf[start:]))
        log = self.session.syslog_tail(1 << 20)
        self.assertIn(
            REFUSED,
            log,
            f"the refusal was not logged\n--- kernel log ---\n{log[-4096:]}",
        )


if __name__ == "__main__":
    unittest.main()

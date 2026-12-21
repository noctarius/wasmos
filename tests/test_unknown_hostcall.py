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

from qemu_test_framework import QemuSession, build_config_enabled, default_config

REFUSED = (
    "[wasmos-app] refused, imports a host call this kernel does not provide "
    "(wasmos.no_such_hostcall): unknown-hostcall"
)
REFUSED_PREFIX = (
    "[wasmos-app] refused, imports a host call this kernel does not provide "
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
        start = self.session.send_command("spawn /boot/examples/badimprt", timeout_s=30)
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

    def _assert_refused(self, path: str, import_name: str, package: str) -> None:
        assert self.session is not None
        start = self.session.send_command(f"spawn {path}", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, CLI_REASON, timeout_s=30),
            f"{path} was not refused\n--- tail ---\n{self.session.tail()}",
        )
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"no prompt after the refused spawn\n--- tail ---\n{self.session.tail()}",
        )
        log = self.session.syslog_tail(1 << 20)
        self.assertIn(
            f"{REFUSED_PREFIX}({import_name}): {package}",
            log,
            f"the refusal did not name {import_name}\n--- kernel log ---\n{log[-4096:]}",
        )

    # Regression: 2026-12-06-warp-builtin-imports-refused (Copilot review, #130)
    # -- WARP links its own "builtin" module before consulting any symbol table,
    # so a check that knew only the host-call table refused packages WARP runs.
    def test_a_builtin_warp_provides_is_admitted_on_warp_only(self) -> None:
        assert self.session is not None
        if build_config_enabled("WASMOS_WASM_RUNTIME_WARP"):
            start = self.session.send_command(
                "spawn /boot/examples/bltinok", timeout_s=30
            )
            self.assertTrue(
                self.session.expect_from(
                    start, b"[test] builtin-ok linked=", timeout_s=30
                ),
                f"WARP refused or did not run a package importing one of its builtins"
                f"\n--- tail ---\n{self.session.tail()}",
            )
        else:
            self._assert_refused(
                "/boot/examples/bltinok", "builtin.isFunctionLinked", "builtin-ok"
            )

    def test_a_builtin_no_runtime_provides_is_refused(self) -> None:
        assert self.session is not None
        self._assert_refused(
            "/boot/examples/bltinbad", "builtin.no_such_builtin", "builtin-bad"
        )
        self.assertNotIn(b"[test] builtin-bad started", bytes(self.session.buf))


if __name__ == "__main__":
    unittest.main()

"""A spawn that waits for its child's READY names why it got none.

Regression: #985 -- the process manager answered a spawn waiting for READY
(pm_poll_sync_spawn) with a bare -1 in PROC_IPC_ERROR's arg1 when the child
missed the deadline, and a bare -2 when the child died first. Neither is a
packed code from abi/errors.yaml, so no spawner could decode either: the kernel
self-test printed `err=00000000ffffffff (UNKNOWN)`. The answers are
WASMOS_ERR_PROC_SPAWN_READY_TIMEOUT and WASMOS_ERR_PROC_SPAWN_DIED_BEFORE_READY.

The spawner observed is sysinit's `start`, which sends PROC_IPC_SPAWN_PATH_SYNC
with a SYSINIT_START_TIMEOUT_MS (30 s) deadline and logs a failed start as
"[sysinit] start failed for <path>: <reason>", the reason being its name for
the code in the reply, or nothing for a code it cannot name. Each boot runs an
ESP whose sysinit.rc ends in one `start` that fails, last because a failed
start ends the script:

- examples/entry_status, an app whose entry returns at once: an app counts as
  ready at its first receive, and it never receives, so it dies first;
- examples/ready_never, a service that never sends PROC_IPC_NOTIFY_READY, so
  the 30 s deadline passes.
"""

import os
import re
import shutil
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package

SYSINIT_RC = os.path.join("system", "sysinit.rc")
FAILED = re.compile(rb"\[sysinit\] start failed for (\S+?)(?:: ([^\r\n]*))?\r?\n")
# The reasons sysinit_spawn_error_reason (src/services/sysinit/init.c) gives
# the two codes.
DIED_REASON = b"it ended before reporting ready"
TIMEOUT_REASON = b"it did not report ready in time"


class _StartFailure:
    """Boots an ESP whose sysinit.rc ends in `start <PATH>` and reads the line
    sysinit logs when that start fails."""

    PATH = ""
    # From the end of boot, which the start follows: the 30 s deadline plus
    # margin for a slow emulator.
    WAIT_S = 240

    session: QemuSession | None = None
    tmpdir: str | None = None
    match: re.Match | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cls.tmpdir = tempfile.mkdtemp(prefix="wasmos-start-fail-")
        esp = os.path.join(cls.tmpdir, "esp")
        # A private copy: the real ESP is shared with every other target.
        shutil.copytree(cfg.esp_dir, esp)
        with open(os.path.join(esp, SYSINIT_RC), "a", encoding="utf-8") as handle:
            handle.write(f"\nstart {cls.PATH}\n")
        cfg.esp_dir = esp
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        # No require_prompt: the failed start ends sysinit's script before it
        # announces the boot set, so the supervisor reports no boot milestone.
        if cls.session.expect(FAILED, timeout_s=cls.WAIT_S):
            cls.match = FAILED.search(bytes(cls.session.buf))

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.close()
        if cls.tmpdir:
            shutil.rmtree(cls.tmpdir, ignore_errors=True)

    def _assert_reason(self, reason: bytes) -> None:
        tail = f"\n--- tail ---\n{self.session.tail(4096)}" if self.session else ""
        self.assertIsNotNone(self.match, f"sysinit logged no failed start{tail}")
        self.assertEqual(
            self.match.group(1), self.PATH.encode(), f"another start failed{tail}"
        )
        self.assertEqual(
            self.match.group(2),
            reason,
            "the process manager's answer is not the code sysinit names this way"
            f" (no reason: a code it cannot decode){tail}",
        )


@requires_package("examples/entry_status.wap")
class DiedBeforeReadyTest(_StartFailure, unittest.TestCase):
    PATH = "/boot/examples/entry_status.wap"

    def test_a_child_dead_before_ready_is_named(self) -> None:
        self._assert_reason(DIED_REASON)


@requires_package("examples/ready_never.wap")
class ReadyTimeoutTest(_StartFailure, unittest.TestCase):
    PATH = "/boot/examples/ready_never.wap"

    def test_a_missed_ready_deadline_is_named(self) -> None:
        self._assert_reason(TIMEOUT_REASON)


if __name__ == "__main__":
    unittest.main()

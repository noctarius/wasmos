"""A spawn answered at its child's READY says truthfully how the wait ended.

Regression: #985 -- the process manager answered a spawn waiting for READY
(pm_poll_sync_spawn) with a bare -1 in PROC_IPC_ERROR's arg1 when the child
missed the deadline, and a bare -2 when the child died first. Neither is a
packed code from abi/errors.yaml, so no spawner could decode either: the kernel
self-test printed `err=00000000ffffffff (UNKNOWN)`. The answers are
WASMOS_ERR_PROC_SPAWN_READY_TIMEOUT and WASMOS_ERR_PROC_SPAWN_DIED_BEFORE_READY,
each with the child's pid in arg2 (abi/opcodes.yaml, doc 09 "Spawn Variants").

Two spawners are observed.

sysinit's `start` sends PROC_IPC_SPAWN_PATH_SYNC with a
SYSINIT_START_TIMEOUT_MS (30 s) deadline and logs a failed start as
"[sysinit] start failed for <path>: <reason>", the reason being its name for
the code in the reply, or nothing for a code it cannot name. Each of two boots
runs a system volume whose sysinit.rc ends in one `start` that fails, last
because a failed start ends the script:

- examples/entry_status, an app whose entry returns at once: an app counts as
  ready at its first receive, and it never receives, so it dies first;
- examples/ready_never, a service that never sends PROC_IPC_NOTIFY_READY, so
  the 30 s deadline passes.

examples/spawn_reply_probe, run from the shell, prints the reply's words:

- the timeout carries the pid of the child, which runs on (`ps` lists it);
- the child-died answer carries the pid of the child;
- examples/ready_then_exit latches READY through the proc_notify_ready host
  call, which only pm_poll_sync_spawn sees, and ends at once: it was ready, so
  the answer is READY, not DIED_BEFORE_READY;
- examples/svc_exit sends PROC_IPC_NOTIFY_READY, which pm_handle_notify_ready
  answers: a ready-gated PROC_IPC_SPAWN_PATH reply carries the package's
  app_flags (WASMOS_APP_FLAG_SERVICE) as the poll's does.
"""

import os
import re
import shutil
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    default_config,
    examples_tree_dir,
    requires_package,
)

SYSINIT_RC = os.path.join("system", "sysinit.rc")
FAILED = re.compile(rb"\[sysinit\] start failed for (\S+?)(?:: ([^\r\n]*))?\r?\n")
# The reasons sysinit_spawn_error_reason (src/services/sysinit/init.c) gives
# the two codes.
DIED_REASON = b"it ended before reporting ready"
TIMEOUT_REASON = b"it did not report ready in time"

# spawn_reply_probe's lines.
REPLY = re.compile(
    rb"\[spawn-reply\] (?:resp pid (-?\d+) flags (\d+)"
    rb"|error (\S+) op 0x([0-9a-f]+) pid (-?\d+)|other type 0x[0-9a-f]+)\r?\n"
)
# A `ps` table row: pid, ppid, state, ... name (tests/test_ps_lists_every_process.py).
PS_ROW = re.compile(
    rb"(?m)^\s*(\d+)\s+(\d+)\s+(?:ready|run|blk|zmb|unk)\s.*\s(\S+)\r?$"
)
PROC_IPC_SPAWN_SYNC = 0x20B  # abi/opcodes.yaml
WASMOS_APP_FLAG_SERVICE = 1 << 1  # src/drivers/include/wasmos_wap_format.h


class _StartFailure:
    """Boots a system volume whose sysinit.rc ends in `start <PATH>` and reads
    the line sysinit logs when that start fails. PATH is a copy of the probe
    PROBE names (under /examples) on that system volume: sysinit runs the
    script at boot, when /examples may not be mounted yet (doc 42)."""

    PROBE = ""
    PATH = ""
    # From the end of boot, which the start follows: the 30 s deadline plus
    # margin for a slow emulator.
    WAIT_S = 240

    session: QemuSession | None = None
    match: re.Match | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()

        def append_start(tree: str) -> None:
            probe = os.path.join(tree, cls.PATH.removeprefix("/wasmos/"))
            os.makedirs(os.path.dirname(probe), exist_ok=True)
            shutil.copyfile(
                os.path.join(
                    examples_tree_dir(cfg), cls.PROBE.removeprefix("/examples/")
                ),
                probe,
            )
            with open(os.path.join(tree, SYSINIT_RC), "a", encoding="utf-8") as rc:
                rc.write(f"\nstart {cls.PATH}\n")

        # A private system volume: the shared image is booted by every other
        # target, and sysinit reads its script from /wasmos.
        cfg.volume_prepare = append_start
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.addClassCleanup(cls.session.close)
        cls.session.start()
        # No require_prompt: the failed start ends sysinit's script before it
        # announces the boot set, so the supervisor reports no boot milestone.
        if cls.session.expect(FAILED, timeout_s=cls.WAIT_S):
            cls.match = FAILED.search(bytes(cls.session.buf))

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


@requires_package("/examples/probes/entry_status.wap")
class DiedBeforeReadyTest(_StartFailure, unittest.TestCase):
    PROBE = "/examples/probes/entry_status.wap"
    PATH = "/wasmos/test/entry_status.wap"

    def test_a_child_dead_before_ready_is_named(self) -> None:
        self._assert_reason(DIED_REASON)


@requires_package("/examples/probes/ready_never.wap")
class ReadyTimeoutTest(_StartFailure, unittest.TestCase):
    PROBE = "/examples/probes/ready_never.wap"
    PATH = "/wasmos/test/ready_never.wap"

    def test_a_missed_ready_deadline_is_named(self) -> None:
        self._assert_reason(TIMEOUT_REASON)


@requires_package(
    "/examples/probes/spawn_reply_probe.wap",
    "/examples/probes/ready_never.wap",
    "/examples/probes/ready_then_exit.wap",
    "/examples/probes/entry_status.wap",
    "/examples/probes/svc_exit.wap",
)
class ReplyWordsTest(unittest.TestCase):
    """The reply's words, as spawn_reply_probe prints them."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.session = QemuSession(default_config(), timeout_s=200, echo=True)
        cls.addClassCleanup(cls.session.close)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)

    def _reply(self, args: str) -> re.Match:
        start = self.session.send_command(f"spawn_reply_probe {args}", timeout_s=30)
        found = self.session.expect_from(start, REPLY, timeout_s=60)
        out = bytes(self.session.buf[start:])
        match = REPLY.search(out) if found else None
        self.assertIsNotNone(
            match, f"no reply printed for {args}\n--- tail ---\n{self.session.tail()}"
        )
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"the probe did not end\n--- tail ---\n{self.session.tail()}",
        )
        return match

    def _assert_error(self, match: re.Match, name: bytes) -> int:
        self.assertEqual(match.group(3), name, f"the reply: {match.group(0)!r}")
        self.assertEqual(int(match.group(4), 16), PROC_IPC_SPAWN_SYNC)
        pid = int(match.group(5))
        self.assertGreater(pid, 0, f"the reply names no child: {match.group(0)!r}")
        return pid

    def test_a_timeout_names_the_child_that_runs_on(self) -> None:
        match = self._reply("--sync 300 /examples/probes/ready_never.wap")
        pid = self._assert_error(match, b"proc_spawn.READY_TIMEOUT")
        start = self.session.send_command("ps", timeout_s=30)
        self.session.expect_from(start, b"wamos> ", timeout_s=30)
        rows = {
            int(row.group(1)): row.group(3)
            for row in PS_ROW.finditer(bytes(self.session.buf[start:]))
        }
        self.assertEqual(
            rows.get(pid),
            b"ready_never",
            f"pid {pid} is not the child left running\n{self.session.tail()}",
        )

    def test_a_child_dead_before_ready_is_named_with_its_pid(self) -> None:
        match = self._reply("--sync 10000 /examples/probes/entry_status.wap")
        self._assert_error(match, b"proc_spawn.DIED_BEFORE_READY")

    def test_a_child_ready_before_it_ended_is_answered_ready(self) -> None:
        match = self._reply("--sync 10000 /examples/probes/ready_then_exit.wap")
        self.assertIsNotNone(match.group(1), f"not answered READY: {match.group(0)!r}")
        self.assertGreater(int(match.group(1)), 0)

    def test_a_ready_notification_answer_carries_the_app_flags(self) -> None:
        match = self._reply("/examples/probes/svc_exit.wap")
        self.assertIsNotNone(match.group(1), f"not answered READY: {match.group(0)!r}")
        self.assertEqual(
            int(match.group(2)) & WASMOS_APP_FLAG_SERVICE,
            WASMOS_APP_FLAG_SERVICE,
            f"the app flags: {match.group(0)!r}",
        )


if __name__ == "__main__":
    unittest.main()

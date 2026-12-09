"""fs-fat takes part in the orderly shutdown: a halt commits every FAT volume.

fs-fat declares WASMOS_SVC_FLAG_WANTS_SHUTDOWN, so the process manager's
sequence reaches every FAT backend before power is cut. Each one drains the
requests it has already accepted and then flushes its device's write cache
(BLOCK_IPC_FLUSH_REQ), answering SHUTDOWN_DONE once that flush has been
answered. `[fat] flushed mount=<path>` is the line a backend prints when the
device confirmed the flush; `flush failed` names a refusal.

Every mount that registered this boot is checked, not a fixed list: /boot and
/user on x86_64 and aarch64 alike, where /user is a GPT partition, so its flush
travels through the partition manager.

Regression: #442 -- the partition manager dropped BLOCK_IPC_FLUSH_REQ without a
reply, so a flush of a partition-backed volume was never answered. fs-fat on
/user then never answered its quiesce: the halt waited out the participant's
whole deadline and powered off with that volume's cache uncommitted, and an
unmount of it waited out fs-manager's quiesce window and killed the backend.
A WFS volume on a partition would hang on its first journal barrier the same
way.

Durability itself is not asserted: every suite boots the disks behind a
copy-on-write overlay, which honours a flush instantly. What is asserted is the
sequence -- each backend reached, each flush answered, and the power-off coming
from the completed sequence rather than from its stall fallback.
"""

import os
import re
import sys
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config

REGISTERED = re.compile(rb"\[fat\] fs\.backend registered mount=(\S+)")
# The partition-backed mount, whose flush crosses the partition manager.
PARTITION_MOUNT = b"/user"


def _expect_either(
    session: QemuSession, mark: int, needle: str, timeout_s: int
) -> bool:
    """True once `needle` is on the console after `mark` or in the kernel log.

    The console is drained by the vt, which may stop forwarding while the system
    goes down, so a line printed late in the sequence is looked for on the
    kernel-log port as well."""
    deadline = time.monotonic() + timeout_s
    while True:
        if session.expect_from(mark, needle.encode(), timeout_s=1):
            return True
        if needle in session.syslog_tail(1 << 20):
            return True
        if time.monotonic() >= deadline:
            return False


class FatShutdownTest(unittest.TestCase):
    def test_a_halt_flushes_every_fat_volume(self):
        session = QemuSession(default_config(), timeout_s=150, echo=False)
        try:
            session.start()
            session.require_prompt()
            # /user is a device-manager mount, not a boot unit, so the prompt can
            # come before its backend registers.
            self.assertTrue(
                session.expect_from(
                    0,
                    b"[fat] fs.backend registered mount=" + PARTITION_MOUNT,
                    timeout_s=60,
                ),
                f"the {PARTITION_MOUNT.decode()} FAT backend never registered\n"
                f"--- tail ---\n{session.tail(4096)}\n",
            )
            mounts = sorted(set(REGISTERED.findall(bytes(session.buf))))

            mark = session.mark()
            session.send("halt")
            self.assertTrue(
                session.expect_from(mark, b"[pm] shutdown: begin", timeout_s=30),
                f"the shutdown sequence never ran\n--- tail ---\n{session.tail(4096)}\n",
            )
            for mount in mounts:
                path = mount.decode()
                self.assertTrue(
                    _expect_either(session, mark, f"[fat] flushed mount={path}", 30),
                    f"{path} was not flushed\n--- tail ---\n{session.tail(4096)}\n"
                    f"--- kernel log ---\n{session.syslog_tail(4096)}\n",
                )
            self.assertTrue(
                session.wait_for_exit(30),
                f"halt did not power off QEMU\n--- tail ---\n{session.tail(4096)}\n",
            )
            log = session.syslog_tail(1 << 20) + session.tail(
                max_bytes=len(session.buf)
            )
            self.assertNotIn(
                "[pm] shutdown: participant did not answer",
                log,
                "a participant was passed over at its deadline",
            )
            self.assertNotIn("[pm] shutdown: sequence stalled", log)
        finally:
            session.force_stop()
            session.close()


if __name__ == "__main__":
    unittest.main()

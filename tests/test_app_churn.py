import os
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config

# More apps than the process table's first chunks hold, in one session. Every
# per-process kernel table reuses an entry once its process is reaped; one that
# held it instead would grow with every run, which the teardown check below
# sees as memory an ended app did not give back.
RUNS = 72

DATE_RESULT = re.compile(
    rb"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\r?\n|date: [^\r\n]*\r?\n"
)
TIMESTAMP = re.compile(rb"^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}")
FREE_LINE = re.compile(rb"free:\s+(\d+) (B|KB|MB|GB)")
UNIT_BYTES = {b"B": 1, b"KB": 1 << 10, b"MB": 1 << 20, b"GB": 1 << 30}
# Ended apps must give back what their start took. The bound absorbs what the
# session itself legitimately keeps (log rings, caches) and sysinfo's whole-MB
# truncation; an app that keeps its module, code and image keeps tens of pages,
# so TEARDOWN_RUNS of them keep several times this.
TEARDOWN_RUNS = 100
TEARDOWN_SLACK_BYTES = 2 << 20


class AppChurnTests(unittest.TestCase):
    """More short-lived apps than there are process slots, in one session."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=False)
        cls.session.start()
        cls.session.require_prompt()
        # `date` needs the RTC driver, which the prompt can precede.
        if not cls.session.await_output(b"[rtc] driver ready"):
            tail = cls.session.tail()
            cls.session.close()
            raise RuntimeError(f"the RTC driver never came up\n--- tail ---\n{tail}\n")

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            try:
                cls.session.send("halt")
            except Exception:
                pass
            cls.session.close()

    def _date(self, run: int) -> bytes:
        """One `date`, returning its result line. Waits for the result rather
        than the prompt first: the prompt preceding the echo is on the same
        line and would match before the command has produced anything."""
        mark = self.session.mark()
        self.session.send("date")
        if not self.session.expect_from(mark, DATE_RESULT, timeout_s=30):
            self.fail(
                f"run {run}: `date` produced no result.\n--- tail ---\n{self.session.tail()}\n"
            )
        match = DATE_RESULT.search(bytes(self.session.buf), mark)
        if not self.session.expect_from(match.end(), b"wamos> ", timeout_s=30):
            self.fail(
                f"run {run}: no prompt after `date`.\n--- tail ---\n{self.session.tail()}\n"
            )
        return match.group(0)

    def _free_bytes(self) -> int:
        """Free physical memory as `sysinfo` reports it, in bytes (truncated to
        its display unit)."""
        start = self.session.send_command("sysinfo", timeout_s=30)
        if not self.session.expect_from(start, b"processes", timeout_s=30):
            self.fail(f"sysinfo did not finish.\n--- tail ---\n{self.session.tail()}\n")
        match = FREE_LINE.search(bytes(self.session.buf), start)
        if not match:
            self.fail(
                f"sysinfo printed no free line.\n--- tail ---\n{self.session.tail()}\n"
            )
        return int(match.group(1)) * UNIT_BYTES[match.group(2)]

    def test_ended_apps_give_back_what_their_start_took(self):
        """Regression: 2026-11-30-app-not-torn-down-on-exit -- an app's runtime
        instance (under WARP its module, its code and its ring-3 address space;
        the image PM copied for it) was torn down only when its entry function
        returned. Every app ends through proc_exit, which never returns there,
        and PM's fallback skipped the auto-reaped and CLI-parented children. So
        every app run kept its instance for the life of the kernel: memory went
        down with each command, and under WARP the 256-entry allocation table
        filled after about 90 runs, after which no module could load -- not a
        command, not a supervised restart."""
        before = self._free_bytes()
        for run in range(1, TEARDOWN_RUNS + 1):
            line = self._date(run)
            self.assertRegex(
                line,
                TIMESTAMP,
                f"run {run} of {TEARDOWN_RUNS}: `date` did not run: "
                f"{line.decode('utf-8', 'replace').strip()!r}",
            )
        after = self._free_bytes()
        self.assertLessEqual(
            before - after,
            TEARDOWN_SLACK_BYTES,
            f"{TEARDOWN_RUNS} ended apps kept {(before - after) >> 10} KiB "
            f"(free {before >> 10} KiB before, {after >> 10} KiB after)",
        )

    def test_more_apps_than_process_slots_all_reach_their_services(self):
        """Regression: 2026-11-15-wasm3-ipc-slot-leak -- under wasm3 the per-pid
        "last received message" slot a process takes on its first IPC receive was
        never returned at reap, and pids are never reused, so the 64-entry table
        filled after a few dozen app runs. From then on every new app's receive
        failed with IPC_ERR_NOENT before reaching the endpoint table: `date`
        printed "rtc service not found" and `mount` "no filesystem service" while
        both services were alive. Cost: every CLI session of more than ~30
        commands lost the ability to run apps. It was misdiagnosed as endpoint
        table corruption because the error named a missing endpoint."""
        for run in range(1, RUNS + 1):
            line = self._date(run)
            self.assertRegex(
                line,
                TIMESTAMP,
                f"run {run} of {RUNS}: `date` could not reach the RTC service: "
                f"{line.decode('utf-8', 'replace').strip()!r}",
            )


if __name__ == "__main__":
    unittest.main()

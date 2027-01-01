"""`ps` lists every process, however many there are, with the privilege ring
each one runs in.

The test spawns linmem_hold processes (each parks for good) until the system
runs more than 48 processes, then requires `ps` to report the count the kernel
gives and a row for every one, the spawned ones included.

Regression: #500 -- ps reported at most 48 processes and said
"processes: 48" for any more, silently dropping the newest. aarch64 boots
close to 48, so one more boot-time service made test_terminal and
test_terminal_resize fail: the linmem_hold they typed into the terminal ran,
but ps no longer listed it (#424).

The ring column reports /sys/proc/<pid>/ring (process_t.user_mode): 0 for
code that only runs in the kernel -- a ring-0 native, of which only the test
probe /examples/probes/r0probe.wap is left -- and 3 for a ring-3 native such as
font-service or net-stack and for a WARP guest.
"""

import os
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
for p in (ROOT, SCRIPTS):
    if p not in sys.path:
        sys.path.insert(0, p)

from qemu_test_framework import (  # noqa: E402
    QemuSession,
    default_config,
    requires_package,
)

PROMPT = re.compile(rb"wamos> ")
HOLDING = re.compile(rb"linmem-hold: holding")
COUNT = re.compile(rb"processes: (\d+)")
# A table row: pid, ppid, state, ... name.
ROW = re.compile(rb"(?m)^\s*(\d+)\s+(\d+)\s+(?:ready|run|blk|zmb|unk)\s.*\s(\S+)\r?$")
# A table row with its ring column: pid, ppid, state, runtime, ring,
# thr/live, ... name.
RING_ROW = re.compile(
    rb"(?m)^\s*(\d+)\s+(\d+)\s+(?:ready|run|blk|zmb|unk)\s+(\S+)\s+([03])"
    rb"\s+\d+/\d+\s.*\s(\S+)\r?$"
)
# A `ps tree` line: "<name> (pid N, runtime=R, ring=N, cpu=N)".
TREE_LINE = re.compile(
    rb"(?m)^\s*(\S+) \(pid (\d+), runtime=(\S+), ring=([03]), cpu=\d+\)\r?$"
)
# The test probe built for the ring-0 loader; `hold` prints its pid and parks.
# TODO(#175): removed with the ring-0 loader in phase P6, after which no
# process reports ring 0.
R0_PROBE = "/examples/probes/r0probe.wap"
R0_HOLD = re.compile(rb"\[r0probe\] hold pid=(\d+)\r?\n")
# More than the 48 ps used to stop at, and well inside the kernel's
# 64-slot process table.
TARGET = 52


class PsListsEveryProcess(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.close()

    def _ps(self):
        start = self.session.send_command("ps", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, COUNT, timeout_s=30), self.session.tail()
        )
        # The listing ends at the next prompt after its header.
        header = start + self.session.buf[start:].index(b"processes:")
        self.assertTrue(
            self.session.expect_from(header, PROMPT, timeout_s=30), self.session.tail()
        )
        out = self.session.buf[header:]
        out = out[: out.index(b"wamos> ")]
        count = int(COUNT.search(out).group(1))
        rows = ROW.findall(out)
        return count, rows

    def _listing(self, cmd):
        start = self.session.send_command(cmd, timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, PROMPT, timeout_s=30), self.session.tail()
        )
        out = self.session.buf[start:]
        return out[: out.index(b"wamos> ")]

    def _sysfs_ring(self, pid):
        start = self.session.send_command(f"cat /sys/proc/{pid}/ring", timeout_s=30)
        line = re.compile(rb"(?m)^([03])\r?$")
        self.assertTrue(
            self.session.expect_from(start, line, timeout_s=30),
            f"/sys/proc/{pid}/ring printed no ring\n{self.session.tail()}",
        )
        return int(line.search(self.session.buf[start:]).group(1))

    def _assert_rings(self, expected):
        """Require each (name, ring) of `expected` in the ring column of `ps`,
        `ps --human` and `ps tree`, and agreement with /sys/proc/<pid>/ring."""
        out = self._listing("ps")
        rows = {r[4]: r for r in RING_ROW.findall(out)}
        for name, ring in expected:
            self.assertIn(
                name, rows, f"ps printed no ring column for {name.decode()}\n{out!r}"
            )
            self.assertEqual(rows[name][3], ring, rows[name])
            pid = int(rows[name][0])
            self.assertEqual(
                self._sysfs_ring(pid),
                int(rows[name][3]),
                f"ps and /sys/proc/{pid}/ring disagree for {name.decode()}",
            )

        human = {r[4]: r for r in RING_ROW.findall(self._listing("ps --human"))}
        for name, ring in expected:
            self.assertIn(
                name, human, f"ps --human printed no ring for {name.decode()}"
            )
            self.assertEqual(human[name][3], ring, human[name])

        tree = {t[0]: t for t in TREE_LINE.findall(self._listing("ps tree"))}
        for name, ring in expected:
            self.assertIn(name, tree, f"ps tree printed no ring for {name.decode()}")
            self.assertEqual(tree[name][3], ring, tree[name])

    @requires_package("system/services/fontsvc.wap", "system/services/net_stack.wap")
    def test_ring_column_ring3(self):
        # Two ring-3 native services and, under WARP, the ps guest itself.
        out = self._listing("ps")
        rows = {r[4]: r for r in RING_ROW.findall(out)}
        self.assertIn(b"ps", rows, f"ps printed no ring column for itself\n{out!r}")
        self.assertEqual(rows[b"ps"][2], b"WARP", rows[b"ps"])
        self.assertEqual(rows[b"ps"][3], b"3", rows[b"ps"])
        self._assert_rings(((b"net-stack", b"3"), (b"font-service", b"3")))

    @requires_package("/examples/probes/r0probe.wap")
    def test_ring_column_ring0(self):
        start = self.session.send_command(f"spawn {R0_PROBE} hold", timeout_s=60)
        self.assertTrue(
            self.session.expect_from(start, R0_HOLD, timeout_s=60),
            f"r0probe did not hold\n{self.session.tail()}",
        )
        self.assertTrue(self.session.expect_from(start, PROMPT, timeout_s=60))
        # The probe the ring-0 loader runs.
        self._assert_rings(((b"r0probe", b"0"),))

    def test_every_process_has_a_row(self):
        count, _ = self._ps()
        spawned = 0
        while count + spawned < TARGET:
            start = self.session.send_command("spawn linmem_hold", timeout_s=30)
            self.assertTrue(
                self.session.expect_from(start, HOLDING, timeout_s=60),
                f"linmem_hold did not start\n{self.session.tail()}",
            )
            spawned += 1
        count, rows = self._ps()
        self.assertGreater(
            count, 48, f"only {count} processes; the test needs more than 48"
        )
        self.assertEqual(
            len(rows),
            count,
            f"ps reported {count} processes but listed {len(rows)} rows\n{self.session.tail()}",
        )
        holders = [r for r in rows if r[2] == b"linmem-hold"]
        self.assertEqual(
            len(holders), spawned, f"ps listed {len(holders)} of {spawned} linmem-holds"
        )


if __name__ == "__main__":
    unittest.main()

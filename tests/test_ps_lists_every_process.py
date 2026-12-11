"""`ps` lists every process, however many there are.

The test spawns linmem_hold processes (each parks for good) until the system
runs more than 48 processes, then requires `ps` to report the count the kernel
gives and a row for every one, the spawned ones included.

Regression: #500 -- ps reported at most 48 processes and said
"processes: 48" for any more, silently dropping the newest. aarch64 boots
close to 48, so one more boot-time service made test_terminal and
test_terminal_resize fail: the linmem_hold they typed into the terminal ran,
but ps no longer listed it (#424).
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

from qemu_test_framework import QemuSession, default_config  # noqa: E402

PROMPT = re.compile(rb"wamos> ")
HOLDING = re.compile(rb"linmem-hold: holding")
COUNT = re.compile(rb"processes: (\d+)")
# A table row: pid, ppid, state, ... name.
ROW = re.compile(rb"(?m)^\s*(\d+)\s+(\d+)\s+(?:ready|run|blk|zmb|unk)\s.*\s(\S+)\r?$")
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

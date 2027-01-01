"""libc's memcpy, memmove and memset (string.h) behave as C11 specifies.

examples/c/mem_probe checks each function against a byte-at-a-time reference
for every length up to 320 and every source/destination offset modulo 8,
memmove in both overlap directions, memset's conversion of its value to
unsigned char, and that a null pointer with a nonzero length writes nothing,
also not at linear-memory address 0. It prints "mem_probe: ok <checks>" or the
first mismatch. It is staged twice in /examples/probes (examples/c/BUILD.py):
mem_probe takes the C library from libc.a, so every call stays inside its own
module; mem_probe_pie takes it from libc.wlp, so every call crosses into the
library's instance (docs/architecture/41-dynamic-libraries.md).

The probe's "workload" argument runs a fixed copy workload instead and ends
with "mem_probe: workload done"; the workload also runs here, so that both
variants' large copies are exercised end to end.
"""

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

from qemu_test_framework import QemuSession, default_config, requires_package

# Checks per run: memcpy 321 lengths x 8 x 8 offsets, memmove 321 x 19 shifts,
# memset 321 x 8 offsets, and the null-pointer check.
CHECKS = 321 * 64 + 321 * 19 + 321 * 8 + 1
VERDICT = re.compile(rb"mem_probe: (ok \d+|FAIL[^\r\n]*)")


@requires_package(
    "/examples/probes/mem_probe.wap", "/examples/probes/mem_probe_pie.wap"
)
class MemProbeTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        start = cls.session.send_command("cd /examples/probes")
        cls.session.expect_from(start, b"/examples/probes wamos>", timeout_s=10)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _verdict(self, program: str) -> bytes:
        start = self.session.send_command(program)
        self.session.expect_from(start, b"mem_probe: ", timeout_s=120)
        self.session.expect_from(start, b"wamos>", timeout_s=30)
        out = bytes(self.session.buf[start:])
        match = VERDICT.search(out)
        self.assertIsNotNone(match, f"{program}: no verdict\n{out!r}")
        return match.group(1)

    def _assert_checks_pass(self, program: str):
        self.assertEqual(self._verdict(program), b"ok %d" % CHECKS)

    def _assert_workload_completes(self, program: str):
        start = self.session.send_command(f"{program} workload")
        self.session.expect_from(start, b"mem_probe: workload done", timeout_s=120)
        self.session.expect_from(start, b"wamos>", timeout_s=30)
        out = bytes(self.session.buf[start:])
        self.assertIn(b"mem_probe: workload done", out, f"{program} workload\n{out!r}")
        self.assertNotIn(b"FAIL", out, f"{program} workload\n{out!r}")

    def test_libc_a_memory_functions(self):
        self._assert_checks_pass("mem_probe")

    def test_libc_wlp_memory_functions(self):
        self._assert_checks_pass("mem_probe_pie")

    def test_libc_a_workload(self):
        self._assert_workload_completes("mem_probe")

    def test_libc_wlp_workload(self):
        self._assert_workload_completes("mem_probe_pie")


if __name__ == "__main__":
    unittest.main()

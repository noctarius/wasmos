"""libc's malloc, calloc and realloc return max_align_t-aligned blocks.

examples/c/malloc_probe allocates blocks of odd sizes with malloc and calloc,
frees every other one and allocates again (reuse and split), then reallocs
each (shrink in place, grow in place, move). Every block must be aligned to
alignof(max_align_t), 16 on wasm32 (C11 7.22.3), and take an 8-byte atomic
read-modify-write, which WARP traps when misaligned. The probe prints
"malloc_probe: ok <blocks>" or the first failure. It is staged twice in
/examples/probes (examples/c/BUILD.py): malloc_probe uses libc.a's allocator,
malloc_probe_pie libc.wlp's (docs/architecture/41-dynamic-libraries.md).

Regression: #1249 -- the allocator aligned blocks only to sizeof(void*), so a
block could start at addr % 8 == 4 and an 8-byte atomic in it trapped.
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

# 19 sizes allocated, 10 allocated again, 19 reallocated.
BLOCKS = 19 + 10 + 19
VERDICT = re.compile(rb"malloc_probe: (ok \d+|FAIL[^\r\n]*)")


@requires_package(
    "/examples/probes/malloc_probe.wap", "/examples/probes/malloc_probe_pie.wap"
)
class MallocProbeTest(unittest.TestCase):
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

    def _assert_blocks_aligned(self, program: str):
        start = self.session.send_command(program)
        self.session.expect_from(start, VERDICT, timeout_s=60)
        self.session.expect_from(start, b"wamos>", timeout_s=30)
        out = bytes(self.session.buf[start:])
        match = VERDICT.search(out)
        self.assertIsNotNone(match, f"{program}: no verdict\n{out!r}")
        self.assertEqual(match.group(1), b"ok %d" % BLOCKS, f"{program}\n{out!r}")

    def test_libc_a_allocator(self):
        self._assert_blocks_aligned("malloc_probe")

    def test_libc_wlp_allocator(self):
        self._assert_blocks_aligned("malloc_probe_pie")


if __name__ == "__main__":
    unittest.main()

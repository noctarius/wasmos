"""A remapped kernel page reads the new frame on every CPU.

paging_invalidate_range_all must return only once no CPU can use a translation
of the range it cached before the call. The boot option
debug.tlb_shootdown_test=1 pins a reader to every CPU but CPU 0; each caches a
translation of a kernel-half test page mapped to frame A, CPU 0 remaps the page
to frame B and invalidates it, and every reader reads it again. A reader that
reads A used a stale translation.

Regression: 2026-11-29-x86-local-only-invalidation -- x86_64 invalidated a
changed mapping on the calling CPU only (INVLPG), so every other CPU kept
resolving the page to its previous frame until it next reloaded CR3: a
recycled linear-memory slot or device window could still reach the previous
owner's frame.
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

from qemu_test_framework import QemuSession, default_config

DONE = re.compile(rb"\[tlb-test\] done readers=(\d+) stale=(\d+)")


class TlbShootdownTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cfg.kernel_options = ("debug.tlb_shootdown_test=1",)
        cls.session = QemuSession(cfg, timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_every_cpu_reads_the_new_frame(self):
        assert self.session is not None
        waited = self.session.syslog_wait_count("[tlb-test] ", 1, timeout_s=60)
        log = self.session.buf + (waited or self.session.syslog_tail(1 << 20)).encode()
        if b"[tlb-test] needs a second CPU" in log:
            self.skipTest("single-CPU boot: no other CPU can hold a translation")
        waited = self.session.syslog_wait_count("[tlb-test] done", 1, timeout_s=60)
        log = self.session.buf + (waited or self.session.syslog_tail(1 << 20)).encode()
        tail = log[-4096:].decode("utf-8", "replace")
        self.assertNotIn(b"[tlb-test] aborted", log, f"the probe aborted\n{tail}")
        done = DONE.search(log)
        self.assertIsNotNone(done, f"the probe never finished\n{tail}")
        self.assertGreater(int(done.group(1)), 0, f"no reader ran\n{tail}")
        self.assertEqual(
            int(done.group(2)),
            0,
            f"a CPU still read the old frame after the invalidation\n{tail}",
        )


if __name__ == "__main__":
    unittest.main()

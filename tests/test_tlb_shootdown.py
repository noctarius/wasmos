"""TLB maintenance: a changed mapping is gone from every CPU, and a translation
cached under one address space never answers in another.

A remapped kernel page reads the new frame on every CPU.

paging_unmap_4k must leave no CPU able to use the translation it removed. The
boot option debug.tlb_shootdown_test=1 pins a reader to every CPU but CPU 0;
each caches a translation of a kernel-half test page mapped to frame A, CPU 0
remaps the page to frame B with paging_unmap_4k and paging_map_4k alone, and
every reader reads it again with preemption off throughout, so no root switch
can drop its entry. A reader that reads A used a stale translation.

Regression: 2026-11-29-x86-local-only-invalidation -- x86_64 invalidated a
changed mapping on the calling CPU only (INVLPG), so every other CPU kept
resolving the page to its previous frame until it next reloaded CR3: a
recycled linear-memory slot or device window could still reach the previous
owner's frame.

Regression: 2026-11-29-x86-unmap-local-only -- with a cross-CPU invalidation
available, paging_unmap_4k_in_root still invalidated on the calling CPU only
and left the shootdown to each caller, so a user-region remap
(mm_context_rebind_wasm_linear) freed frames another CPU running the same
process could still reach.

A root switch keeps the other roots' entries (aarch64 ASIDs). The boot option
debug.asid_test=1 maps one supervisor VA to a different frame in each of two
roots and reads it while switching between them; every read must see its own
root's frame. A TTBR0 leaf left global would be cached once and answer for
every root.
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
ASID_DONE = re.compile(rb"\[asid-test\] done reads=(\d+) wrong=(\d+)")


class TlbShootdownTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cfg.kernel_options = ("debug.tlb_shootdown_test=1", "debug.asid_test=1")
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

    def test_a_root_never_reads_another_roots_translation(self):
        assert self.session is not None
        log = self.session.buf + self.session.syslog_tail(1 << 20).encode()
        if b"[asid-test] needs aarch64" in log:
            self.skipTest("an x86_64 root switch reloads CR3 and drops every entry")
        tail = log[-4096:].decode("utf-8", "replace")
        done = ASID_DONE.search(log)
        self.assertIsNotNone(done, f"the ASID probe never finished\n{tail}")
        self.assertEqual(
            int(done.group(2)),
            0,
            f"a read returned a frame mapped under another root\n{tail}",
        )


if __name__ == "__main__":
    unittest.main()

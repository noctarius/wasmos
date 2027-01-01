"""The kernel's own mappings refuse what its sections and frames must not do.

The kernel image is mapped at KERNEL_HIGHER_HALF_BASE per section: .text
read/execute, .rodata read-only, .data/.bss read/write and never executable,
and nothing but the image is mapped there. Every RAM frame is reached through
the physmap, read/write and never executable
(docs/architecture/06-memory-management.md, Address Space Layout).

The boot option debug.protection_test=<kind> makes one such access from the
kernel after logging the address it touches, and the fault ends in the
exception dump, which names the access and the address:
  - text-write stores to .text;
  - physmap-exec calls an allocated frame through its physmap alias;
  - image-exec calls a frame from just above the kernel image through its
    alias at KERNEL_HIGHER_HALF_BASE + phys.

Regression: #714 -- the image window mapped the first 512 MiB of physical
memory (x86_64) or [0, 4 GiB) (aarch64) read/write/execute, so .text took
stores and every frame below that limit kept a writable, executable kernel
alias beside its non-executable physmap one.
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

from qemu_test_framework import QemuSession, default_config, guest_arch

ADDR = re.compile(rb"\[protection-test\] ([a-z-]+) addr=([0-9a-f]{16})")
NOT_FAULTED = re.compile(rb"\[protection-test\] [a-z-]+ did not fault")
NOT_RUN = re.compile(rb"\[protection-test\] [^\r\n]*not run")
ENDED = re.compile(
    rb"END KERNEL PANIC|" + NOT_FAULTED.pattern + rb"|" + NOT_RUN.pattern
)

# x86_64 #PF error code (Intel SDM Vol. 3A, 4.7).
PF_PRESENT = 1 << 0
PF_WRITE = 1 << 1
PF_USER = 1 << 2
PF_FETCH = 1 << 4

# aarch64 ESR_EL1 (Arm ARM D17.2.40): EC in bits 31:26, the abort's fault
# status code in bits 5:0, WnR in bit 6.
EC_IABT_SAME = 0x21
EC_DABT_SAME = 0x25
ESR_WNR = 1 << 6
FSC_PERMISSION = range(0x0C, 0x10)
# IFSC/DFSC 0b0001xx: translation fault at level 0-3 (Arm ARM D17.2.40,
# ESR_ELx.IFSC encoding): no valid descriptor maps the address.
FSC_TRANSLATION = range(0x04, 0x08)


class KernelWxTest(unittest.TestCase):
    def _probe(self, kind: str) -> tuple[int, bytes, str]:
        """Boots with the probe `kind` and returns the logged address, the log
        and a tail for messages, once the fault has been dumped."""
        cfg = default_config()
        # One CPU: the exception dump is printed before kpanic stops the other
        # CPUs, whose log lines could split its fields.
        cfg.smp_count = 1
        cfg.kernel_options = (f"debug.protection_test={kind}",)
        session = QemuSession(cfg, timeout_s=120, echo=False, panic_is_fatal=False)
        session.start()
        try:
            self.assertTrue(
                session.expect(ENDED, timeout_s=120),
                f"the boot neither faulted nor declined the probe.\n"
                f"--- tail ---\n{session.tail(4096)}\n",
            )
            log = session.buf + session.syslog_tail(1 << 20).encode()
            tail = f"--- tail ---\n{session.tail(8192)}\n"
            not_run = NOT_RUN.search(log)
            self.assertIsNone(not_run, f"the probe was not run.\n{tail}")
            self.assertIsNone(
                NOT_FAULTED.search(log), f"the {kind} access did not fault.\n{tail}"
            )
            addr = ADDR.search(log)
            self.assertIsNotNone(addr, f"the probe logged no address.\n{tail}")
            self.assertEqual(addr.group(1).decode(), kind, tail)
            self.assertIn(b"KERNEL PANIC", log, f"no exception dump.\n{tail}")
            return int(addr.group(2), 16), log, tail
        finally:
            session.close()

    def _x86_fault(self, log: bytes, tail: str) -> tuple[int, int]:
        vector = re.search(rb"\[cpu\] exception vector=([0-9a-f]{16})", log)
        err = re.search(rb"\[cpu\] err=([0-9a-f]{16})", log)
        cr2 = re.search(rb"\[cpu\] cr2=([0-9a-f]{16})", log)
        self.assertIsNotNone(vector, f"the dump names no vector.\n{tail}")
        self.assertEqual(int(vector.group(1), 16), 14, f"not a page fault.\n{tail}")
        self.assertIsNotNone(err, tail)
        self.assertIsNotNone(cr2, tail)
        return int(err.group(1), 16), int(cr2.group(1), 16)

    def _aarch64_fault(self, log: bytes, tail: str) -> tuple[int, int]:
        m = re.search(
            rb"\[cpu\] unhandled exception kind=\d+ esr=([0-9a-f]{16}) far=([0-9a-f]{16})",
            log,
        )
        self.assertIsNotNone(m, f"the dump names no abort.\n{tail}")
        return int(m.group(1), 16), int(m.group(2), 16)

    def test_a_kernel_store_to_text_faults(self):
        addr, log, tail = self._probe("text-write")
        if guest_arch() == "x86_64":
            err, cr2 = self._x86_fault(log, tail)
            self.assertEqual(cr2, addr, f"the fault is not the store's.\n{tail}")
            self.assertEqual(
                err & (PF_PRESENT | PF_WRITE | PF_USER | PF_FETCH),
                PF_PRESENT | PF_WRITE,
                f"not a kernel write to a present read-only page.\n{tail}",
            )
        else:
            esr, far = self._aarch64_fault(log, tail)
            self.assertEqual(far, addr, f"the fault is not the store's.\n{tail}")
            self.assertEqual(
                esr >> 26 & 0x3F, EC_DABT_SAME, f"not a data abort.\n{tail}"
            )
            self.assertTrue(esr & ESR_WNR, f"not a write.\n{tail}")
            self.assertIn(
                esr & 0x3F, FSC_PERMISSION, f"not a permission fault.\n{tail}"
            )

    def test_a_fetch_from_a_frames_physmap_alias_faults(self):
        addr, log, tail = self._probe("physmap-exec")
        if guest_arch() == "x86_64":
            err, cr2 = self._x86_fault(log, tail)
            self.assertEqual(cr2, addr, f"the fault is not the fetch's.\n{tail}")
            self.assertEqual(
                err & (PF_PRESENT | PF_USER | PF_FETCH),
                PF_PRESENT | PF_FETCH,
                f"not a kernel fetch from a present non-executable page.\n{tail}",
            )
        else:
            esr, far = self._aarch64_fault(log, tail)
            self.assertEqual(far, addr, f"the fault is not the fetch's.\n{tail}")
            self.assertEqual(
                esr >> 26 & 0x3F, EC_IABT_SAME, f"not an instruction abort.\n{tail}"
            )
            self.assertIn(
                esr & 0x3F, FSC_PERMISSION, f"not a permission fault.\n{tail}"
            )

    def test_a_fetch_from_a_frames_image_base_alias_faults(self):
        addr, log, tail = self._probe("image-exec")
        if guest_arch() == "x86_64":
            err, cr2 = self._x86_fault(log, tail)
            self.assertEqual(cr2, addr, f"the fault is not the fetch's.\n{tail}")
            self.assertEqual(
                err & (PF_PRESENT | PF_USER | PF_FETCH),
                PF_FETCH,
                f"not a kernel fetch from a not-present page (the alias is mapped).\n{tail}",
            )
        else:
            esr, far = self._aarch64_fault(log, tail)
            self.assertEqual(far, addr, f"the fault is not the fetch's.\n{tail}")
            self.assertEqual(
                esr >> 26 & 0x3F, EC_IABT_SAME, f"not an instruction abort.\n{tail}"
            )
            self.assertIn(
                esr & 0x3F,
                FSC_TRANSLATION,
                f"not a translation fault (the alias is mapped).\n{tail}",
            )


if __name__ == "__main__":
    unittest.main()

"""kpanic's stop reaches a CPU that takes no ordinary interrupt.

A panic stops every other CPU and prints each one's frame, which is how a dump
shows where a wedged CPU was. The CPU that most needs it is the one that takes
no ordinary interrupt: one spinning with interrupts masked, which is what a
deadlocked spinlock holder looks like, or one stuck inside an interrupt
handler before it ended the interrupt, which the interrupt controller holds at
that interrupt's priority. x86_64 stops CPUs with an NMI, which neither holds
off. The boot option debug.kpanic_stop_test=<mode> builds each situation on
purpose -- mode 1 masks interrupts on CPU 1, mode 2 spins inside CPU 1's timer
interrupt -- and then the boot CPU panics.

Regression: 2026-11-25-aarch64-stop-masked-cpu -- on aarch64 the stop was an
ordinary SGI, which a CPU with interrupts masked never takes, so the dump showed
CPU 1 as "<no NMI capture>" -- exactly the CPU a hang investigation needs.

Regression: 2026-11-25-aarch64-stop-priority -- the stop SGI, once an FIQ, still
had the priority every IRQ has, so a CPU stuck in an IRQ handler before its end
of interrupt ran at that priority and the GIC never signalled the stop.

Mode 3 turns it around: CPU 1 raises a diagnosis request at the boot CPU once
that has entered kpanic, and the panicking CPU must ignore it and print its
dump whole.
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

NOT_RUN = re.compile(rb"\[kpanic-stop-test\] needs [^\r\n]*")
CPU1 = re.compile(rb"--- CPU 1 captured=(\d)")
DIAG_OUTPUT = re.compile(rb"\[nmi\] [^\r\n]*|\[diag\] cpu backtraces[^\r\n]*")
IGNORED = re.compile(rb"diagnosis requests ignored during the panic: (\d+)")


class KpanicStopTest(unittest.TestCase):
    def _panic_with_cpu1_spinning(self, mode: int, where: str) -> None:
        cfg = default_config()
        cfg.smp_count = max(cfg.smp_count, 2)
        cfg.kernel_options = (f"debug.kpanic_stop_test={mode}",)
        session = QemuSession(cfg, timeout_s=120, echo=False, panic_is_fatal=False)
        session.start()
        try:
            # Both lines are written while the boot is still single-threaded on
            # the console: the decline as early kernel log, the dump directly.
            ended = re.compile(rb"END KERNEL PANIC|" + NOT_RUN.pattern)
            self.assertTrue(
                session.expect(ended, timeout_s=120),
                f"the boot neither panicked nor declined the test.\n"
                f"--- tail ---\n{session.tail(4096)}\n",
            )
            # The [kpanic-stop-test] lines are kernel log, which may also or
            # only reach the kernel-log port.
            log = session.buf + session.syslog_tail(1 << 20).encode()
            not_run = NOT_RUN.search(log)
            if not_run:
                self.skipTest(not_run.group(0).decode())
            spinning = re.search(
                rb"\[kpanic-stop-test\] cpu 1 spinning \(mode %d\): (\d)" % mode, log
            )
            self.assertTrue(
                spinning and spinning.group(1) == b"1",
                f"CPU 1 never reported spinning {where}.\n"
                f"--- tail ---\n{session.tail(4096)}\n",
            )
            cpu1 = CPU1.search(session.buf)
            self.assertIsNotNone(
                cpu1,
                f"the dump has no CPU 1 block.\n--- tail ---\n{session.tail(4096)}\n",
            )
            self.assertEqual(
                cpu1.group(1),
                b"1",
                f"kpanic's stop did not reach CPU 1, which spun {where}.\n"
                f"--- tail ---\n{session.tail(4096)}\n",
            )
        finally:
            session.close()

    def test_a_cpu_spinning_with_interrupts_masked_is_captured(self):
        self._panic_with_cpu1_spinning(1, "with interrupts masked")

    def test_a_cpu_spinning_inside_an_interrupt_handler_is_captured(self):
        self._panic_with_cpu1_spinning(2, "inside its timer interrupt")

    # Regression: #1037 -- a diagnosis request that reached the panicking CPU
    # was answered inside the panic: on aarch64 the doorbell's FIQ (the panic
    # masks only IRQs) opened a round, waited for answers and printed a [diag]
    # block into the panic dump; on x86_64 the NMI went to kpanic_nmi, which
    # took the panicking CPU for a stopped one and halted it, so the dump was
    # never printed. Mode 3 makes CPU 1 raise the request once the boot CPU
    # has entered kpanic.
    def test_a_diagnosis_request_during_a_panic_is_ignored(self):
        cfg = default_config()
        cfg.smp_count = max(cfg.smp_count, 2)
        cfg.kernel_options = ("debug.kpanic_stop_test=3",)
        session = QemuSession(cfg, timeout_s=120, echo=False, panic_is_fatal=False)
        session.start()
        try:
            ended = re.compile(rb"END KERNEL PANIC|" + NOT_RUN.pattern)
            finished = session.expect(ended, timeout_s=120)
            log = session.buf + session.syslog_tail(1 << 20).encode()
            not_run = NOT_RUN.search(log)
            if not_run:
                self.skipTest(not_run.group(0).decode())
            self.assertTrue(
                finished,
                "the panicking CPU never finished its dump after the diagnosis "
                f"request reached it.\n--- tail ---\n{session.tail(4096)}\n",
            )
            spinning = re.search(
                rb"\[kpanic-stop-test\] cpu 1 spinning \(mode 3\): (\d)", log
            )
            self.assertTrue(
                spinning and spinning.group(1) == b"1",
                f"CPU 1 never reported masking.\n--- tail ---\n{session.tail(4096)}\n",
            )
            diag = DIAG_OUTPUT.search(log)
            self.assertIsNone(
                diag,
                "the panicking CPU answered the diagnosis request: "
                f"{diag.group(0) if diag else b''!r}\n--- tail ---\n{session.tail(4096)}\n",
            )
            # On aarch64 CPU 1 masks FIQs too, so kpanic's stop never reaches
            # it, the panic waits its full bound and the request lands inside
            # it. An x86_64 CPU 1 is stopped by an NMI, which it cannot mask,
            # and its request can arrive after the dump.
            if guest_arch() == "aarch64":
                ignored = IGNORED.search(session.buf)
                self.assertTrue(
                    ignored and int(ignored.group(1)) >= 1,
                    "the dump does not report the diagnosis request it ignored: the "
                    f"request never reached the panicking CPU.\n--- tail ---\n"
                    f"{session.tail(4096)}\n",
                )
        finally:
            session.close()


if __name__ == "__main__":
    unittest.main()

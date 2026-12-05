"""An aarch64 exception taken from EL0 ends the process, never the kernel.

x86_64 terminates the faulting process for every exception a CPL3 instruction
raises. On aarch64 the same must hold for every synchronous exception taken
from EL0 (`VECTOR_EL0_SYNC`) that is neither an SVC nor an abort the memory
service resolves: a user process that can panic the kernel can take the whole
system down.

The boot option debug.el0_fault_test=all spawns one raw-code EL0 probe per
class (`kernel_ring3_spawn_el0_fault_probe`): an undefined instruction, a BRK
and a branch to a misaligned PC.
Each must be terminated with its own "terminate" log line, and the system must
still answer at the prompt afterwards.

Regression: 2026-11-29-aarch64-el0-sync-panic -- aarch64_exception handled
only translation and permission aborts from EL0 and sent every other EL0 sync
exception to kpanic, so an undefined instruction in any user program panicked
the kernel.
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

from qemu_test_framework import QemuSession, default_config, requires_arch

CLASSES = ("udf", "brk", "pc")
SPAWNED = re.compile(rb"\[el0-fault-test\] (\w+) pid=(\d+)")


@requires_arch(
    "aarch64",
    reason="the debug.el0_fault_test probes are A64 code; x86_64's CPL3 fault "
    "classes are covered by the ring-3 smoke suite (run-qemu-ring3-test)",
)
class El0FaultTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cfg.kernel_options = ("debug.el0_fault_test=all",)
        cls.session = QemuSession(cfg, timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_a_every_class_ends_its_process(self):
        """Each probe class is terminated, and its terminate line names it."""
        assert self.session is not None
        # The probes are unparked during boot and fault whenever a CPU first
        # runs them, which on a loaded runner can be after the prompt is up.
        # Wait for every terminate line rather than reading the log once.
        waited = self.session.syslog_wait_count(
            "[cpu] user exception terminate", len(CLASSES), timeout_s=60
        )
        log = self.session.buf + (waited or self.session.syslog_tail(1 << 20)).encode()
        spawned = {
            m.group(1).decode(): m.group(2).decode() for m in SPAWNED.finditer(log)
        }
        self.assertEqual(
            sorted(spawned),
            sorted(CLASSES),
            "the boot option did not spawn every probe class\n"
            f"--- log tail ---\n{log[-4096:].decode('utf-8', 'replace')}\n",
        )
        for cls, pid in spawned.items():
            terminated = re.compile(
                rb"\[cpu\] user exception terminate pid=" + pid.encode() + rb"\b"
            )
            self.assertRegex(
                log,
                terminated,
                f"the {cls} probe (pid {pid}) was not terminated: no terminate "
                "line names it",
            )

    def test_b_the_system_survives(self):
        """After every probe has faulted, the shell still runs commands."""
        assert self.session is not None
        start = self.session.send_command("echo el0-faults-contained", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"el0-faults-contained", timeout_s=20),
            "the shell did not answer after the probes faulted\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )


if __name__ == "__main__":
    unittest.main()

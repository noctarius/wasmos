"""The aarch64 kernel takes its platform from the firmware's ACPI tables.

The GIC distributor, the redistributor range and the ITS come from the MADT,
the PSCI conduit from the FADT's ARM boot flags, and the console UART from the
SPCR -- which the loader reads before ExitBootServices and passes in boot_info,
so the kernel drives the right UART from its first byte. On QEMU virt every one
of them lands on the address the kernel used to hardcode, so what is asserted
is the SOURCE each line reports: a value read from a table, not the fallback.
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

MADT_RE = re.compile(
    rb"\[irq\] MADT gicd=([0-9a-f]{16}) gicr ranges=(\d+) gicc redistributors=(\d+)"
    rb" its=([0-9a-f]{16})"
)


@requires_arch(
    "aarch64",
    reason="the ACPI MADT/FADT/SPCR discovery replaces QEMU virt's fixed aarch64 addresses",
)
class Aarch64FirmwareDiscoveryTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_the_gic_comes_from_the_madt(self):
        assert self.session is not None
        self.assertTrue(
            self.session.expect(MADT_RE, timeout_s=30),
            "the kernel did not report a GIC from the MADT -- it fell back to QEMU "
            "virt's addresses, or the MADT named no distributor",
        )
        match = MADT_RE.search(bytes(self.session.buf))
        assert match is not None
        gicd, ranges, _gicc, its = match.groups()
        # QEMU virt's layout (hw/arm/virt.c, base_memmap): a table that decoded
        # to these is a table that was read correctly.
        self.assertEqual(int(gicd, 16), 0x08000000, "GICD base")
        self.assertEqual(int(ranges), 1, "one GICR discovery range")
        self.assertEqual(int(its, 16), 0x08080000, "ITS base")
        # Every CPU found its redistributor through the MADT: each secondary the
        # MADT lists came online (gic_cpu_init fails a CPU with none).
        buf = bytes(self.session.buf)
        count = re.search(rb"\[smp\] boot mpidr=\S+ cpu_count=(\d+)", buf)
        if count:
            self.assertEqual(
                len(re.findall(rb"\[smp\] cpu \d+ online", buf)),
                int(count.group(1)) - 1,
                "a secondary CPU did not come online -- its redistributor was not found",
            )
        self.assertNotIn(b"no MADT GIC", bytes(self.session.buf))

    def test_the_psci_conduit_comes_from_the_fadt(self):
        assert self.session is not None
        self.assertTrue(
            self.session.expect(
                re.compile(rb"\[platform\] psci conduit=(hvc|smc) \(FADT\)"),
                timeout_s=30,
            ),
            "the PSCI conduit was not taken from the FADT's ARM boot flags",
        )

    def test_the_console_uart_comes_from_the_spcr(self):
        assert self.session is not None
        self.assertTrue(
            self.session.expect(
                b"[platform] console uart=0000000009000000 PL011 from SPCR",
                timeout_s=30,
            ),
            "the console UART was not the one the loader found in the SPCR -- the "
            "loader did not pass it, or the kernel did not adopt it",
        )
        # The console the SPCR named is the one the shell talks through.
        start = self.session.send_command("echo spcr-console-ok", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"spcr-console-ok", timeout_s=20),
            "the shell did not answer on the discovered console",
        )


if __name__ == "__main__":
    unittest.main()

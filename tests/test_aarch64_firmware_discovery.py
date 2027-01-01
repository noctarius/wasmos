"""The aarch64 kernel takes its platform from the firmware's ACPI tables.

The GIC distributor and its version, the redistributor range (on a GICv3), the
CPU interface (on a GICv2), and the MSI controller -- an ITS, or a GICv2m MSI
frame -- come from the MADT, the PSCI conduit from the FADT's ARM boot flags, and the console UART from
the SPCR -- which the loader reads before ExitBootServices and passes in
boot_info, so the kernel drives the right UART from its first byte. On QEMU
virt every one of them lands on the address the kernel used to hardcode, so
what is asserted is the SOURCE each line reports: a value read from a table,
not the fallback.

One kernel image drives either GIC (#699). Gicv2Test boots QEMU virt with
gic-version=2 and checks the backend the MADT selected, every CPU coming online
through its CPU interface, and MSI-X through the GICv2m frame.
Gicv3Gicv2mTest boots a GICv3 whose MSI controller is a GICv2m frame -- QEMU
virt's machine under HVF -- and checks MSI-X goes through that frame (#1196).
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

from qemu_test_framework import (
    QemuSession,
    default_accel,
    default_config,
    qemu_virt_takes_msi,
    requires_arch,
)

MADT_RE = re.compile(
    rb"\[irq\] MADT gicd=([0-9a-f]{16}) version=(\d+) gicc=([0-9a-f]{16})"
    rb" gicr ranges=(\d+) gicc redistributors=(\d+) its=([0-9a-f]{16})"
    rb" msi frame=([0-9a-f]{16})"
)


def _all_secondaries_online(test: unittest.TestCase, buf: bytes, why: str) -> None:
    """Every secondary the MADT lists came online (gic_cpu_init fails a CPU it
    cannot bring up)."""
    count = re.search(rb"\[smp\] boot mpidr=\S+ cpu_count=(\d+)", buf)
    if count:
        # A set: the console and the kernel-log port may both carry a line.
        test.assertEqual(
            len(set(re.findall(rb"\[smp\] cpu (\d+) online", buf))),
            int(count.group(1)) - 1,
            why,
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
        gicd, version, gicc, ranges, _rd, its, msi_frame = match.groups()
        # QEMU virt's layout (hw/arm/virt.c, base_memmap): a table that decoded
        # to these is a table that was read correctly. The session runs on
        # whichever GIC WASMOS_QEMU_GIC_VERSION names.
        self.assertEqual(int(gicd, 16), 0x08000000, "GICD base")
        buf = bytes(self.session.buf)
        if version == b"2":
            self.assertEqual(int(gicc, 16), 0x08010000, "GICv2 CPU interface base")
            self.assertEqual(int(msi_frame, 16), 0x08020000, "GICv2m MSI frame base")
            self.assertIn(b"[gic] GICv2 (MADT)", buf)
        else:
            self.assertEqual(int(version), 3, "the GICD entry's GIC version")
            self.assertEqual(int(ranges), 1, "one GICR discovery range")
            # A GICv3's MSI controller is the ITS, or under HVF (an accelerator
            # GIC without one) a GICv2m frame.
            if int(its, 16) != 0:
                self.assertEqual(int(its, 16), 0x08080000, "ITS base")
            else:
                self.assertEqual(
                    int(msi_frame, 16), 0x08020000, "GICv2m MSI frame base"
                )
            self.assertIn(b"[gic] GICv3 (MADT)", buf)
        _all_secondaries_online(
            self,
            buf,
            "a secondary CPU did not come online -- its GIC CPU interface (or "
            "redistributor) was not brought up",
        )
        self.assertNotIn(b"no MADT GIC", buf)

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


def _accel() -> str:
    return os.environ.get("WASMOS_QEMU_ACCEL", "").strip() or default_accel("aarch64")


@requires_arch("aarch64", reason="a GICv2 is an aarch64 interrupt controller")
@unittest.skipIf(
    _accel() == "hvf",
    "Hypervisor.framework gives no GICv2; run with WASMOS_QEMU_ACCEL=tcg",
)
class Gicv2Test(unittest.TestCase):
    """The same kernel on QEMU virt's GICv2 (gic-version=2): the backend comes
    from the MADT's GICD version, each CPU brings up its banked CPU interface,
    and MSI-X goes through the GICv2m frame the MADT names (#699)."""

    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cfg.gic_version = "2"
        cfg.smp_count = max(cfg.smp_count, 2)
        cls.session = QemuSession(cfg, timeout_s=240, echo=False)
        cls.session.start()
        cls.session.require_prompt(timeout_s=240)
        cls.session.require_boot_mount(timeout_s=120)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _log(self) -> bytes:
        assert self.session is not None
        return bytes(self.session.buf) + self.session.syslog_tail(1 << 22).encode()

    def test_the_madt_selects_the_gicv2_backend(self):
        log = self._log()
        match = MADT_RE.search(log)
        self.assertIsNotNone(match, "the kernel did not report a GIC from the MADT")
        assert match is not None
        _gicd, version, gicc, _ranges, _rd, its, msi_frame = match.groups()
        self.assertEqual(version, b"2", "the GICD entry's GIC version")
        self.assertEqual(int(gicc, 16), 0x08010000, "GICv2 CPU interface base")
        self.assertEqual(int(its, 16), 0, "a GICv2 machine lists no ITS")
        self.assertEqual(int(msi_frame, 16), 0x08020000, "GICv2m MSI frame base")
        self.assertIn(b"[gic] GICv2 (MADT)", log, "the GICv2 backend was not chosen")

    def test_every_cpu_comes_online(self):
        _all_secondaries_online(
            self,
            self._log(),
            "a secondary CPU did not come online on the GICv2",
        )

    def test_msi_x_goes_through_the_gicv2m_frame(self):
        assert self.session is not None
        # QEMU virt's frame: 64 SPIs from INTID 80, the range its MADT entry
        # selects (hw/arm/virt-acpi-build.c).
        self.assertTrue(
            self.session.expect(
                b"[gicv2m] ready frame=0000000008020000 spis=80+64", timeout_s=30
            ),
            "the GICv2m frame was not brought up from the MADT",
        )
        # The boot disk and the NIC bind MSI-X vectors instead of falling back
        # to INTx, and the boot disk -- whose completions those vectors carry --
        # served the boot that reached the prompt.
        log = self._log()
        self.assertIn(b"[virtio-blk] msix enabled vector=", log)
        self.assertNotIn(b"[virtio-blk] msix unavailable", log)
        self.assertTrue(
            re.search(rb"\[virtio-net\] msix enabled vectors rx=\d+ tx=\d+", log),
            "virtio-net did not bind MSI-X vectors on the GICv2m frame",
        )
        start = self.session.send_command("cat /boot/kernel.cmdline", timeout_s=60)
        self.assertTrue(
            self.session.expect_from(start, b"system.volume=", timeout_s=60),
            "a file on the virtio-blk boot disk could not be read\n"
            f"--- tail ---\n{self.session.tail(2048)}\n",
        )


def _qemu_binary() -> str:
    return os.environ.get("WASMOS_QEMU", "qemu-system-aarch64")


@requires_arch(
    "aarch64", reason="a GICv3 and a GICv2m frame are aarch64 interrupt controllers"
)
@unittest.skipIf(
    os.environ.get("WASMOS_QEMU_GIC_VERSION", "").strip() == "2",
    "the host's GIC is a GICv2 (WASMOS_QEMU_GIC_VERSION=2); it runs no GICv3 guest",
)
@unittest.skipUnless(
    qemu_virt_takes_msi(_qemu_binary()),
    "this QEMU's virt machine has no msi= property (11.2 has it, 10.0 does not)",
)
class Gicv3Gicv2mTest(unittest.TestCase):
    """A GICv3 whose MSI controller is a GICv2m frame (gic-version=3,
    msi=gicv2m): QEMU virt's machine under HVF, whose GIC has no ITS. MSI-X
    goes through the frame the MADT names (#1196)."""

    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cfg.gic_version = "3"
        cfg.msi_controller = "gicv2m"
        cls.session = QemuSession(cfg, timeout_s=240, echo=False)
        cls.session.start()
        cls.session.require_prompt(timeout_s=240)
        cls.session.require_boot_mount(timeout_s=120)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _log(self) -> bytes:
        assert self.session is not None
        return bytes(self.session.buf) + self.session.syslog_tail(1 << 22).encode()

    def test_the_madt_names_a_gicv3_with_a_gicv2m_frame(self):
        log = self._log()
        match = MADT_RE.search(log)
        self.assertIsNotNone(match, "the kernel did not report a GIC from the MADT")
        assert match is not None
        _gicd, version, _gicc, _ranges, _rd, its, msi_frame = match.groups()
        self.assertEqual(version, b"3", "the GICD entry's GIC version")
        self.assertEqual(int(its, 16), 0, "the machine lists no ITS")
        self.assertEqual(int(msi_frame, 16), 0x08020000, "GICv2m MSI frame base")
        self.assertIn(b"[gic] GICv3 (MADT)", log, "the GICv3 backend was not chosen")

    # Regression: #1196 -- the MSI backend was chosen by GIC version, so a
    # GICv3 only tried the ITS, found none, and left MSIs unsupported: every
    # virtio driver fell back to shared INTx although the MADT named a frame.
    def test_msi_x_goes_through_the_gicv2m_frame(self):
        assert self.session is not None
        self.assertTrue(
            self.session.expect(
                b"[gicv2m] ready frame=0000000008020000 spis=80+64", timeout_s=30
            ),
            "the GICv2m frame of a GICv3 without an ITS was not brought up -- "
            "MSIs are unsupported on this machine\n"
            f"--- tail ---\n{self.session.tail(2048)}\n",
        )
        log = self._log()
        self.assertIn(b"[virtio-blk] msix enabled vector=", log)
        self.assertNotIn(b"[virtio-blk] msix unavailable", log)
        self.assertTrue(
            re.search(rb"\[virtio-net\] msix enabled vectors rx=\d+ tx=\d+", log),
            "virtio-net did not bind MSI-X vectors on the GICv2m frame",
        )
        start = self.session.send_command("cat /boot/kernel.cmdline", timeout_s=60)
        self.assertTrue(
            self.session.expect_from(start, b"system.volume=", timeout_s=60),
            "a file on the virtio-blk boot disk could not be read\n"
            f"--- tail ---\n{self.session.tail(2048)}\n",
        )


if __name__ == "__main__":
    unittest.main()

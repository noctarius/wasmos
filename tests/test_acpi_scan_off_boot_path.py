"""Storage bring-up does not wait for the ACPI scan.

acpi-bus evaluates the firmware's AML with uACPI, which takes as long as the
firmware's methods and the machine make it. Nothing on the path to /wasmos needs
the ACPI inventory -- the storage drivers are PCI devices -- so device-manager
must go on to storage while the scan runs, and spawn the ACPI-matched drivers
whenever the inventory arrives.

The boot option debug.acpi_bus_delay_ms holds acpi-bus's scan after it signals
ready, standing in for slow firmware.

Regression: #476 -- device-manager blocked its bring-up until
DEVMGR_ACPI_SCAN_DONE, so a slow ACPI scan delayed the /boot mount; under Bochs
with the wasm3 runtime the mount came after init's 60 s deadline and the boot
panicked with init_no_boot_mount. Kernel init waits for /wasmos
(docs/architecture/42-system-volumes-and-search-paths.md), so the mount
observed is the system volume's.
"""

import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, guest_arch

# Long enough that /wasmos comes up inside it on a slow runner: the assertion is
# about order, and the delay is what makes "storage did not wait" observable.
DELAY_MS = 30000
BOOT_MOUNTED = b"[init] /wasmos is mounted"
SCAN_DELAYED = b"[acpi-bus] debug: scan delayed"
SCAN_COMPLETE = b"[device-manager] acpi-bus scan complete"
# The console UART each architecture's ACPI rules match: the 16550 at COM1 on
# x86_64, the PL011 (ARMH0011) on aarch64.
SERIAL_READY = {
    "x86_64": b"[serial] driver ready io=0x3f8",
    "aarch64": b"[serial] driver ready pl011",
}[guest_arch()]


class AcpiScanOffBootPathTest(unittest.TestCase):
    """/wasmos is mounted while a slow ACPI scan is still running, and the scan's
    devices are driven once it completes."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cfg.kernel_options = (f"debug.acpi_bus_delay_ms={DELAY_MS}",)
        cls.session = QemuSession(cfg, timeout_s=240)
        cls.session.start()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def test_boot_mounts_before_the_scan_completes_and_its_devices_follow(self) -> None:
        s = self.session
        assert s is not None
        self.assertTrue(
            s.expect(SCAN_DELAYED, timeout_s=90),
            "acpi-bus did not take the debug.acpi_bus_delay_ms option; the test proves nothing",
        )
        self.assertTrue(
            s.expect(BOOT_MOUNTED, timeout_s=120),
            "/wasmos was never mounted while the ACPI scan was delayed",
        )
        self.assertTrue(
            s.expect(SCAN_COMPLETE, timeout_s=120),
            "device-manager never saw the ACPI scan complete",
        )
        buf = bytes(s.buf)
        mounted_at = buf.find(BOOT_MOUNTED)
        complete_at = buf.find(SCAN_COMPLETE)
        self.assertLess(
            mounted_at,
            complete_at,
            "/wasmos was mounted only after the ACPI scan completed: storage bring-up "
            "waited for the scan",
        )
        # The inventory that arrived after bring-up still drives its devices:
        # the console UART's serial driver (SERIAL_READY) is ACPI-matched, and
        # the console's input runs through it.
        self.assertTrue(
            s.expect(SERIAL_READY, timeout_s=90),
            "the ACPI-matched serial driver was never spawned after the late scan",
        )
        # Regression: #534 -- the command was typed as soon as the serial
        # driver announced itself, while the late scan was still spawning
        # drivers, and its echo deadline ran out before the shell read it. No
        # prompt is awaited here, so expect()'s first-prompt settle never ran.
        # settle() returns once a probe word typed raw comes back echoed: keys
        # reach the shell.
        self.assertTrue(
            s.settle(),
            "typed keys never reached the shell over the serial console after the late ACPI scan",
        )
        start = s.send_command("echo acpi-late-ok", timeout_s=30)
        self.assertTrue(
            s.expect_from(start, b"acpi-late-ok", timeout_s=30),
            "the shell did not answer over the serial console after the late ACPI scan",
        )


if __name__ == "__main__":
    unittest.main()

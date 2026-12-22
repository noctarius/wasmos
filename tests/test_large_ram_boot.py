"""Boot with more RAM than the kernel image's window covers.

The harness boots 512 MiB, which the kernel image's own window covers on both
architectures, so no other suite hands the kernel a frame outside it. This
class boots 4 GiB: on x86_64 that puts RAM above the 4 GiB PCI hole, on aarch64
(RAM from 1 GiB on QEMU virt) up to 5 GiB, so the firmware's boot data, the
frame allocator's tables and ordinary allocations all may lie above the image
window and must be reached through the kernel's physmap
(docs/architecture/06-memory-management.md, Address Space Layout).
"""

import unittest

from scripts.qemu_test_framework import QemuSession, default_config


class LargeRamBootTest(unittest.TestCase):
    """A 4 GiB guest boots to a working CLI."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cfg.memory = "4G"
        cls.session = QemuSession(cfg, timeout_s=180)
        cls.session.start()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    # Regression: #170 -- an x86_64 guest with more than about 512 MiB of RAM
    # panicked at boot: kernel_boot_build_bootinfo_shadow copied boot data the
    # firmware placed above the 512 MiB higher-half window through
    # `phys | KERNEL_HIGHER_HALF_BASE`, which has no mapping there, and took a
    # #PF before the CLI ever came up.
    def test_boots_to_cli_with_4g(self) -> None:
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"wamos> ", timeout_s=150),
            "no CLI prompt with 4 GiB of RAM -- the kernel touched a frame it "
            "cannot reach: " + self.session.boot_diagnosis(),
        )
        offset = self.session.send_command("ps")
        self.assertTrue(
            self.session.expect_from(offset, b"wamos> ", timeout_s=30),
            "the CLI stopped answering after boot with 4 GiB of RAM",
        )


if __name__ == "__main__":
    unittest.main()

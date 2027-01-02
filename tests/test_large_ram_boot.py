"""Boot with more RAM than entry.S's bootstrap window covers.

The harness boots 512 MiB. LargeRamBootTest boots 4 GiB: on x86_64 that puts
RAM above the 4 GiB PCI hole, on aarch64 (RAM from 1 GiB on QEMU virt) up to
5 GiB, so the firmware's boot data, the frame allocator's tables and ordinary
allocations all may lie far from the kernel image and must be reached through
the kernel's physmap, the only mapping of RAM besides the image itself
(docs/architecture/06-memory-management.md, Address Space Layout).

The aarch64 classes boot hundreds of GiB, where the page tables of the
physmap itself must not come from the RAM below 4 GiB that the frame
allocator's tables and DMA regions need (Address Space Layout, Physmap;
Bootstrap). QEMU virt's RAM is one run from 1 GiB, so only its first 3 GiB lie
below 4 GiB. Guest RAM is backed lazily: the guest touches only what it writes,
a few GiB of tables, and on Linux the backend is mapped without a reservation
(reserve=off), so a host with less RAM than the guest does not refuse it.
"""

import re
import sys
import unittest

from scripts.qemu_test_framework import (
    GuestPanicked,
    QemuSession,
    default_config,
    requires_arch,
)


def _huge_ram_config(size: str):
    """default_config() booting `size` of guest RAM. On a Linux host the RAM is
    a backend mapped with MAP_NORESERVE, which the host's overcommit check
    never refuses; QEMU supports the reserve property on Linux only."""
    cfg = default_config()
    cfg.memory = size
    if sys.platform.startswith("linux"):
        cfg.extra_args = (
            "-object",
            f"memory-backend-ram,id=hugeram,size={size},reserve=off",
            "-machine",
            "memory-backend=hugeram",
        )
    return cfg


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


@requires_arch(
    "aarch64",
    reason="the x86_64 physmap maps 2 MiB pages, about 4 KiB of tables per GiB",
)
class HugeRamCliTest(unittest.TestCase):
    """A 300 GiB aarch64 guest boots to a working CLI. Its margin below 2 GiB
    for DMA regions depends on the frame allocator's tables (#1360). Skipped
    when the host refuses to allocate the guest RAM (a user address space
    smaller than the guest, as with a 39-bit VA kernel)."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.session = QemuSession(_huge_ram_config("300G"), timeout_s=180)
        cls.session.start()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    # Regression: #712 -- the aarch64 physmap maps RAM as 4 KiB pages, 2 MiB of
    # tables per GiB, and paging_init took every one of them from below 4 GiB,
    # first fit from the bottom of RAM. At 300 GiB those 600 MiB, on top of the
    # frame allocator's own 700 MiB of tables there, used up the RAM below
    # 2 GiB that DMA regions come from: virtio-blk could not set up its queues,
    # /wasmos never mounted and init panicked with no CLI.
    def test_boots_to_cli_with_300g(self) -> None:
        assert self.session is not None
        try:
            prompt = self.session.expect(b"wamos> ", timeout_s=150)
        except GuestPanicked as exc:
            self.fail(
                "the guest panicked before the CLI with 300 GiB of RAM -- low "
                f"memory ran out under the physmap's page tables: {exc}"
            )
        self.assertTrue(
            prompt,
            "no CLI prompt with 300 GiB of RAM: " + self.session.boot_diagnosis(),
        )
        offset = self.session.send_command("ps")
        self.assertTrue(
            self.session.expect_from(offset, b"wamos> ", timeout_s=30),
            "the CLI stopped answering after boot with 300 GiB of RAM",
        )


_PAGING_DONE = re.compile(rb"\[mm\] paging init( failed)?\r?\n")


@requires_arch(
    "aarch64",
    reason="the x86_64 physmap maps 2 MiB pages, about 4 KiB of tables per GiB",
)
class HugeRamPhysmapTest(unittest.TestCase):
    """paging_init builds the physmap of a 900 GiB aarch64 guest.

    The physmap reaches 512 GiB (KERNEL_PHYSMAP_BYTES), 1 GiB of level-3 tables,
    and the frame allocator's tables for 900 GiB take 2 GiB below 4 GiB, so
    the two together do not fit there. Only paging_init is under test: the
    boot stops at its result. Past it, the frame allocator's tables leave no
    RAM below 2 GiB for DMA regions, a limit of its own."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.session = QemuSession(
            _huge_ram_config("900G"), timeout_s=180, panic_is_fatal=False
        )
        cls.session.start()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    # Regression: #712 -- paging_init took every physmap table from below
    # 4 GiB, so with 900 GiB of RAM it ran out there, logged "[paging] physmap
    # build failed" and left the kernel on the bootstrap tables, where the next
    # physmap access faulted.
    def test_physmap_builds_with_900g(self) -> None:
        assert self.session is not None
        self.assertTrue(
            self.session.expect(_PAGING_DONE, timeout_s=150),
            "paging_init never finished with 900 GiB of RAM: "
            + self.session.boot_diagnosis(),
        )
        self.assertFalse(
            b"[paging] physmap build failed" in self.session.buf,
            "paging_init could not allocate the physmap's page tables for "
            "900 GiB of RAM",
        )
        self.assertIsNone(
            _PAGING_DONE.search(self.session.buf).group(1),
            "paging_init failed with 900 GiB of RAM",
        )


if __name__ == "__main__":
    unittest.main()

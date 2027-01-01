#!/usr/bin/env python3
"""The Zig virtio-blk driver brings a virtio disk up and serves block transfers.

Boots with a virtio-blk disk attached whose first sector carries a known
signature, then drives the whole path from the CLI: the device-manager rule
spawns the driver, the driver negotiates the device and registers under the
"block" class, and `blkinfo` moves sectors through BLOCK_IPC_READ_REQ and
BLOCK_IPC_WRITE_REQ. Data coming back is what proves the virtqueue data path --
a three-descriptor chain landing in the caller's transfer buffer -- and not merely
that the device was probed. Both directions are covered, because they differ in
exactly one descriptor flag and a driver can get one right while the other moves
nothing.
"""

import os
import shutil
import tempfile
import unittest
from dataclasses import replace

import re

from scripts.qemu_test_framework import (
    QemuSession,
    default_config,
    requires_package,
    storage_layout,
)

# The harness's own disks on the guest architecture: ATA on x86_64, virtio-blk
# on aarch64, with the same shape (an MBR boot disk, a GPT /user disk, a raw WFS
# disk) and so the same partitions and volumes.
LAYOUT = storage_layout()
# The test disk, at the slot _config_with_disk pins: unit (5 << 3) | 0.
TEST_DISK_UNIT = 40
TEST_DISK = f"block:virtio-blk:{TEST_DISK_UNIT}"

# Written at the start of LBA 0 of the test disk. Sixteen bytes, because that is
# what blkinfo previews, and recognisable in a serial log that interleaves other
# services' output.
DISK_SIGNATURE = b"WASMOS-BLK-TEST1"
# Disk size in 512-byte sectors, which is what BLOCK_IPC_IDENTIFY_RESP reports.
DISK_SECTORS = 2048
# Leading bytes of the pattern `blkinfo --write` lays down, so the read-back
# assertion names what it is looking for rather than a bare hex string.
WRITE_TAG = b"WASMOS-BLKWRITE"


def _expected_providers(session: QemuSession) -> int:
    """`block` providers with the test disk attached: seven, and one more for
    the examples disk when the session attached examples.img."""
    return 8 if session.examples_attached else 7


def _why_the_command_produced_nothing(session, since: int, command: str = "") -> str:
    """An extra sentence for a failed expectation, when the guest explains it.

    Every assertion in this file waits for output from a CLI command, and a
    command the CLI cannot RESOLVE produces none -- so each of them fails with
    a message about the device, having never reached the device at all. One CI
    run reported "the device refused BLOCK_IPC_WRITE_REQ" while the guest was
    plainly saying:

        / wamos> blkinfo
        no such command found: blkinfo

    What that means is NOT determinable from the serial log alone, and this
    helper must not pretend otherwise. `cli_resolve_exec_path` probes each PATH
    entry with `fopen()`, which collapses `open()`'s packed reason into a bare
    NULL, so an absent file and a transient FS failure print the same sentence.

    The one distinction the log does support is whether the command produced
    output EARLIER in this session: if it did, it was resolvable then, and a
    missing mount or a missing binary is ruled out by the guest's own words.

    Checked only on the FAILURE path, so a passing test pays nothing for it.
    """
    if b"no such command found" not in session.buf[since:]:
        return ""
    name = command.split()[0] if command else ""
    # The command's own output tag, which only the program itself emits -- the
    # CLI's echo of the line reaches the log too, and must not count as proof
    # that the program ran.
    ran_before = bool(name) and f"[{name}]".encode() in session.buf[:since]
    if ran_before:
        return (
            "\n\nThe CLI answered 'no such command found', but this command "
            "already produced output earlier in this same session, so it is "
            "present and was resolvable. Resolution failed transiently: "
            "cli_resolve_exec_path probes PATH with fopen(), which discards "
            "open()'s packed reason, so an FS error reads as absence. This "
            "assertion never reached the device."
        )
    return (
        "\n\nThe CLI answered 'no such command found', so this assertion "
        "never reached the device. The log cannot say whether the file is "
        "absent or the PATH probe failed -- fopen() discards open()'s reason. "
        "Check whether the command's mount came up in this boot."
    )


def _virtio_disk_id(session, since: int = 0) -> str:
    """The test disk's canonical id, as the guest reports it, checked against
    the unit its descriptor reports.

    The test disk sits at the slot _config_with_disk pins, so its id is known
    (TEST_DISK); what this asserts is that the publisher built that id from the
    unit it describes. It is looked up by id, never as "the" virtio disk: on
    aarch64 the harness's own disks are virtio-blk too.

    The id is also the only handle a client has: the `block` class instance is an
    opaque fingerprint of this string, so nothing can be decoded out of it and
    every tool names a disk this way instead.
    """
    # Waited for, not merely searched: blkinfo lists every disk, and on aarch64
    # a harness disk's line can arrive before the test disk's.
    line = re.compile(
        rb"\[blkinfo\] id=("
        + re.escape(TEST_DISK.encode())
        + rb") driver=virtio-blk unit=(\d+) "
    )
    assert session.expect_from(
        since, line, timeout_s=60
    ), f"blkinfo reported no {TEST_DISK}"
    match = line.search(bytes(session.buf[since:]))
    assert match is not None, f"blkinfo reported no {TEST_DISK}"
    disk_id = match.group(1).decode()
    id_unit = TEST_DISK_UNIT
    reported_unit = int(match.group(2))
    assert id_unit == reported_unit, (
        f"canonical id {disk_id} names unit {id_unit} but the descriptor reports "
        f"{reported_unit} -- the publisher built the id from something other than "
        "the unit it describes"
    )
    return disk_id


def _make_disk(disk_dir: str) -> str:
    """Write the test disk: the signature at LBA 0, zeroes to DISK_SECTORS."""
    disk_path = os.path.join(disk_dir, "vblk.img")
    with open(disk_path, "wb") as handle:
        handle.write(DISK_SIGNATURE)
        handle.write(b"\x00" * (DISK_SECTORS * 512 - len(DISK_SIGNATURE)))
    return disk_path


def _config_with_disk(disk_path: str, device_opts: str = ""):
    """A default config with the test disk attached as a virtio-blk device.

    if=none keeps QEMU from attaching the drive to the default IDE bus, where it
    would become a second ATA unit instead of a virtio device.

    addr=0x5.0 pins the PCI slot, and with it the disk's identity: a virtio-blk
    unit is (slot << 3) | function, so this device is always unit 40 -- the slot
    QEMU's automatic assignment happened to give it, now stated rather than
    inferred. It is deliberately NOT slot 6, which test_wfs_virtio_blk uses: the
    rule that mounts a WFS volume over virtio names a unit, and a signature disk
    landing on that unit would send fs_wfs through its whole retry budget looking
    for a superblock that is not there. Left to automatic assignment the slot
    depends on how many devices precede it on the command line, so the unit --
    and with it the `block` class instance a rule names -- moves whenever the
    standard device set changes.
    """
    return replace(
        default_config(),
        extra_args=(
            "-drive",
            f"file={disk_path},format=raw,if=none,id=vblk0",
            "-device",
            "virtio-blk-pci,drive=vblk0,id=vblk,addr=0x5.0" + device_opts,
        ),
    )


@requires_package("system/drivers/virtio_blk.wap")
class VirtioBlkTest(unittest.TestCase):
    """A virtio-blk disk is discovered, identified, read and written end to end."""

    session: QemuSession | None = None
    disk_dir: str | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.disk_dir = tempfile.mkdtemp(prefix="wasmos-vblk-")
        cls.session = QemuSession(
            _config_with_disk(_make_disk(cls.disk_dir)), timeout_s=180
        )
        cls.session.start()
        cls.session.require_prompt(timeout_s=150)

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None
        if cls.disk_dir:
            shutil.rmtree(cls.disk_dir, ignore_errors=True)
            cls.disk_dir = None

    def test_driver_brings_the_device_up(self) -> None:
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[virtio-blk] ready qsize=", timeout_s=60),
            "virtio-blk never reported a live virtqueue — the device-manager rule "
            "did not spawn the driver, or feature negotiation / queue setup failed",
        )

    def test_completion_interrupt_is_message_signalled(self) -> None:
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[virtio-blk] msix enabled vector=", timeout_s=60),
            "the completion interrupt fell back to INTx on a device that offers "
            "MSI-X — pci-bus did not answer, or the vector bind was refused",
        )
        # Asserted as an absence rather than a log line, because the two paths
        # are mutually exclusive and bring-up is complete by now: routing the
        # shared line under MSI-X would subscribe this driver to every other
        # device on it, which is the thing MSI-X exists to avoid.
        self.assertNotIn(
            b"[virtio-blk] irq routed",
            self.session.buf,
            "the driver bound an MSI-X vector AND routed its INTx line",
        )

    def test_write_then_read_round_trips_a_sector(self) -> None:
        assert self.session is not None
        # Ask the guest which disk the virtio one is rather than assuming: its
        # unit is derived from the device's PCI slot.
        #
        # Marked, and expected FROM the mark. An earlier case in this class ran
        # `blkinfo` successfully in the same session, so a whole-buffer expect()
        # matches THAT output and reports this command as having worked when the
        # CLI could not even resolve it.
        mark = self.session.mark()
        self.session.send("blkinfo")
        self.assertTrue(
            self.session.expect_from(mark, b"driver=virtio-blk", timeout_s=60),
            "blkinfo did not enumerate the virtio disk"
            + _why_the_command_produced_nothing(self.session, mark, "blkinfo"),
        )
        disk_id = _virtio_disk_id(self.session, mark)
        # LBA 1, not 0: the signature at LBA 0 is what the read test asserts on,
        # and a write there would make the two tests order-dependent.
        # --write names the disk, and refuses to run without one, so it can never
        # scribble on the boot disk it also enumerates.
        mark = self.session.mark()
        self.session.send(f"blkinfo --write {disk_id} 1")
        self.assertTrue(
            self.session.expect_from(
                mark, f"[blkinfo] id={disk_id} lba=1 write ok".encode(), timeout_s=60
            ),
            "the device refused BLOCK_IPC_WRITE_REQ — the request chain's data "
            "descriptor is device-writable in the OUT direction, or the device "
            "reported a non-OK status"
            + _why_the_command_produced_nothing(self.session, mark, "blkinfo"),
        )
        self.assertTrue(
            self.session.expect_from(
                mark, WRITE_TAG.hex().upper().encode(), timeout_s=30
            ),
            "the sector written did not read back — the write reached the device "
            "but not the sector it named, or the read raced the completion"
            + _why_the_command_produced_nothing(self.session, mark, "blkinfo"),
        )

    def test_every_backend_appears_as_its_own_disk(self) -> None:
        """Every disk enumerates under the `block` class, as a distinct disk.

        Each disk is named by its canonical id. ATA's drives are block:ata:0..2
        because its units are drive numbers; a virtio disk's unit comes from its
        PCI slot. All are derived from what the disk IS rather than handed out on
        registration, which is what makes them the same every boot however the
        drivers raced to probe.

        Seven providers on either architecture: the harness's four disks
        (boot, /user, WFS, and the system volume wasmos.img on virtio-blk), the
        partition the partition manager republishes on each of the two that
        carry a table, and the test disk -- eight with the examples volume
        (examples.img, virtio-blk) attached. The WFS, system and examples disks
        are counted rather than ignored: a disk the class does not hold is a
        disk no rule can mount, and this assertion is the one that would catch
        it.
        """
        assert self.session is not None
        expected = _expected_providers(self.session)
        self.session.send("blkinfo")
        self.assertTrue(
            self.session.expect(
                f"[blkinfo] providers={expected}\r".encode(), timeout_s=60
            ),
            f"the block class did not hold all {expected} providers — the "
            "harness's disks, the one partition on each of the two with a table, "
            "and the test disk. A partition IS a block device here, so a count "
            "two short means the partition manager did not publish, and a higher "
            "count means something registered twice",
        )
        for disk, unit in (
            (LAYOUT.boot_disk, LAYOUT.boot_unit),
            (LAYOUT.user_disk, LAYOUT.user_unit),
            (LAYOUT.wfs_disk, LAYOUT.wfs_unit),
        ):
            marker = f"id={disk} driver={LAYOUT.driver} unit={unit} ".encode()
            self.assertTrue(
                self.session.expect(marker, timeout_s=30),
                f"{marker!r} missing — a disk did not report the canonical id its "
                "backend publishes it under",
            )
        # The same property for the test disk: its id must name the unit its
        # descriptor reports.
        _virtio_disk_id(self.session)

    def test_a_rule_is_queued_only_for_its_own_device(self) -> None:
        """A rule naming one device is not queued for another that resembles it.

        The test disk is a virtio disk that resembles the /user disk in every way
        a unit-only matcher could see. If the matcher compared units without
        backends or identities, the /user rule would be queued for it and a
        filesystem would try to mount it.

        This is a regression guard: the device manager had TWO copies of the
        match predicate, and the one on the live publish path never compared the
        backend at all.

        /user is the rule asserted present, because it is the one that resolves to
        a specific device — /boot is selected by the volume the firmware booted
        from, which no virtio disk can satisfy however its units are numbered.

        The rule matches the volume's own uuid, so what is asserted is the device
        it LANDED on: the FAT volume on the /user disk's GPT partition. That the
        volume exists at all still requires the partition to have reached the
        registry, so this remains a guard on the publish path.
        """
        assert self.session is not None
        self.assertTrue(
            self.session.expect(
                f"volume rule queued mount=/user id=volume:{LAYOUT.user_disk}p1".encode(),
                timeout_s=60,
            ),
            "the /user rule was not queued for its own volume",
        )
        # No mount rule names the test disk, so none may be queued for it.
        # Asserted as an absence over the accumulated buffer: by now the rules
        # have matched and the test disk has published. Matched on the ID,
        # because that is what every layer names a device by -- as the disk's id
        # for a disk rule and `volume:<id>` for a volume one.
        for queued in (
            f"mount=/user id=volume:{TEST_DISK}",
            f"mount=/user id={TEST_DISK}",
        ):
            self.assertNotIn(
                queued.encode(),
                self.session.buf,
                "the /user rule was queued for the test disk — the matcher "
                "compared units without comparing backends",
            )

    def test_devmgr_inventory_separates_the_backends(self) -> None:
        """Each disk gets its own inventory record under its own identity.

        The device manager used to key block records on a bare unit and spell
        every one of them `ata<unit>` at the ATA controller's PCI address, so a
        virtio disk publishing unit 0 would have overwritten the ATA boot disk's
        record and inherited its identity.

        The id now comes from the PUBLISHER rather than being synthesized here,
        which is what makes that impossible — and is also why the ATA disks no
        longer carry a PCI address. The ATA driver declares [[regions]], so it is
        spawned by module index with no startup arguments and never learns its
        controller's bus address; the device manager knew one only because it had
        matched the rule, and attaching it to disks it had not probed is exactly
        the falsehood that put the ATA controller's location on virtio disks.
        """
        assert self.session is not None
        self.assertTrue(
            self.session.expect(f"block add id={TEST_DISK} ".encode(), timeout_s=60),
            "the test disk is absent from the device-manager inventory, so no "
            "block rule can ever match it",
        )
        for disk in (LAYOUT.boot_disk, LAYOUT.user_disk):
            marker = f"block add id={disk} ".encode()
            self.assertTrue(
                self.session.expect(marker, timeout_s=30),
                f"{marker!r} missing — a disk did not reach the inventory under "
                "the id its own driver publishes it with",
            )

    def test_a_partition_is_a_block_device_with_its_own_window(self) -> None:
        """The partition manager republishes a partition as a block device.

        The boot disk is a QEMU vvfat volume, which carries a classic MBR with one
        FAT16 partition starting at LBA 63 — so this exercises the MBR path on a
        real table rather than a hand-built one.

        The assertion that matters is the LAST one. Reading LBA 0 of the DISK
        returns the MBR area; reading LBA 0 of the PARTITION returns the FAT
        volume boot record living at absolute LBA 63. Same request, same opcode,
        different device — which is the rebase and the containment in one
        observation. A partition manager that forwarded without rebasing would
        return the MBR for both.
        """
        assert self.session is not None
        self.session.send("blkinfo")
        self.assertTrue(
            self.session.expect(
                (
                    f"id={LAYOUT.boot_disk}p1 driver={LAYOUT.driver} "
                    f"unit={LAYOUT.boot_unit} sectors=1032129"
                ).encode(),
                timeout_s=60,
            ),
            "the boot disk's partition was not published as a block device — "
            "the partition manager did not run, or its MBR parse rejected a table "
            "that vvfat really does present",
        )
        # A FAT volume boot record: the JMP (EB 3E 90) followed by the OEM name
        # "MSWIN4.1", which is what vvfat writes at the partition's first sector.
        self.assertTrue(
            self.session.expect(
                f"id={LAYOUT.boot_disk}p1 lba=0 data=EB3E904D5357494E".encode(),
                timeout_s=30,
            ),
            "reading LBA 0 of the partition did not return the FAT boot sector at "
            "absolute LBA 63 — the request was forwarded without being rebased "
            "onto the partition's window",
        )

    def test_a_disk_without_a_table_publishes_no_partition(self) -> None:
        """A partition table is optional, and its absence is not a failure.

        The virtio test disk carries a filesystem signature at LBA 0 and no table
        at all. The partition manager must leave it alone: its own class instance
        already serves it, so republishing anything would be inventing a volume
        nobody wrote.
        """
        assert self.session is not None
        self.session.send("blkinfo")
        self.assertTrue(
            self.session.expect(b"driver=virtio-blk", timeout_s=60),
            "blkinfo did not enumerate the virtio disk",
        )
        disk_id = _virtio_disk_id(self.session)
        self.assertNotIn(
            f"id={disk_id}p".encode(),
            self.session.buf,
            "a partition was published for a disk that has no partition table",
        )

    def test_a_mounted_boot_disk_is_readable_by_a_second_client(self) -> None:
        """A mounted disk answers both IDENTIFY and a read from another client.

        ATA used to claim a drive for the first client that transferred on it and
        never release it, refusing everyone after with UNIT_CLAIMED. That was the
        driver enforcing an access policy it had no information about — it has no
        release, no authority, and no input from the rules that decide who mounts
        what, so it enforced "whoever probed first". virtio-blk serves the same
        class contract with no such table.

        It also blocks the partition manager, which must read LBA 0/1 of a disk a
        filesystem is already mounted on. Keeping two filesystems off one volume
        is device-manager's job through its rules, and separation by LBA window is
        the partition manager's.
        """
        assert self.session is not None
        # Each case drives blkinfo itself rather than relying on another having
        # run it: a failed expect() force-stops the VM, so a case that depends on
        # a neighbour's output turns one real failure into a cascade of fake ones.
        self.session.send("blkinfo")
        self.assertTrue(
            self.session.expect(
                (
                    f"id={LAYOUT.boot_disk} driver={LAYOUT.driver} "
                    f"unit={LAYOUT.boot_unit} sectors="
                ).encode(),
                timeout_s=60,
            ),
            "the mounted boot disk could not be identified",
        )
        # The boot disk is FAT-formatted and mounted, so sector 0 is a real
        # partition table read back by a client that is not the filesystem: the
        # MBR signature 0x55AA ends the sector vvfat presents.
        self.assertTrue(
            self.session.expect(
                f"id={LAYOUT.boot_disk} lba=0 data=".encode(), timeout_s=30
            ),
            "a second client could not read the mounted boot disk — the driver "
            "is still arbitrating access it has no basis to arbitrate",
        )
        self.assertNotIn(
            b"block_dev.UNIT_CLAIMED",
            self.session.buf,
            "a transfer was refused for exclusivity that no longer exists",
        )

    def test_block_class_read_returns_the_disk_signature(self) -> None:
        assert self.session is not None
        expected = _expected_providers(self.session)
        self.session.send("blkinfo")
        self.assertTrue(
            self.session.expect(
                f"[blkinfo] providers={expected}\r".encode(), timeout_s=60
            ),
            f'the "block" class did not hold all {expected} providers — the disks '
            "plus the partition the partition manager publishes on each of the two "
            "that carry a table",
        )
        self.assertTrue(
            self.session.expect(f"sectors={DISK_SECTORS}".encode(), timeout_s=30),
            "IDENTIFY did not report the attached disk's size — the driver read the "
            "wrong device-configuration offset, or the capacity halves are swapped",
        )
        self.assertTrue(
            self.session.expect(DISK_SIGNATURE.hex().upper().encode(), timeout_s=60),
            "sector 0 did not come back with the signature written to the disk — the "
            "virtqueue request chain did not deliver data into the caller's transfer buffer",
        )


@requires_package("system/drivers/virtio_blk.wap")
class TwoVirtioBlkDisksTest(unittest.TestCase):
    """Two virtio-blk disks each register, publish and come up supervised.

    One driver process serves one device, so two disks mean two instances of
    the same module registering with the process manager side by side. Each
    must hold its own service name: a name is single-owner, so an instance
    that asks for one a sibling already holds is refused.

    Regression: 2026-11-22-virtio-blk-shared-service-name -- every instance
    registered the concrete name "virtio-blk". The second disk's registration
    was refused (SVC_NAME_TAKEN), so the driver never sent READY, the
    supervisor killed it at the readiness deadline and every restart was
    refused the same way: the disk never reached the `block` class. No x86
    boot attached more than one virtio disk; the arm64 boot, where virtio-blk
    stands in for ATA, attaches three.
    """

    session: QemuSession | None = None
    disk_dir: str | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.disk_dir = tempfile.mkdtemp(prefix="wasmos-vblk-two-")
        first = _make_disk(cls.disk_dir)
        second = os.path.join(cls.disk_dir, "vblk2.img")
        shutil.copyfile(first, second)
        # Slots 5 and 7: units 40 and 56. Slot 6 is left alone for the reason
        # _config_with_disk gives.
        cfg = replace(
            default_config(),
            extra_args=(
                "-drive",
                f"file={first},format=raw,if=none,id=vblk0",
                "-device",
                "virtio-blk-pci,drive=vblk0,id=vblk,addr=0x5.0",
                "-drive",
                f"file={second},format=raw,if=none,id=vblk1",
                "-device",
                "virtio-blk-pci,drive=vblk1,id=vblk1dev,addr=0x7.0",
            ),
        )
        cls.session = QemuSession(cfg, timeout_s=180)
        cls.session.start()
        cls.session.require_prompt(timeout_s=150)

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None
        if cls.disk_dir:
            shutil.rmtree(cls.disk_dir, ignore_errors=True)
            cls.disk_dir = None

    def test_both_disks_publish(self) -> None:
        assert self.session is not None
        for disk_id in (b"block:virtio-blk:40", b"block:virtio-blk:56"):
            self.assertTrue(
                self.session.expect(
                    b"[virtio-blk] published id=" + disk_id, timeout_s=60
                ),
                f"{disk_id!r} never published -- its driver instance did not get "
                "past service registration\n"
                f"--- tail ---\n{self.session.tail()}\n",
            )
        self.assertNotIn(
            b"[virtio-blk] service registration failed",
            self.session.buf,
            "a virtio-blk instance was refused its service registration -- two "
            "instances asked for the same service name",
        )

    def test_both_disks_are_ready_and_not_restarted(self) -> None:
        assert self.session is not None
        self.session.send("blkinfo")
        for disk_id in (b"block:virtio-blk:40", b"block:virtio-blk:56"):
            self.assertTrue(
                self.session.expect(b"[blkinfo] id=" + disk_id, timeout_s=60),
                f"{disk_id!r} is not in the block class",
            )
        self.assertNotIn(
            b"not ready after",
            self.session.buf,
            "the supervisor killed a virtio-blk instance that never sent READY",
        )


@requires_package("system/drivers/virtio_blk.wap")
class VirtioBlkIntxFallbackTest(unittest.TestCase):
    """With no MSI-X vectors on offer, the driver falls back to a routed INTx line.

    Worth its own boot: the fallback is the only INTx consumer left in the
    system, so it is the one boot where a line shared with another virtio device
    is routed at all.

    Regression: 2026-11-22-virtio-serial-unacked-intx -- the virtio console
    (the kernel-log port) shares IRQ 10 with this disk under QEMU. Its driver
    binds no interrupt but did not tell the device to raise none, so every
    transmitted kernel-log chunk asserted the line, nobody acknowledged it, and
    the re-firing line starved the boot until the vt missed its registration
    deadline. It showed on wasm3, whose slower boot logs more while the line is
    routed.
    """

    session: QemuSession | None = None
    disk_dir: str | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.disk_dir = tempfile.mkdtemp(prefix="wasmos-vblk-intx-")
        # vectors=0 makes the device advertise no MSI-X table, so pci-bus reports
        # no MSI-X kind and the driver takes its INTx path. The entropy device
        # is put on its INTx path too: virtio-rng is the other supervised driver
        # with an INTx fallback.
        cfg = replace(
            _config_with_disk(_make_disk(cls.disk_dir), device_opts=",vectors=0"),
            rng_device="virtio-rng-pci,vectors=0",
        )
        cls.session = QemuSession(cfg, timeout_s=180)
        cls.session.start()
        cls.session.require_prompt(timeout_s=150)

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None
        if cls.disk_dir:
            shutil.rmtree(cls.disk_dir, ignore_errors=True)
            cls.disk_dir = None

    def test_falls_back_to_a_routed_intx_line(self) -> None:
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[virtio-blk] msix unavailable", timeout_s=60),
            "the driver claimed MSI-X on a device advertising no vectors",
        )
        self.assertTrue(
            self.session.expect(b"[virtio-blk] irq routed line=", timeout_s=30),
            "the driver neither bound a vector nor routed its line, so completions "
            "rest entirely on the timed safety net",
        )

    def test_reads_still_work_on_the_intx_path(self) -> None:
        assert self.session is not None
        self.session.send("blkinfo")
        self.assertTrue(
            self.session.expect(f"sectors={DISK_SECTORS}".encode(), timeout_s=60),
            "IDENTIFY reported the wrong size on the INTx path — the "
            "device-configuration base is only correct for the MSI-X layout",
        )
        self.assertTrue(
            self.session.expect(DISK_SIGNATURE.hex().upper().encode(), timeout_s=60),
            "sector 0 did not come back on the INTx path — completions are not "
            "reaching the driver through the routed line",
        )

    def _supervised_unit(self, prefix: str) -> str:
        assert self.session is not None
        start = self.session.send_command("svc list", timeout_s=20)
        self.assertTrue(self.session.expect_from(start, b"wamos> ", timeout_s=30))
        listing = self.session.buf[start:].decode("utf-8", errors="replace")
        units = [
            line.split()[0] for line in listing.splitlines() if line.startswith(prefix)
        ]
        self.assertEqual(len(units), 1, f"one supervised {prefix} unit:\n{listing}")
        return units[0]

    def _entropy(self, tag: str) -> bool:
        assert self.session is not None
        start = self.session.send_command(f"sv_probe entropy {tag}", timeout_s=20)
        # The whole line, up to its end: the console delivers it in pieces, and a
        # check on a partial line reads "entropy " without its "ok" as a failure.
        # Regression: 2026-12-04-entropy-partial-line -- on aarch64_wasm3_smp
        # under CI's TCG the check ran after "entropy " and before "ok" arrived,
        # and failed a probe that had succeeded.
        line = re.compile(
            rb"\[sv-probe\] " + re.escape(tag.encode()) + rb" entropy [^\r\n]*\r?\n"
        )
        self.assertTrue(
            self.session.expect_from(start, line, timeout_s=60),
            f"sv_probe did not report.\n--- tail ---\n{self.session.tail()}\n",
        )
        return f"[sv-probe] {tag} entropy ok".encode() in bytes(
            self.session.buf[start:]
        )

    @requires_package("system/drivers/virtio_rng.wap")
    def test_y_entropy_works_on_the_intx_path_after_a_restart(self) -> None:
        """virtio-rng's successor on the INTx path asks pci-bus to arm its
        quiesced function and serves entropy again.

        Not a regression test for the lost interrupt: a fill polls the used
        ring between its timed waits, so under QEMU it completes without one.
        It covers the successor holding fills until pci-bus answers and then
        serving them."""
        assert self.session is not None
        self.assertTrue(
            self.session.syslog_wait_count("[virtio-rng] irq routed line=", 1, 60),
            "virtio-rng did not take its INTx path",
        )
        self.assertTrue(self._entropy("intx-before"), "no entropy before the restart")
        unit = self._supervised_unit("virtio_rng@")
        routed = self.session.syslog_tail(1 << 20).count(
            "[virtio-rng] irq routed line="
        )
        start = self.session.send_command(f"svc kill {unit}", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(
                start, f"svc: killing {unit}".encode(), timeout_s=30
            ),
            f"the kill was not sent.\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            self.session.syslog_wait_count(
                "[virtio-rng] irq routed line=", routed + 1, 60
            ),
            "the restarted driver did not route its INTx line\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertTrue(self.session.expect_from(start, b"wamos> ", timeout_s=30))
        self.assertTrue(
            self._entropy("intx-after"),
            "no entropy from the restarted driver on the INTx path\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )

    def test_z_reads_work_on_the_intx_path_after_a_restart(self) -> None:
        """Runs last: it restarts the driver.

        Regression: 2026-11-22-restarted-intx-driver-gets-no-interrupts -- the
        kernel sets INTx Disable when a PCI driver ends, so its function stops
        driving a shared line nobody deasserts. Nothing cleared it for the
        successor: a restarted driver on the INTx path routed its line and
        then never heard a completion, and every transfer ran to its deadline.
        """
        assert self.session is not None
        # The test disk's own unit, named by the slot _config_with_disk pins: on
        # aarch64 the boot and image disks are virtio-blk too, each with a unit.
        unit = self._supervised_unit("virtio_blk@pci:00:05.0")
        routed = self.session.syslog_tail(1 << 20).count(
            "[virtio-blk] irq routed line="
        )
        start = self.session.send_command(f"svc kill {unit}", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(
                start, f"svc: killing {unit}".encode(), timeout_s=30
            ),
            f"the kill was not sent.\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            self.session.syslog_wait_count(
                "[virtio-blk] irq routed line=", routed + 1, 60
            ),
            "the restarted driver did not route its INTx line\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertTrue(self.session.expect_from(start, b"wamos> ", timeout_s=30))
        start = self.session.send_command("blkinfo", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(
                start, DISK_SIGNATURE.hex().upper().encode(), timeout_s=60
            ),
            "sector 0 did not come back from the restarted driver — its function "
            "still has INTx disabled, so no completion reaches the routed line\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )


if __name__ == "__main__":
    unittest.main()

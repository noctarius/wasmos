#!/usr/bin/env python3
"""A partition table rewritten under live devices is reconciled, not rebuilt.

A disk's table is read once, when the disk arrives under the `block` class.
Until now nothing re-read it, so a table rewritten from inside the guest left
every partition device exactly as it was at boot -- and there was no way to
retire one, because retiring means withdrawing a device from the device
manager's inventory AND unregistering it from the `block` class, and the second
half had no guest-side path at all.

What is asserted here is the DIFFERENCE between a rescan and a republish, which
is invisible from a count of devices. Both leave a device per table entry. Only
a reconciliation leaves an unchanged partition untouched, and that matters
because a filesystem may be mounted on one: re-registering its class or
re-announcing its descriptor would disturb a live mount to restate what is
already true. The test for it is a negative -- no new publish line for a disk
whose table did not change -- which is why it is stated explicitly rather than
inferred from `blkinfo` agreeing with itself.

The table is destroyed with `mkfs.wfs` pointed at the WHOLE disk rather than at
a partition. A 4096-byte block zero covers LBAs 0 through 7, which is the
protective MBR and the GPT header both, so the disk afterwards genuinely holds
no table -- the case the retirement path exists for and the one `fdisk` will
create deliberately.

This file is also the regression test for a second defect it uncovered. Only
`fs_wfs` ever claimed a volume; `fs_fat` never did, so the claim -- the one live
record of what is mounted -- was blind to every FAT mount. Case 4 below retired
a partition out from under a live FAT filesystem until `fs_fat` learned to
claim, and the same gap let `mkfs.wfs` and `fsck.wfs` write over a mounted FAT
volume.

Regression: 2026-10-18-partition-manager-rescan
Regression: 2026-10-18-fs-fat-never-claimed-its-volume
"""

import os
import re
import shutil
import sys
import tempfile
import unittest
from dataclasses import replace

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from scripts.make_gpt_image import build_image
from scripts.qemu_test_framework import QemuSession, default_config, requires_package

# Nothing in scripts/system/devmgr/rules matches this label, so the partition is
# published and then left alone -- which is what lets this test decide when it
# is mounted and when it is not.
VOLUME_LABEL = "spare"
IMAGE_MIB = 64
MOUNT_POINT = "/spare"

# The disk's slot is pinned, and with it its identity: a virtio-blk unit is
# (slot << 3) | function. On aarch64 the boot and image disks are virtio-blk as
# well, so the disk under test is named, never found as the first virtio disk
# to publish -- which there is the ESP.
DISK_SLOT = 5
DISK_ID = f"block:virtio-blk:{DISK_SLOT << 3}"
PUBLISHED = f"[virtio-blk] published id={DISK_ID} "

# Case 7's strangers, one fsc_probe epflood each, and the directories that stop
# them: each removes its own once it has stopped, so a rerun in one session
# starts clean.
FLOOD_TAGS = ("a", "b")
FLOOD_STOP = "/home/user/pmflood"
# Retirements case 7 runs while they flood, one mount check each: an answer
# lost to the flood is likely, not certain, for any one of them.
FLOOD_ROUNDS = 3
# The only refusal a flood can cause: the mount check's deadline.
MOUNTCHECK_TIMEOUT_REASON = "fs-manager never answered the mount check"


def _config_with_gpt_disk(disk_path: str):
    """A default config with the GPT image attached as a virtio-blk device.

    if=none keeps QEMU from attaching the drive to the default IDE bus, where it
    would become another ATA unit and share a backend with the fixtures the rest
    of the suite reads.
    """
    return replace(
        default_config(),
        extra_args=(
            "-drive",
            f"file={disk_path},format=raw,if=none,id=rescanblk",
            "-device",
            f"virtio-blk-pci,drive=rescanblk,id=rescanblkdev,addr=0x{DISK_SLOT:x}.0",
        ),
    )


@requires_package("system/drivers/virtio_blk.wap")
class PartitionRescanTest(unittest.TestCase):
    """Rescanning a disk whose table changed, and one whose table did not."""

    session: QemuSession | None = None
    disk_dir: str | None = None
    disk_path: str = ""
    disk_id: str = ""

    @classmethod
    def setUpClass(cls) -> None:
        cls.disk_dir = tempfile.mkdtemp(prefix="wasmos-rescan-disk-")
        cls.disk_path = os.path.join(cls.disk_dir, "rescan.img")
        with open(cls.disk_path, "wb") as handle:
            handle.write(build_image(IMAGE_MIB, VOLUME_LABEL, []))
        cls.session = QemuSession(_config_with_gpt_disk(cls.disk_path), timeout_s=300)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)

        if not cls.session.expect(PUBLISHED.encode(), timeout_s=90):
            raise AssertionError("the virtio-blk driver never published its disk")
        cls.disk_id = DISK_ID

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None
        if cls.disk_dir:
            shutil.rmtree(cls.disk_dir, ignore_errors=True)
            cls.disk_dir = None

    @property
    def partition_id(self) -> str:
        return f"{self.disk_id}p1"

    def _run(self, cmd: str, needles: list[bytes], timeout_s: int = 240) -> bytes:
        """Run `cmd`, require each needle, and return everything it printed.

        Expected from the end of the command's echo, so neither a line an
        earlier case produced nor the command text itself can satisfy an
        assertion about this one.
        """
        assert self.session is not None
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        for needle in needles:
            if not self.session.expect_from(start, needle, timeout_s=timeout_s):
                self.fail(
                    f"'{cmd}' did not produce {needle!r}\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )
        if not self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s):
            self.fail(f"no prompt after '{cmd}'\n--- tail ---\n{self.session.tail()}\n")
        return self.session.buf[start:]

    def test_1_the_disk_arrived_with_its_partition_published(self) -> None:
        """The precondition everything below measures a change against."""
        assert self.session is not None
        self.assertTrue(
            self.session.expect(
                f"[partition-manager] partition id={self.partition_id}".encode(),
                timeout_s=90,
            ),
            "the partition manager never published the disk's partition, so "
            "there is nothing for a rescan to reconcile",
        )

    def test_2_an_unchanged_table_leaves_its_partitions_alone(self) -> None:
        """A rescan that finds no change must do NOTHING, not redo the publish.

        The count alone cannot tell the two apart -- a driver that retired and
        republished every partition would report the same one -- so what is
        asserted is the absence of a publish line. A republish here would tear
        the class registration out from under any filesystem mounted on the
        partition and hand the device manager a record it already holds.
        """
        out = self._run(
            f"partprobe {self.disk_id}",
            [b"[partprobe] " + self.disk_id.encode() + b" rescanned; 1 partitions"],
        )
        self.assertNotIn(
            f"[partition-manager] partition id={self.partition_id}".encode(),
            out,
            "the rescan republished a partition whose extent did not change\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )
        self.assertNotIn(
            b"[partition-manager] partition retired",
            out,
            "the rescan retired a partition the table still describes\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )

    def test_3_a_device_that_is_not_a_disk_is_refused(self) -> None:
        """An id naming nothing is answered, not ignored.

        A class instance is a fingerprint, so a mistyped id resolves to no
        provider rather than to the wrong one; the manager has to say so, or a
        caller that typed a partition's id instead of its disk's waits forever
        for a reply to a request nobody is serving.
        """
        self._run(
            f"partprobe {self.partition_id}",
            [b"was not rescanned"],
        )

    def test_4_a_mounted_partition_cannot_be_retired(self) -> None:
        """The refusal that makes retirement safe to attempt at all.

        The table is destroyed underneath a live mount. The partition no longer
        appears in any table, so the diff marks it for retirement -- and the
        VOLUME manager, which holds the claim a filesystem takes when it mounts
        one, is what refuses. Retiring it anyway would strip the device out of
        discovery and out of the inventory while the mount still wrote to it.

        The device manager cannot answer this. Its `active_service` field is
        never set (#345), so its inventory reads "no filesystem"
        for every device, mounted or not -- which is why the check is where it
        is rather than behind the unpublish opcode.
        """
        self._run(
            f"mount -t fat {MOUNT_POINT} {self.partition_id}", [b"mount: mounted"]
        )
        self._run(f"mkfs.wfs {self.disk_id}", [b"[mkfs.wfs] done"])
        out = self._run(
            f"partprobe {self.disk_id}",
            [b"could not be reconciled"],
        )
        self.assertIn(
            b"a filesystem is mounted on it",
            out,
            "the claim was not consulted, so nothing stopped a mounted "
            "partition being withdrawn\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )
        self.assertNotIn(
            b"[device-manager] block retire",
            out,
            "the device manager retired the record although the claim check "
            "refused, so the stages ran out of order\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )
        # blkinfo enumerates the `block` CLASS, which is the half a refusal has
        # to leave intact: a partition withdrawn from discovery while its mount
        # stayed up is the exact failure the refusal exists to prevent.
        blk = self._run("blkinfo", [b"[blkinfo] providers="])
        self.assertIn(
            self.partition_id.encode(),
            blk,
            "the refused partition left the `block` class anyway\n"
            f"--- output ---\n{blk.decode('utf-8', 'replace')}\n",
        )

    def test_5_an_unmounted_partition_is_retired_from_both_views(self) -> None:
        """Releasing the mount is what lets the retirement complete.

        Both halves are asserted, because retiring from one view and not the
        other is worse than neither -- the inventory and the class registry
        would then disagree about what exists. The device manager's half shows
        in its own log line; the class half is what `blkinfo` reads, since it
        enumerates the `block` class rather than the inventory.
        """
        self._run(f"umount {MOUNT_POINT}", [b"umount"])
        out = self._run(
            f"partprobe {self.disk_id}",
            [b"[partprobe] " + self.disk_id.encode() + b" rescanned; 0 partitions"],
        )
        self.assertIn(
            f"[partition-manager] partition retired id={self.partition_id}".encode(),
            out,
            "the partition was not retired, although nothing held it and no "
            "table describes it\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )
        self.assertNotIn(
            b"could not be reconciled",
            out,
            "the retirement was refused with nothing holding the partition\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )
        self.assertIn(
            f"[device-manager] block retire id={self.partition_id}".encode(),
            out,
            "the device manager never withdrew the record, so the inventory "
            "still holds a partition the class no longer serves\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )
        blk = self._run("blkinfo", [b"[blkinfo] providers="])
        self.assertNotIn(
            self.partition_id.encode(),
            blk,
            "the retired partition is still registered under the `block` "
            "class, so it can still be resolved and mounted\n"
            f"--- output ---\n{blk.decode('utf-8', 'replace')}\n",
        )

    def test_6_an_added_partition_is_registered_before_the_rescan_answers(
        self,
    ) -> None:
        """A rescan that ADDS a partition answers only once it is registered.

        Regression: 2026-11-17-rescan-answers-before-registration -- partition
        registration became asynchronous, so the rescan's diff sent the
        registration and answered at once, before the process manager had
        accepted it. The caller was told the table was reconciled while the new
        partition was not yet registered or announced to the device manager, and
        a refused registration was only logged, never counted as unreconciled.

        Both lines are the partition manager's own, so their order is strict:
        `partition id=` is logged when the registration has taken, and
        `rescanned` when the answer goes out.

        Case 5 left the disk with no table. The host restores the original image
        under the running guest, which the default writeback cache makes visible
        to the next read, so the rescan sees exactly one partition appear.
        """
        with open(self.disk_path, "r+b") as handle:
            handle.write(build_image(IMAGE_MIB, VOLUME_LABEL, []))
        out = self._run(
            f"partprobe {self.disk_id}",
            [b"[partprobe] " + self.disk_id.encode() + b" rescanned; 1 partitions"],
        )
        published = out.find(
            f"[partition-manager] partition id={self.partition_id}".encode()
        )
        answered = out.find(b"[partition-manager] rescanned " + self.disk_id.encode())
        self.assertNotEqual(
            published,
            -1,
            "the rescan never published the restored partition\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )
        self.assertNotEqual(answered, -1, "the partition manager never answered")
        self.assertLess(
            published,
            answered,
            "the rescan answered before the added partition's registration had "
            "taken\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )

    def _flooded_retire(self) -> str:
        """Restore case 6's partition, wipe the table and rescan while the
        strangers flood. Returns "refused" or "retired"; a refusal must carry
        the mount check's deadline as its reason, since that is the only one
        the flood can cause.
        """
        with open(self.disk_path, "r+b") as handle:
            handle.write(build_image(IMAGE_MIB, VOLUME_LABEL, []))
        self._run(
            f"partprobe {self.disk_id}",
            [b"[partprobe] " + self.disk_id.encode() + b" rescanned; 1 partitions"],
        )
        self._run(f"mkfs.wfs {self.disk_id}", [b"[mkfs.wfs] done"])
        out = self._run(
            f"partprobe {self.disk_id}",
            [b"[partprobe] " + self.disk_id.encode() + b" rescanned;"],
            timeout_s=120,
        )
        text = out.decode("utf-8", "replace")
        refusals = re.findall(r"\[partition-manager\] retire refused for [^\n]*", text)
        for line in refusals:
            self.assertIn(
                MOUNTCHECK_TIMEOUT_REASON,
                line,
                "a flooded retirement was refused for another reason\n"
                f"--- output ---\n{text}\n",
            )
        if b"could not be reconciled" not in out:
            return "retired"
        self.assertTrue(
            refusals,
            "the rescan reported a refusal the partition manager never logged\n"
            f"--- output ---\n{text}\n",
        )
        return "refused"

    @requires_package("/examples/probes/fsc_probe.wap")
    def test_7_a_lost_mount_check_answer_holds_no_change(self) -> None:
        """A mount check fs-manager's answer never reaches ends all the same.

        Regression: #1242 -- fs-manager answers the partition manager's
        QUERY_MOUNTS with one send, lost when the endpoint it answers on is
        full, and the partition manager waited at the mount check with no
        deadline. Any process can keep that endpoint full, since a send needs
        no permission and endpoint ids are small numbers: the change then
        never ended, the rescan that scheduled it was never answered, and
        every later change of any partition queued behind it for good.

        FLOOD_TAGS stranger processes (fsc_probe epflood) keep full every
        endpoint of the partition manager's that it drains, other than its
        service endpoint, while its partition is restored and retired
        FLOOD_ROUNDS times. Every rescan has to be
        answered, the partition retired or refused, and once the strangers
        stop the next rescan retires it, so nothing stayed queued behind a
        check.
        """
        assert self.session is not None
        probe = "/examples/probes/fsc_probe.wap"
        log = self.session.syslog_tail(1 << 20)
        before = {t: log.count(f"[fsc] epflood tag={t} running") for t in FLOOD_TAGS}
        before_done = {t: log.count(f"[fsc] epflood tag={t} done") for t in FLOOD_TAGS}
        submitted = []
        outcomes = []
        try:
            for tag in FLOOD_TAGS:
                self._run(
                    f"svc submit pmf{tag} {probe} restart=never -- "
                    f"epflood partition {tag} {FLOOD_STOP}{tag}",
                    [f"svc: pmf{tag} accepted".encode()],
                )
                submitted.append(tag)
            for tag in FLOOD_TAGS:
                needle = f"[fsc] epflood tag={tag} running"
                if not self.session.syslog_wait_count(needle, before[tag] + 1, 120):
                    self.fail(
                        f"flood {tag} never kept its endpoints full\n"
                        f"--- log ---\n{self.session.syslog_tail(8192)}\n"
                    )
            for _ in range(FLOOD_ROUNDS):
                outcomes.append(self._flooded_retire())
        finally:
            # The strangers are stopped and retracted however the rounds
            # ended, so a later case or a rerun does not run beside them.
            try:
                for tag in submitted:
                    self._run(f"mkdir {FLOOD_STOP}{tag}", [])
                for tag in submitted:
                    needle = f"[fsc] epflood tag={tag} done"
                    if not self.session.syslog_wait_count(
                        needle, before_done[tag] + 1, 120
                    ):
                        self.fail(f"flood {tag} never stopped")
            finally:
                for tag in submitted:
                    self._run(f"svc retract pmf{tag}", [])
        # Whether the path under test ran: a CI log that shows only
        # "retired" exercised the flood but never a lost answer.
        print(
            f"[test] flooded rescans: {' '.join(outcomes)}; mount check timed "
            f"out: {'yes' if 'refused' in outcomes else 'no'}"
        )
        out = self._run(
            f"partprobe {self.disk_id}",
            [b"[partprobe] " + self.disk_id.encode() + b" rescanned; 0 partitions"],
        )
        self.assertNotIn(
            b"could not be reconciled",
            out,
            "with nothing flooding the partition manager the retirement was "
            "still refused\n"
            f"--- output ---\n{out.decode('utf-8', 'replace')}\n",
        )
        blk = self._run("blkinfo", [b"[blkinfo] providers="])
        self.assertNotIn(
            self.partition_id.encode(),
            blk,
            "the partition is still registered after the unflooded rescan\n"
            f"--- output ---\n{blk.decode('utf-8', 'replace')}\n",
        )


if __name__ == "__main__":
    unittest.main()

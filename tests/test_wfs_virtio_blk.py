"""One WFS filesystem, two transports: it mounts over virtio-blk as well as ATA,
and reads identically through both.

This is what the disk adapter is for. WFS talks to a `block` class instance, not
to a controller, so the backend underneath it should not be observable in the
filesystem's behaviour. The virtio volume is build/wfs_virtio.img, formatted from
the same content directory as the ATA test's build/wfs.img, so any difference the
tests see is a difference in the transport rather than in the bytes.

A PARTITION, NOT A WHOLE DISK

wfs_virtio.img carries its volume in a GPT partition (make_gpt_image.py
--volume), where wfs.img is a bare volume. The partition manager therefore sits
between fs-wfs and this disk: every transfer is rebased onto the partition's
window, and every flush -- the mount's dirty mark, each journal barrier of a
write, the clean unmount at halt -- is relayed to the disk. The write test runs
last and drives the journal through it.

Regression: #442 -- the partition manager dropped BLOCK_IPC_FLUSH_REQ without a
reply, so fs-wfs on a partition hung on the first flush it awaited. No WFS
fixture was a partition, so nothing saw it.

A SECOND IMAGE, NOT THE SAME ONE TWICE

Both volumes are now selected by mount rules that name them by uuid, and one
file attached twice carries one uuid -- so the two mounts would be indis-
tinguishable to policy and /wfs would bind to whichever volume the boot happened
to recognise first. mkfs_wfs pins a different uuid for each image (WFS_UUID
and WFS_VIRTIO_UUID in scripts/system/BUILD.py), which is what makes the two rules
deterministic.

It also puts a THIRD block_fs rule in the boot rule set. Rules after the first
are the ones that lost their startup arguments to the device manager's
arm-then-clear ordering (Regression: 2026-08-26-second-block-fs-rule-loses-args),
so a driver here that cannot name its disk is that defect returning.
"""

import os
import sys
import unittest
from dataclasses import replace

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    default_config,
    requires_package,
    skip_unless_built,
    storage_layout,
)

# Content of scripts/wfs/hello.txt as mkfs_wfs placed it in the volume. Stored
# INLINE in the object record at this size, so reading it over virtio exercises
# the inline path; docs/big.txt below crosses a block boundary and exercises the
# extent path, and the two together cover both read shapes over the new
# transport.
HELLO_TEXT = b"hello from the WFS volume"
# scripts/wfs/a-directory-name-past-fifteen-bytes/nested/deeper/deep.txt, read
# only while the disk driver is stopped: its directories and data are not in
# fs-wfs's staged block.
HELD_TEXT = b"reached three levels down"

# PCI slot 6 function 0. A virtio-blk unit is (slot << 3) | function, so this
# disk is unit 48. The /vwfs rule selects the volume by its WFS uuid, not by the
# disk; the slot is pinned because the assertions below name the disk's
# canonical id, its partition's and its supervised unit, all derived from it.
# test_virtio_blk pins its signature disk to slot 5, and the two must not
# collide.
WFS_VIRTIO_ADDR = "0x6.0"
WFS_VIRTIO_UNIT = 48
WFS_VIRTIO_DISK_UNIT = "virtio_blk@pci:00:06.0"
WFS_VIRTIO_PUBLISHED = f"[virtio-blk] published id=block:virtio-blk:{WFS_VIRTIO_UNIT} "
# The partition the volume lives in, as the partition manager publishes it.
WFS_VIRTIO_PARTITION = f"block:virtio-blk:{WFS_VIRTIO_UNIT}p1"
# The partition manager's word that a transfer for this disk waits for its next
# driver. fs-wfs's server is the partition manager, which does not end when the
# disk's driver does, so the hold is the partition manager's, not fs-wfs's.
PARTITION_HOLD_LINE = (
    f"[partition-manager] disk id=block:virtio-blk:{WFS_VIRTIO_UNIT} "
    "holds a transfer until its driver returns"
)


def _config_with_wfs_over_virtio(wfs_image: str):
    """The standard device set plus build/wfs_virtio.img as a virtio-blk disk.

    The harness's own WFS drive (ATA on x86_64, virtio-blk on aarch64) stays
    attached too, so both mounts come up in one boot and can be compared against
    each other rather than across runs.

    snapshot=on for the same reason the ATA WFS drive carries it: a mount marks
    the volume dirty and the guest writes to it, so without a throwaway overlay
    the next boot mounts a volume the previous one left dirty -- which WFS
    correctly mounts read-only, there being no journal replay -- and the read
    fixtures stop holding the bytes asserted here.
    """
    return replace(
        default_config(),
        extra_args=(
            "-drive",
            f"file={wfs_image},format=raw,if=none,snapshot=on,id=vwfs0",
            "-device",
            f"virtio-blk-pci,drive=vwfs0,id=vwfs,addr={WFS_VIRTIO_ADDR}",
        ),
    )


@requires_package("system/drivers/virtio_blk.wap")
class WfsOverVirtioBlkTest(unittest.TestCase):
    """A WFS volume mounts and reads over virtio-blk, matching the ATA mount."""

    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        skip_unless_built(
            cfg.wfs_image,
            cfg.wfs_virtio_image,
            reason="no WFS images; build the wfs_image and wfs_virtio_image targets",
        )
        cls.session = QemuSession(
            _config_with_wfs_over_virtio(cfg.wfs_virtio_image), timeout_s=180, echo=True
        )
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_boot_mount()
        # Both WFS backends of this test, /wfs on the harness's WFS disk and
        # /vwfs on this test's, each registered, picked by mount path among the
        # other fs-wfs instances (/wasmos, /examples): the prompt can precede
        # the virtio disk's driver and its volume rule.
        for mount in (b"/wfs", b"/vwfs"):
            if not cls.session.await_output(
                b"[fs-wfs] fs.backend registered mount=" + mount
            ):
                tail = cls.session.tail()
                cls.session.close()
                raise RuntimeError(
                    f"{mount.decode()} never mounted\n--- tail ---\n{tail}\n"
                )

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.force_stop()
            cls.session.close()

    def _cmd(self, cmd: str, needles: list[bytes], timeout_s: int = 25) -> None:
        """Run `cmd` and require each needle, then the prompt back.

        Expects from the end of the command's echo, so a needle already in the
        boot log cannot satisfy an assertion about this command.
        """
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        for needle in needles:
            self.assertTrue(
                self.session.expect_from(start, needle, timeout_s=timeout_s),
                f"{cmd!r} did not produce {needle!r}\n"
                f"--- tail ---\n{self.session.tail()}\n",
            )
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s),
            f"{cmd!r} never returned to the prompt\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def _cat(self, cmd: str, needles: list[bytes], timeout_s: int = 40) -> None:
        """Run a read command ONCE and require its content.

        One run, not two: requiring the content already proves the read did not
        fail, and the error text is checked in the same pass so a failure reports
        the reason rather than just a missing needle.
        """
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        for needle in needles:
            if not self.session.expect_from(start, needle, timeout_s=timeout_s):
                failed = self.session.expect_from(start, b"fs failed", timeout_s=1)
                self.fail(
                    f"'{cmd}' did not produce {needle!r}"
                    + (" — it reported 'fs failed'" if failed else "")
                    + f"\n--- tail ---\n{self.session.tail()}\n"
                )

    def test_the_boot_did_not_wait_on_the_disk_probe(self):
        """Regression: 2026-11-21-virtio-blk-ready-cycle -- virtio-blk
        registered its `block` class and then waited on the process manager
        (the device-manager lookup, then READY's acknowledgement). The
        registration makes partition-manager probe the disk synchronously, and
        the driver answers only once its startup returns, while the process
        manager was reading a module through fs-manager -> fs-fat ->
        partition-manager. Each waited on the next until the module read timed
        out after 15 s; under the supervisor the driver also missed its READY
        deadline and was killed and respawned into the same cycle, and the
        keyboard, mouse and rtc never started.
        """
        log = self.session.syslog_tail(1 << 20)
        self.assertNotIn("[pm] fs reply timed out", log)
        self.assertNotRegex(log, r"\[supervisor\] virtio_blk@\S+ not ready")
        self.assertRegex(log, r"\[supervisor\] boot complete at \d+ ms")

    def test_the_driver_claims_the_disk_as_its_own_identity(self):
        """The virtio disk registers under its own canonical id, distinct from /wfs's.

        Matched on the id rather than on a class instance: an instance is the
        FINGERPRINT of that id now, so asserting the number would test the hash
        and not the identity it stands for.
        """
        self._cmd(
            "blkinfo",
            [b"driver=virtio-blk unit=%d" % WFS_VIRTIO_UNIT],
            timeout_s=60,
        )

    def test_each_path_bound_to_the_volume_its_rule_names(self):
        """/wfs and /vwfs bound to the volumes their uuids name, not to whichever
        arrived first.

        Both rules match SUBSYSTEM=="volume", ATTR{fstype}=="wfs" and differ only
        in ATTR{uuid}, so the PAIRING is the contract: which volume ended up at
        which path. Asserting the mount count cannot see that -- two rules landing
        on one volume, or each taking whichever was recognised first, still mounts
        twice -- and neither can asserting that both volumes were bound, since
        that holds whichever way round they went. Hence mount= and id= together.

        The uuids are pinned by mkfs_wfs, so the expected pairing is fixed: /wfs
        is WFS_IMAGE_UUID on the harness's WFS disk, /vwfs is
        WFS_VIRTIO_IMAGE_UUID on the one this test adds.
        """
        for mount, volume in (
            (b"/wfs", f"volume:{storage_layout().wfs_disk}".encode()),
            (b"/vwfs", f"volume:{WFS_VIRTIO_PARTITION}".encode()),
        ):
            self.assertIn(
                b"volume rule queued mount=%s id=%s" % (mount, volume),
                self.session.buf,
                f"{mount!r} did not bind to {volume!r}, so the rule's uuid did not "
                "decide which of the two WFS volumes it selected\n"
                f"--- tail ---\n{self.session.tail()}\n",
            )

    def test_mount_names_wfs_on_both_transports(self):
        """Regression: 2026-08-30-fsmgr-backend-identity.

        `mount` labelled a backend from fs_backend_t.kind, which is
        FSMGR_BACKEND_BLOCK for every block-backed backend whatever it mounts, so
        both WFS volumes were reported as fs-fat.

        This suite is where the virtio half is assertable: default_config()
        attaches no virtio-blk disk, so /vwfs exists only here. /boot is checked
        alongside because a label fixed by inverting the hardcoded string would
        report the FAT volume as WFS and still pass a one-sided check.
        """
        self._cmd(
            "mount",
            [b"/boot -> fs-fat", b"/wfs -> fs-wfs", b"/vwfs -> fs-wfs"],
            timeout_s=60,
        )

    def test_the_volume_mounts_over_virtio(self):
        """fs_wfs mounted this test's virtio disk, not only the harness's WFS disk.

        Each instance names its mount on its mount-path line, so this asserts
        one for /wfs and one for /vwfs. A missing /vwfs line means the virtio
        rule did not fire or its driver refused the volume.
        """
        for mount in (b"/wfs", b"/vwfs"):
            self.assertRegex(
                bytes(self.session.buf),
                rb"\[fs-wfs\] mounted (from|after) [^\r\n]* at " + mount + rb"\r?\n",
                f"no WFS mount came up at {mount!r}, so the volume mounted over one "
                "transport and not the other\n"
                f"--- tail ---\n{self.session.tail()}\n",
            )

    def test_the_driver_was_told_which_disk_it_is(self):
        """Every block_fs rule carried its driver=/unit= args, this being the third.

        Regression: 2026-08-26-second-block-fs-rule-loses-args. The device manager
        armed each rule after the first from inside the previous rule's completion
        handler and then cleared the active-spawn tracking on top of it; the
        downgraded spawn took an opcode that carries no arguments, so the driver
        could not name its disk and parked. A third rule is more pressure on that
        ordering than the two that found it.
        """
        self.assertNotIn(
            b"[fs-wfs] startup args missing",
            self.session.buf,
            "a WFS driver was spawned without driver=/unit= and parked instead of "
            "mounting\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertNotIn(
            b"rule spawn armed without a kind",
            self.session.buf,
            "a rule spawn reached the dispatcher with its kind cleared, which "
            "silently drops the startup args\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_the_virtio_mount_appears_in_the_root_listing(self):
        """fs-manager routes /vwfs, which is what makes the rest reachable."""
        self._cmd("cd /", [])
        self._cmd("ls", [b"vwfs"])

    def test_reading_an_inline_file_over_virtio(self):
        """The inline read path works with a virtio disk underneath it."""
        self._cmd("cd /vwfs", [])
        self._cmd("cat hello.txt", [HELLO_TEXT])

    def test_the_two_transports_read_the_same_bytes(self):
        """One image, two mounts, identical content.

        The point of the disk adapter: the filesystem addresses a `block` class
        instance, so which controller carries the sectors must not be observable
        above it. Both the listing and a file body are checked over each mount,
        because a transport bug that corrupted data while leaving the directory
        intact would pass a listing-only check.
        """
        self._cmd("cd /wfs", [])
        self._cmd("ls", [b"docs/", b"etc/", b"hello.txt"])
        self._cat("cat /wfs/hello.txt", [HELLO_TEXT])

        self._cmd("cd /vwfs", [])
        self._cmd("ls", [b"docs/", b"etc/", b"hello.txt"])
        self._cat("cat /vwfs/hello.txt", [HELLO_TEXT])

    def test_reading_across_a_block_boundary_over_virtio(self):
        """docs/big.txt is ~11 KB, so it spans several 4096-byte blocks and is
        mapped by an extent rather than stored inline. Reading it over virtio
        crosses block boundaries on a device the extent path has not seen before.

        The first and last lines the generator wrote are both required, so a
        truncated read fails rather than passing on the head of the file.
        """
        self._cmd("cd /", [])
        self._cat(
            "cat /vwfs/docs/big.txt", [b"line 0000:", b"line 0199:"], timeout_s=60
        )

    def test_z_the_mount_survives_a_restart_of_its_disk_driver(self):
        """Runs last: it restarts the driver under /vwfs.

        Regression: 2026-11-21-wfs-hangs-on-a-dead-block-driver -- fs-wfs
        looked its disk's driver up once, at mount, and a driver that ended
        left every later read of the mount waiting on an endpoint nobody owned,
        with fs-manager's forward waiting behind it. The driver is supervised
        now, and the filesystem follows the new instance: the same mount,
        served by the same fs-wfs, reads the same bytes afterwards.

        Regression: 2026-11-22-block-transfer-lost-across-a-driver-restart --
        a read made while the driver was down, or held by it when it ended,
        failed with WASMOS_ERR_BLOCK_DEV_GONE, although the successor served
        the same disk a moment later.

        The volume is a partition, so the layer that follows the driver and
        holds its transfers is the partition manager; fs-wfs talks only to the
        partition manager and never sees the driver end. fs-wfs following a
        driver of its own is covered by test_wfs_read.c on the host and by
        test_ata_restart on x86_64, where /wfs is a whole disk.
        """
        self._cmd("cd /", [])
        self._cat(
            "cat /vwfs/docs/big.txt", [b"line 0000:", b"line 0199:"], timeout_s=60
        )

        start = self.session.send_command("svc list", timeout_s=20)
        self.assertTrue(self.session.expect_from(start, b"wamos> ", timeout_s=30))
        listing = self.session.buf[start:].decode("utf-8", errors="replace")
        # The /vwfs disk's driver, named by its slot: on aarch64 every disk is
        # virtio-blk, so "the" supervised virtio-blk unit is not unique.
        units = [line.split()[0] for line in listing.splitlines() if line.split()]
        self.assertIn(
            WFS_VIRTIO_DISK_UNIT, units, f"the disk's driver is supervised:\n{listing}"
        )
        unit = WFS_VIRTIO_DISK_UNIT
        fs_pid_before = self._pid_of("fs-wfs")
        self.assertTrue(fs_pid_before, "ps lists the fs-wfs backends")

        # Three restarts fit the supervisor's default intensity (5 ends in
        # 60 s). Each is followed at once by a read, which may catch the
        # driver down -- fs-wfs then holds the transfer and resends it to the
        # successor -- or reach the successor. The read is whole, from the
        # same fs-wfs, so nothing remounted.
        for n in range(1, 4):
            published = self.session.syslog_tail(1 << 20).count(WFS_VIRTIO_PUBLISHED)
            start = self.session.send_command(f"svc kill {unit}", timeout_s=20)
            self.assertTrue(
                self.session.expect_from(
                    start, f"svc: killing {unit}".encode(), timeout_s=30
                ),
                f"the kill was not sent.\n--- tail ---\n{self.session.tail()}\n",
            )
            self.assertTrue(self.session.expect_from(start, b"wamos> ", timeout_s=30))
            self._cat(
                "cat /vwfs/docs/big.txt", [b"line 0000:", b"line 0199:"], timeout_s=60
            )
            log = self.session.syslog_tail(1 << 20)
            self.assertGreater(
                log.count(WFS_VIRTIO_PUBLISHED),
                published,
                f"the read completed, but not on a restarted driver ({n})",
            )
        # A read made while the driver is stopped -- certainly down, where a
        # read after a kill races the restart -- is held, and completes once
        # the driver is started again.
        log = self.session.syslog_tail(1 << 20)
        holds = log.count(PARTITION_HOLD_LINE)
        self._cmd(f"svc stop {unit}", [f"svc: stopping {unit}".encode()])
        self.assertTrue(
            self.session.syslog_wait_count(f"[supervisor] {unit} stopped", 1, 30),
            f"the driver did not stop.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        start = self.session.send_command(
            "spawn cat /vwfs/a-directory-name-past-fifteen-bytes/nested/deeper/deep.txt",
            timeout_s=20,
        )
        log = self.session.syslog_wait_count(PARTITION_HOLD_LINE, holds + 1, 30)
        self.assertTrue(
            log,
            f"the read was not held.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertNotIn(
            HELD_TEXT,
            bytes(self.session.buf[start:]),
            "the read completed with no driver",
        )
        self._cmd(f"svc start {unit}", [f"svc: starting {unit}".encode()])
        self.assertTrue(
            self.session.expect_from(start, HELD_TEXT, timeout_s=60),
            f"the held read did not complete on the started driver\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self._cat("cat /vwfs/hello.txt", [HELLO_TEXT])
        self.assertEqual(self._pid_of("fs-wfs"), fs_pid_before)
        log = self.session.syslog_tail(1 << 20)
        self.assertNotIn(f"[supervisor] {unit} failed", log)
        self.assertNotIn("[supervisor] critical unit", log)

    def test_zz_writes_through_the_partition(self):
        """Runs after every read: it rewrites the files they assert.

        The write path awaits a journal barrier -- a BLOCK_IPC_FLUSH_REQ -- at
        each commit step, and on this volume every one of them crosses the
        partition manager. The disk's driver restarted in the test before this
        one, so the relay is also exercised on its successor.
        """
        self._cmd("wfs_write_smoke /vwfs", [b"wfs-write-smoke: ok"], timeout_s=120)

    def _pid_of(self, prefix: str) -> list:
        """The pids of the processes whose name starts with `prefix`, sorted."""
        start = self.session.send_command("ps", timeout_s=20)
        self.assertTrue(self.session.expect_from(start, b"wamos> ", timeout_s=30))
        out = self.session.buf[start:].decode("utf-8", errors="replace")
        return sorted(
            line.split()[0]
            for line in out.splitlines()
            if len(line.split()) > 1
            and any(c.startswith(prefix) for c in line.split()[1:])
        )


if __name__ == "__main__":
    unittest.main()

import os
import re
import shutil
import unittest

from scripts.qemu_test_framework import (
    QemuSession,
    default_config,
    default_kernel_path,
    requires_package,
)

IRQ_RX_RE = re.compile(rb"\[virtio-net\] irq rx=\d+ ethertype=(0x[0-9A-Fa-f]{4})")


@requires_package("system/drivers/virtio_net.wap")
class VirtioNetE2ETest(unittest.TestCase):
    """End-to-end virtio-net data-path test.

    The virtio-net driver, once its RX/TX virtqueues are set up over
    region_alloc'd rings, binds its device interrupt to its endpoint and
    broadcasts an ARP request for the SLIRP gateway (10.0.2.2). QEMU's user-mode network
    (default `-netdev user`) answers, and the reply is delivered via the device
    interrupt — exercising the full path: region_alloc'd rings, vring
    publish/kick, the device doorbell, TX DMA read, RX DMA write, used-ring
    completion, and IRQ-driven RX drain. Requires the default virtio-net NIC
    (do not run with WASMOS_QEMU_NIC_MODEL=none).
    """

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        kernel_src = default_kernel_path()
        kernel_dst = os.path.join(cfg.esp_dir, "kernel.elf")
        if os.path.exists(kernel_src) and os.path.isdir(cfg.esp_dir):
            try:
                shutil.copyfile(kernel_src, kernel_dst)
            except Exception:
                pass
        cls.session = QemuSession(cfg, timeout_s=150)
        cls.session.start()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def test_arp_roundtrip(self) -> None:
        assert self.session is not None
        # The driver bound its device interrupt to its endpoint. Either path
        # counts: MSI-X is the default (and then INTx is deliberately NOT routed,
        # because binding a vector disables the device's INTx), with the shared
        # line as the fallback when the device or pci-bus cannot provide vectors.
        self.assertTrue(
            self.session.expect(
                re.compile(rb"\[virtio-net\] (msix enabled|irq routed)"), timeout_s=90
            ),
            "virtio-net did not bind its device interrupt",
        )
        # TX: the driver queued the ARP request into its region_alloc'd TX ring.
        self.assertTrue(
            self.session.expect(b"[virtio-net] arp request sent", timeout_s=30),
            "virtio-net did not send the ARP request",
        )
        # RX: SLIRP's ARP reply was delivered via the device interrupt. The
        # expect waits for the whole ethertype field: serial output arrives in
        # chunks, and a match on the line's prefix alone can land before the
        # rest of the line does.
        self.assertTrue(
            self.session.expect(IRQ_RX_RE, timeout_s=30),
            "no frame delivered via the device IRQ",
        )
        # The received frame must be the ARP reply (ethertype 0x0806).
        match = IRQ_RX_RE.search(self.session.buf)
        assert match is not None
        self.assertEqual(
            match.group(1),
            b"0x0806",
            "IRQ-delivered frame was not the expected ARP reply",
        )


@requires_package("system/drivers/virtio_net.wap")
class VirtioNetLateArpReplyTest(unittest.TestCase):
    """Regression: #473. The boot ARP probe's reply reaches the driver only
    after net-stack has subscribed to RX.

    A QEMU filter-buffer on the netdev's transmit queue (frames the netdev sends
    to the guest) holds every inbound frame: its release interval is longer
    than the test, so nothing reaches the guest until the test turns the filter
    off, which flushes what it holds. The test turns it off once net-stack has
    brought eth0 up -- net-stack sends its first NETDRV_IPC_RX_POLL, and so
    subscribes, as soon as the interface is up -- so the driver drains the
    gateway's reply with a subscriber already registered. The driver still
    reports the device interrupt and the first received frame, and the frame is
    the ARP reply.

    The image's interfaces file configures eth0 statically: with DHCP, the
    held lease would keep eth0 down and the test would wait for it in vain.
    """

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        if not cfg.enable_monitor:
            raise unittest.SkipTest("needs the QMP monitor (WASMOS_QEMU_MONITOR=0)")
        kernel_src = default_kernel_path()
        kernel_dst = os.path.join(cfg.esp_dir, "kernel.elf")
        if os.path.exists(kernel_src) and os.path.isdir(cfg.esp_dir):
            try:
                shutil.copyfile(kernel_src, kernel_dst)
            except Exception:
                pass
        # interval is in microseconds (a uint32): 3600 s, far past the test.
        cfg.extra_args = tuple(cfg.extra_args) + (
            "-object",
            "filter-buffer,id=rxhold,netdev=net0,queue=tx,interval=3600000000",
        )
        cls.session = QemuSession(cfg, timeout_s=150)
        cls.session.start()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def test_arp_reply_after_rx_subscription(self) -> None:
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[virtio-net] arp request sent", timeout_s=90),
            "virtio-net did not send the ARP request",
        )
        self.assertTrue(
            self.session.expect(
                re.compile(rb"\[net-stack\] eth0 \d+\.\d+\.\d+\.\d+/\d+ ready"),
                timeout_s=60,
            ),
            "net-stack did not bring eth0 up",
        )
        self.assertNotRegex(
            self.session.buf,
            IRQ_RX_RE,
            "a frame reached the guest while the filter held inbound traffic",
        )
        assert self.session.monitor is not None
        released = self.session.monitor.hmp("qom-set rxhold status off")
        # HMP reports a failed qom-set as text, not as a QMP error.
        self.assertFalse(
            released.strip(),
            f"the filter did not release inbound traffic: {released!r}",
        )
        self.assertTrue(
            self.session.expect(IRQ_RX_RE, timeout_s=30),
            "no frame delivered via the device IRQ",
        )
        match = IRQ_RX_RE.search(self.session.buf)
        assert match is not None
        self.assertEqual(
            match.group(1),
            b"0x0806",
            "IRQ-delivered frame was not the expected ARP reply",
        )


if __name__ == "__main__":
    unittest.main()

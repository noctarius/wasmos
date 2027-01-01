"""A burst of frames crosses the net-stack / NIC-driver boundary whole
(docs/architecture/22-networking-virtio-net-and-stack.md, "Driver Frame
Transport").

Frames move between net-stack and the driver through two rings net-stack owns.
A ring that is full holds the producer back -- the frame waits in the device's
receive queue, in the socket's ring or in net-stack's pending list -- so a
burst that outruns the consumer is delayed, never dropped.

Both directions are driven by net_smoke's burst modes over a packet socket,
which reaches the driver boundary without lwIP in between:

- TX: the guest queues 64 numbered frames in one pass; a QEMU filter-dump on
  the NIC's netdev records what reached the wire, and every sequence number
  must be there, in order.
- RX: the host sends 64 UDP datagrams to a forwarded port as fast as it can;
  the guest counts the frames its packet socket receives before an "END"
  datagram the host sends once the burst has settled.

Regression: #1125 -- the packet and UDP TX drains handed each record to one of
four driver TX slots and dropped the records beyond them.
Regression: #1328 -- the driver copied received frames into an 8-frame queue
per consumer and dropped the frames a burst put beyond it.
"""

import os
import re
import socket
import struct
import sys
import tempfile
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package

ETH0_READY = re.compile(rb"\[net-stack\] eth0 \d+\.\d+\.\d+\.\d+/\d+ ready")
BURST_FRAMES = 64
BURST_ETHERTYPE = 0x88B5
# The host side of the forwarded UDP port; the guest side is GUEST_UDP_PORT.
HOST_UDP_PORT = 5597
GUEST_UDP_PORT = 7001
TX_DRAINED = b"[net-smoke] burst-tx drained"
RX_GOT = re.compile(rb"\[net-smoke\] burst-rx got=(\d+)")


def read_pcap(path):
    """The frames of a classic pcap file, as bytes objects."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 24:
        return []
    magic = struct.unpack("<I", data[:4])[0]
    endian = "<" if magic in (0xA1B2C3D4, 0xA1B23C4D) else ">"
    frames = []
    off = 24
    while off + 16 <= len(data):
        _, _, incl, _ = struct.unpack(endian + "IIII", data[off : off + 16])
        off += 16
        frames.append(data[off : off + incl])
        off += incl
    return frames


@requires_package("system/drivers/virtio_net.wap")
@requires_package("system/services/net_stack.wap")
class NetDriverBurstTest(unittest.TestCase):
    session = None
    pcap_dir = None
    pcap_path = None

    @classmethod
    def setUpClass(cls):
        cls.pcap_dir = tempfile.TemporaryDirectory(prefix="wasmos-burst-")
        cls.pcap_path = os.path.join(cls.pcap_dir.name, "net0.pcap")
        cfg = default_config()
        cfg.netdev = (
            f"user,id=net0,hostfwd=udp:127.0.0.1:{HOST_UDP_PORT}-:{GUEST_UDP_PORT}"
        )
        cfg.extra_args = tuple(cfg.extra_args) + (
            "-object",
            f"filter-dump,id=burstdump,netdev=net0,file={cls.pcap_path}",
        )
        cls.session = QemuSession(cfg, timeout_s=150)
        cls.addClassCleanup(cls._stop_session)
        cls.session.start()
        cls.session.require_prompt()
        if not cls.session.expect(ETH0_READY, timeout_s=90):
            raise RuntimeError("eth0 never came up")

    @classmethod
    def _stop_session(cls):
        cls.session.force_stop()
        cls.session.close()
        cls.pcap_dir.cleanup()

    def test_tx_burst_reaches_the_wire_whole(self):
        start = self.session.send_command(
            f"spawn /wasmos/examples/net_smoke burst-tx {BURST_FRAMES}", timeout_s=30
        )
        self.assertTrue(
            self.session.expect_from(start, TX_DRAINED, timeout_s=60),
            "net-stack did not take the burst out of the socket's TX ring",
        )
        seen = []
        deadline = time.time() + 30
        while time.time() < deadline:
            seen = []
            for frame in read_pcap(self.pcap_path):
                if (
                    len(frame) >= 18
                    and struct.unpack(">H", frame[12:14])[0] == BURST_ETHERTYPE
                ):
                    seen.append(struct.unpack(">I", frame[14:18])[0])
            if len(seen) >= BURST_FRAMES:
                break
            time.sleep(0.5)
        self.assertEqual(
            seen,
            list(range(BURST_FRAMES)),
            f"{len(seen)} of {BURST_FRAMES} burst frames reached the wire",
        )

    def test_rx_burst_reaches_the_socket_whole(self):
        start = self.session.send_command(
            f"spawn /wasmos/examples/net_smoke burst-rx {GUEST_UDP_PORT}", timeout_s=30
        )
        self.assertTrue(
            self.session.expect_from(
                start, b"[net-smoke] burst-rx ready", timeout_s=60
            ),
            "net_smoke did not open its packet socket",
        )
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            payload = bytes(range(250)) * 4
            for _ in range(BURST_FRAMES):
                sock.sendto(payload, ("127.0.0.1", HOST_UDP_PORT))
            # The end marker follows once the burst has settled, and again
            # until the guest reports, so it is not itself lost to the burst.
            got = None
            deadline = time.time() + 60
            while got is None and time.time() < deadline:
                time.sleep(1.0)
                sock.sendto(b"END", ("127.0.0.1", HOST_UDP_PORT))
                if self.session.expect_from(start, RX_GOT, timeout_s=1):
                    got = int(RX_GOT.search(self.session.buf, start).group(1))
        finally:
            sock.close()
        self.assertIsNotNone(got, "net_smoke never saw the end marker")
        self.assertEqual(
            got, BURST_FRAMES, f"{got} of {BURST_FRAMES} burst frames received"
        )


if __name__ == "__main__":
    unittest.main()

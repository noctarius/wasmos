"""TCP receive through net-stack: the window is sized for the link, and a
reader slower than the network is flow-controlled, never dropped
(docs/architecture/22-networking-virtio-net-and-stack.md, "TCP Receive Window").

The guest's net_smoke connects to a host TCP server through SLIRP (10.0.2.2 is
the host's loopback) and reads the stream the server sends; a QEMU filter-dump
on the NIC's netdev records every segment both ways.

- A fast reader: the guest's SYN offers the Ethernet MSS (1500 - 40) and its
  acknowledgements advertise a window of at least a 100 Mbit/s link's
  bandwidth-delay product at a 5 ms round trip (62,500 bytes), and every byte
  arrives.
- A slow reader with a receive ring far smaller than that window: every byte
  arrives, and SLIRP never retransmits a segment -- net-stack advertised only
  the room it had, so nothing it was sent was refused and dropped.

Regression: #1329 -- lwIP's 2,144-byte default window held bulk receive to
one segment per round trip, and a window larger than the client's ring made
net-stack refuse segments the ring could not take, which lwIP dropped and the
peer retransmitted after a timeout.
"""

import os
import re
import socket
import struct
import sys
import tempfile
import threading
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
TESTS = os.path.dirname(os.path.abspath(__file__))
for path in (ROOT, SCRIPTS, TESTS):
    if path not in sys.path:
        sys.path.insert(0, path)

from qemu_test_framework import QemuSession, default_config, requires_package
from test_net_driver_burst import read_pcap

ETH0_READY = re.compile(rb"\[net-stack\] eth0 \d+\.\d+\.\d+\.\d+/\d+ ready")
SINK_GOT = re.compile(rb"\[net-smoke\] tcp-sink got=(\d+)")
SINK_FAILED = re.compile(rb"\[net-smoke\] tcp-sink [a-z]+ failed[^\n]*")
SINK_END = re.compile(rb"\[net-smoke\] tcp-sink (got=\d+|[a-z]+ failed)")
GUEST_IP = bytes([10, 0, 2, 15])
ETHERNET_MSS = 1500 - 40
# 100 Mbit/s (12,500 bytes/ms) times a 5 ms round trip.
WINDOW_FLOOR = 62500
FAST_BYTES = 4 << 20
SLOW_BYTES = 512 << 10
# net_smoke reads 1 KiB per sleep into a 16 KiB ring: far slower than SLIRP.
SLOW_DELAY_MS = 4


def tcp_segments(frames, port):
    """(from_guest, seq, length, window, syn, options) of each IPv4/TCP
    segment between the guest and host `port`, in capture order."""
    out = []
    for f in frames:
        if len(f) < 14 + 20 + 20 or f[12:14] != b"\x08\x00" or f[23] != 6:
            continue
        ihl = (f[14] & 0x0F) * 4
        total = struct.unpack(">H", f[16:18])[0]
        t = 14 + ihl
        sport, dport, seq = struct.unpack(">HHI", f[t : t + 8])
        if port not in (sport, dport):
            continue
        doff = (f[t + 12] >> 4) * 4
        flags = f[t + 13]
        window = struct.unpack(">H", f[t + 14 : t + 16])[0]
        length = total - ihl - doff
        out.append(
            (
                f[26:30] == GUEST_IP,
                seq,
                length,
                window,
                bool(flags & 0x02),
                f[t + 20 : t + doff],
            )
        )
    return out


def syn_mss(options):
    """The MSS a TCP options field carries, or None."""
    i = 0
    while i < len(options):
        kind = options[i]
        if kind == 0:
            break
        if kind == 1:
            i += 1
            continue
        if i + 1 >= len(options):
            break
        size = options[i + 1]
        if kind == 2 and size == 4:
            return struct.unpack(">H", options[i + 2 : i + 4])[0]
        i += max(size, 2)
    return None


def retransmissions(segments):
    """Host-to-guest data segments that carry no byte beyond what the host
    had already sent."""
    highest = None
    count = 0
    for from_guest, seq, length, _, syn, _ in segments:
        if from_guest or length <= 0 or syn:
            continue
        end = (seq + length) % (1 << 32)
        if highest is not None:
            ahead = (end - highest) % (1 << 32)
            if ahead == 0 or ahead >= (1 << 31):
                count += 1
                continue
        highest = end
    return count


class _Server:
    """A host TCP server that sends `size` bytes to the first client, then
    closes."""

    def __init__(self, size):
        self.size = size
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(1)
        self.port = self.sock.getsockname()[1]
        self.sent = 0
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self):
        self.sock.settimeout(120)
        try:
            conn, _ = self.sock.accept()
        except OSError:
            return
        with conn:
            block = bytes(range(256)) * 256
            while self.sent < self.size:
                n = min(len(block), self.size - self.sent)
                conn.sendall(block[:n])
                self.sent += n

    def close(self):
        self.sock.close()
        self.thread.join(timeout=5)


@requires_package("system/drivers/virtio_net.wap")
@requires_package("system/services/net_stack.wap")
class NetStackTcpWindowTest(unittest.TestCase):
    session = None
    pcap_dir = None
    pcap_path = None

    @classmethod
    def setUpClass(cls):
        cls.pcap_dir = tempfile.TemporaryDirectory(prefix="wasmos-tcpwnd-")
        cls.pcap_path = os.path.join(cls.pcap_dir.name, "net0.pcap")
        cfg = default_config()
        cfg.netdev = "user,id=net0"
        cfg.extra_args = tuple(cfg.extra_args) + (
            "-object",
            f"filter-dump,id=tcpwnd,netdev=net0,file={cls.pcap_path}",
        )
        cls.session = QemuSession(cfg, timeout_s=240)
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

    def _sink(self, size, delay_ms):
        """Run net_smoke's sink against a fresh server; return (bytes the
        guest read, the segments of that connection)."""
        server = _Server(size)
        try:
            start = self.session.send_command(
                f"spawn /wasmos/examples/net_smoke tcp-sink {server.port} {delay_ms}",
                timeout_s=30,
            )
            self.session.expect_from(start, SINK_END, timeout_s=180)
        finally:
            server.close()
        tail = self.session.buf[start:]
        failed = SINK_FAILED.search(tail)
        if failed:
            self.fail(failed.group(0).decode(errors="replace"))
        m = SINK_GOT.search(tail)
        got = int(m.group(1)) if m else None
        self.assertIsNotNone(got, "net_smoke never reached the end of the stream")
        time.sleep(1.0)  # the capture trails the guest's console
        return got, tcp_segments(read_pcap(self.pcap_path), server.port)

    def test_a_window_is_sized_for_the_link(self):
        got, segments = self._sink(FAST_BYTES, 0)
        self.assertEqual(got, FAST_BYTES, "bytes lost on the way to the reader")
        syns = [s for s in segments if s[0] and s[4]]
        self.assertTrue(syns, "no SYN from the guest in the capture")
        self.assertEqual(syn_mss(syns[0][5]), ETHERNET_MSS, "the guest's SYN MSS")
        widest = max(s[3] for s in segments if s[0])
        self.assertGreaterEqual(
            widest,
            WINDOW_FLOOR,
            f"the guest never advertised more than {widest} bytes of window",
        )

    def test_b_slow_reader_is_flow_controlled(self):
        got, segments = self._sink(SLOW_BYTES, SLOW_DELAY_MS)
        self.assertEqual(got, SLOW_BYTES, "bytes lost on the way to the reader")
        self.assertEqual(
            retransmissions(segments),
            0,
            "SLIRP retransmitted: net-stack dropped segments its window admitted",
        )


if __name__ == "__main__":
    unittest.main()

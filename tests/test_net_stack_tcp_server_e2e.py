import os
import re
import shutil
import socket
import unittest

from scripts.qemu_test_framework import (
    QemuSession,
    default_config,
    default_kernel_path,
    requires_package,
)

# Host port forwarded by QEMU SLIRP into the guest listener (10.0.2.15:5571).
HOST_PORT = 5570
GUEST_PORT = 5571
# The same for the server's `close` mode (CLOSE_LISTEN_PORT in the example).
# test_net_stack_driver_restart_e2e.py forwards 5572.
CLOSE_HOST_PORT = 5574
CLOSE_GUEST_PORT = 5573
# The same for the server's `linger` mode (LINGER_LISTEN_PORT in the example).
LINGER_HOST_PORT = 5576
LINGER_GUEST_PORT = 5575
# LINGER_STREAM_BYTES and linger_byte in the example: the stream the `linger`
# mode writes into its TX ring before it closes.
LINGER_STREAM = bytes(((i * 7 + (i >> 8)) & 0xFF) for i in range(16384))
PAYLOAD = b"wasmos-tcp-srv"
# One `lsipc` endpoint line: id, owner pid, owner name, kind, queued, blocked
# receivers, select watch, refused sends, peer count.
LSIPC_LINE = re.compile(
    rb"^(\d+)\s+(\d+)\s+(\S+)\s+(msg|note)\s+(\d+)\s+(\d+)\s+(yes|no)\s+(\d+)\s+(\d+)\s*$",
    re.M,
)


@requires_package("system/drivers/virtio_net.wap")
class NetStackTcpServerE2ETest(unittest.TestCase):
    """Exercise a guest TCP listener/accept: the host connects in via SLIRP
    hostfwd, and net-stack pairs the connection with a posted accept slot."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        # Forward host 127.0.0.1:HOST_PORT -> guest 10.0.2.15:GUEST_PORT so the
        # host can initiate the connection into the guest listener.
        cfg.netdev = (
            f"user,id=net0,hostfwd=tcp:127.0.0.1:{HOST_PORT}-10.0.2.15:{GUEST_PORT}"
            f",hostfwd=tcp:127.0.0.1:{CLOSE_HOST_PORT}-10.0.2.15:{CLOSE_GUEST_PORT}"
            f",hostfwd=tcp:127.0.0.1:{LINGER_HOST_PORT}-10.0.2.15:{LINGER_GUEST_PORT}"
        )
        kernel_src = default_kernel_path()
        kernel_dst = os.path.join(cfg.esp_dir, "kernel.elf")
        if os.path.exists(kernel_src) and os.path.isdir(cfg.esp_dir):
            shutil.copyfile(kernel_src, kernel_dst)
        cls.session = QemuSession(cfg, timeout_s=150)
        cls.session.start()
        cls.session.require_prompt(timeout_s=120)

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()

    def _lsipc(self) -> bytes:
        assert self.session is not None
        start = self.session.send_command("lsipc", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, b"endpoint(s)", timeout_s=30),
            f"lsipc did not finish.\n--- tail ---\n{self.session.tail()}\n",
        )
        return bytes(self.session.buf[start:])

    def _server_pids(self) -> set:
        """Pids of every process named net-tcp-srv that owns an endpoint."""
        return {
            line[1]
            for line in LSIPC_LINE.findall(self._lsipc())
            if line[2] == b"net-tcp-srv"
        }

    def _assert_server_parked_on_its_loop(self, earlier: set) -> None:
        """`earlier` holds the pids of net-tcp-srv processes that existed
        before this server was spawned (the class's other test runs one); their
        endpoints are not this server's."""
        listing = self._lsipc()
        server = [
            line
            for line in LSIPC_LINE.findall(listing)
            if line[2] == b"net-tcp-srv" and line[1] not in earlier
        ]
        self.assertTrue(
            server, f"no endpoint of the server is listed.\n{listing[-3000:]!r}"
        )
        # WAIT 0 alone also holds for a thread spinning on try-receive. SEL
        # yes says an endpoint is watched by a select set: the loop's
        # endpoint, which a parked poll waits on. (The process owns one more
        # endpoint, created at startup and never received from.)
        watched = [line for line in server if line[6] == b"yes"]
        self.assertTrue(
            watched,
            "no endpoint of the server is in a select set, so nothing parks on it: "
            f"its event loop has no select set to wait on.\n{listing[-3000:]!r}",
        )
        blocked = [line for line in server if int(line[5]) != 0]
        self.assertEqual(
            blocked,
            [],
            "the server awaits its deferred ACCEPT reply as a future on its event "
            "loop, parked on the loop's select set; a thread blocked in a receive "
            f"on its reply endpoint serves nothing else.\n{listing[-3000:]!r}",
        )

    def test_tcp_server_accepts_and_echoes(self) -> None:
        """Regression: #673

        While the posted ACCEPT is outstanding the server's endpoints have no
        blocked receiver: the deferred reply settles a future on its event
        loop. Then the host connects in and the segment is echoed back.
        """
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[net-stack] eth0 10.0.2.15/24 ready", timeout_s=90)
        )
        # Every marker is searched from this server's spawn on, and only its
        # own endpoints are judged: the class's other test runs the same
        # server first.
        earlier = self._server_pids()
        start = self.session.send_command("spawn /wasmos/examples/net_tcp_server")
        self.assertTrue(
            self.session.expect_from(start, b"[net-tcp-srv] listening", timeout_s=60),
            "server did not reach the listening state",
        )
        self._assert_server_parked_on_its_loop(earlier)
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as client:
            client.settimeout(60)
            client.connect(("127.0.0.1", HOST_PORT))
            self.assertTrue(
                self.session.expect_from(
                    start, b"[net-tcp-srv] accepted", timeout_s=60
                ),
                "net-stack did not pair the connection with the accept slot",
            )
            client.sendall(PAYLOAD)
            echoed = b""
            while len(echoed) < len(PAYLOAD):
                chunk = client.recv(len(PAYLOAD) - len(echoed))
                if not chunk:
                    break
                echoed += chunk
            self.assertEqual(echoed, PAYLOAD, "guest did not echo the payload back")
        self.assertTrue(
            self.session.expect_from(start, b"[net-tcp-srv] echoed", timeout_s=60),
            "server did not report echoing the segment",
        )

    def test_close_right_after_a_write_delivers_the_write(self) -> None:
        """Regression: #1106

        The server writes the echo into its TX ring and closes the socket at
        once, without ringing net-stack's TX doorbell, so nothing but the
        NET_IPC_CLOSE can drain the ring. (A client that rings and then closes
        has both pending when net-stack wakes, and net-stack serves its
        request queue before it takes the doorbell.) The close hands the
        ring's bytes to lwIP before it closes the pcb, so the host reads the
        whole echo and then the FIN.
        """
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[net-stack] eth0 10.0.2.15/24 ready", timeout_s=90)
        )
        start = self.session.send_command("spawn /wasmos/examples/net_tcp_server close")
        self.assertTrue(
            self.session.expect_from(start, b"[net-tcp-srv] listening", timeout_s=60),
            "server did not reach the listening state",
        )
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as client:
            client.settimeout(60)
            client.connect(("127.0.0.1", CLOSE_HOST_PORT))
            self.assertTrue(
                self.session.expect_from(
                    start, b"[net-tcp-srv] accepted", timeout_s=60
                ),
                "net-stack did not pair the connection with the accept slot",
            )
            client.sendall(PAYLOAD)
            self.assertTrue(
                self.session.expect_from(start, b"[net-tcp-srv] closed", timeout_s=60),
                f"server did not close the accepted socket.\n{self.session.tail()}",
            )
            received = b""
            while True:
                chunk = client.recv(256)
                if not chunk:
                    break
                received += chunk
            self.assertEqual(
                received,
                PAYLOAD,
                "the peer did not receive the bytes written right before the close: "
                "NET_IPC_CLOSE closed the pcb without draining the TX ring",
            )

    def test_close_delivers_a_stream_larger_than_the_send_buffer(self) -> None:
        """Regression: #1107

        The server fills a 16 KiB TX ring and closes the socket at once,
        without ringing net-stack's TX doorbell, then stays alive until
        net-stack has taken the whole ring. One drain hands lwIP at most its
        free send buffer (TCP_SND_BUF, 2144 bytes), so the rest reaches the
        peer only if net-stack keeps draining the ring after the close as lwIP
        frees send buffer, and queues the FIN behind the last byte. A close
        that drains once and then closes the pcb and drops the ring delivers
        the first 2144 bytes and a FIN: the peer sees a clean end of a
        truncated stream.
        """
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[net-stack] eth0 10.0.2.15/24 ready", timeout_s=90)
        )
        start = self.session.send_command(
            "spawn /wasmos/examples/net_tcp_server linger"
        )
        self.assertTrue(
            self.session.expect_from(start, b"[net-tcp-srv] listening", timeout_s=60),
            "server did not reach the listening state",
        )
        received = b""
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as client:
            client.settimeout(60)
            client.connect(("127.0.0.1", LINGER_HOST_PORT))
            try:
                while True:
                    chunk = client.recv(4096)
                    if not chunk:
                        break
                    received += chunk
            except ConnectionResetError:
                self.fail(
                    f"the connection was reset after {len(received)} of "
                    f"{len(LINGER_STREAM)} bytes: the close aborted it instead of "
                    f"sending the ring and a FIN.\n{self.session.tail()}"
                )
        self.assertEqual(
            len(received),
            len(LINGER_STREAM),
            f"the peer received {len(received)} of {len(LINGER_STREAM)} bytes and "
            "then the FIN: NET_IPC_CLOSE dropped the TX ring bytes lwIP's send "
            f"buffer could not take.\n{self.session.tail()}",
        )
        self.assertEqual(received, LINGER_STREAM, "the stream arrived corrupted")
        self.assertTrue(
            self.session.expect_from(start, b"[net-tcp-srv] drained", timeout_s=30),
            f"the server did not see net-stack take the whole ring.\n{self.session.tail()}",
        )


if __name__ == "__main__":
    unittest.main()

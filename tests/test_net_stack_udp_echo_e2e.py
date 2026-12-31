import os
import re
import shutil
import socket
import threading
import unittest

from scripts.qemu_test_framework import (
    QemuSession,
    default_config,
    default_kernel_path,
    requires_package,
)

# One `lsipc` endpoint line: id, owner pid, owner name, kind, queued, blocked
# receivers, select watch, refused sends, peer count.
LSIPC_LINE = re.compile(
    rb"^(\d+)\s+(\d+)\s+(\S+)\s+(msg|note)\s+(\d+)\s+(\d+)\s+(yes|no)\s+(\d+)\s+(\d+)\s*$",
    re.M,
)


@requires_package("system/drivers/virtio_net.wap")
class NetStackUdpEchoE2ETest(unittest.TestCase):
    """Exercise UDP socket rings through net-stack and the QEMU SLIRP gateway."""

    session: QemuSession | None = None
    echo_socket: socket.socket | None = None
    echo_thread: threading.Thread | None = None
    # Set by the echo thread once the guest's datagram has arrived; the thread
    # holds the echo back until `echo_release` is set.
    datagram_seen = threading.Event()
    echo_release = threading.Event()

    @classmethod
    def setUpClass(cls) -> None:
        cls.echo_socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        cls.echo_socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        # Bound before the guest boots, so the port is taken before anything
        # else can claim it. The receive deadline is armed only when the echo
        # starts (_start_echo): a deadline counted from here would include the
        # boot, and a boot that took longer would leave the guest's datagram
        # queued on the socket with nobody to read it (#771).
        cls.echo_socket.bind(("0.0.0.0", 5555))
        cfg = default_config()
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
        if cls.echo_socket:
            cls.echo_socket.close()
        cls.echo_release.set()
        if cls.echo_thread:
            cls.echo_thread.join(timeout=1)

    @classmethod
    def _start_echo(cls) -> None:
        """Receive one datagram within 60 s and echo it once released."""
        assert cls.echo_socket is not None
        cls.echo_socket.settimeout(60)

        def echo() -> None:
            assert cls.echo_socket is not None
            try:
                data, peer = cls.echo_socket.recvfrom(2048)
                cls.datagram_seen.set()
                cls.echo_release.wait(timeout=60)
                cls.echo_socket.sendto(data, peer)
            except OSError:
                pass

        cls.echo_thread = threading.Thread(target=echo, daemon=True)
        cls.echo_thread.start()

    def _assert_client_parked_on_its_loop(self) -> None:
        assert self.session is not None
        start = self.session.send_command("lsipc", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, b"endpoint(s)", timeout_s=30),
            f"lsipc did not finish.\n--- tail ---\n{self.session.tail()}\n",
        )
        listing = bytes(self.session.buf[start:])
        client = [
            line for line in LSIPC_LINE.findall(listing) if line[2] == b"net-udp-echo"
        ]
        self.assertTrue(
            client, f"no endpoint of the client is listed.\n{listing[-3000:]!r}"
        )
        # WAIT 0 alone also holds for a thread spinning on try-receive. SEL
        # yes says an endpoint is watched by a select set: the loop's
        # endpoint, which a parked poll waits on. (The process owns one more
        # endpoint, created at startup and never received from.)
        watched = [line for line in client if line[6] == b"yes"]
        self.assertTrue(
            watched,
            "no endpoint of the client is in a select set, so nothing parks on it: "
            f"its event loop has no select set to wait on.\n{listing[-3000:]!r}",
        )
        blocked = [line for line in client if int(line[5]) != 0]
        self.assertEqual(
            blocked,
            [],
            "the client awaits the echo's NET_IPC_RX_NOTIFY on its event loop, "
            "parked on the loop's select set; a thread blocked in a receive on "
            f"its endpoint serves nothing else.\n{listing[-3000:]!r}",
        )

    def test_udp_echo_via_socket_rings(self) -> None:
        """Regression: #673, #771

        While the echo is held back on the host, the client's endpoints have
        no blocked receiver: it waits for the RX doorbell on its event loop.
        Once released, the echo arrives through the RX ring. The host's echo
        server gives the guest 60 s from the spawn, however long the boot
        before it took.
        """
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[net-stack] eth0 10.0.2.15/24 ready", timeout_s=90)
        )
        self._start_echo()
        self.session.send("spawn /wasmos/examples/net_udp_echo")
        self.assertTrue(
            self.datagram_seen.wait(timeout=60),
            f"the guest's datagram did not reach the host.\n{self.session.tail()}",
        )
        self._assert_client_parked_on_its_loop()
        self.echo_release.set()
        self.assertTrue(
            self.session.expect(b"[net-udp-echo] echo ok", timeout_s=60),
            "UDP echo did not traverse the socket TX/RX rings through SLIRP",
        )


if __name__ == "__main__":
    unittest.main()

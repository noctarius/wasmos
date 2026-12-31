import os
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


@requires_package("system/drivers/virtio_net.wap")
class NetStackTcpEchoE2ETest(unittest.TestCase):
    """Exercise TCP socket rings through net-stack and the QEMU SLIRP gateway."""

    session: QemuSession | None = None
    echo_socket: socket.socket | None = None
    echo_thread: threading.Thread | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.echo_socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        cls.echo_socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        cls.echo_socket.bind(("0.0.0.0", 5556))
        # Bound and listening before the guest boots, so the port is taken
        # before anything else can claim it. The accept deadline is armed only
        # when the echo starts (_start_echo): a deadline counted from here
        # would include the boot, and a boot that took longer would leave the
        # guest's connect completed by the listen backlog with nobody to read
        # it (#741).
        cls.echo_socket.listen(1)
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
        if cls.echo_thread:
            cls.echo_thread.join(timeout=1)

    @classmethod
    def _start_echo(cls) -> None:
        """Serve one connection: accept within 60 s, then echo what arrives."""
        assert cls.echo_socket is not None
        cls.echo_socket.settimeout(60)

        def echo() -> None:
            assert cls.echo_socket is not None
            try:
                conn, _ = cls.echo_socket.accept()
                with conn:
                    conn.settimeout(60)
                    data = conn.recv(2048)
                    if data:
                        conn.sendall(data)
            except OSError:
                pass

        cls.echo_thread = threading.Thread(target=echo, daemon=True)
        cls.echo_thread.start()

    def test_tcp_echo_via_socket_rings(self) -> None:
        """Regression: #741

        The host's echo server gives the guest 60 s from the spawn, however
        long the boot before it took.
        """
        assert self.session is not None
        self.assertTrue(
            self.session.expect(b"[net-stack] eth0 10.0.2.15/24 ready", timeout_s=90)
        )
        self._start_echo()
        self.session.send("spawn /wasmos/examples/net_tcp_echo")
        self.assertTrue(
            self.session.expect(b"[net-tcp-echo] connected", timeout_s=60),
            "TCP handshake did not complete through net-stack and SLIRP",
        )
        self.assertTrue(
            self.session.expect(b"[net-tcp-echo] echo ok", timeout_s=60),
            "TCP echo did not traverse the socket TX/RX rings through SLIRP",
        )


if __name__ == "__main__":
    unittest.main()

"""virtio console named ports: what the host sends comes back.

The virtio console driver (src/drivers/char/virtio_serial) negotiates
VIRTIO_CONSOLE_F_MULTIPORT, learns the device's ports over the control queues,
and serves the named-port protocol (VIRTIO_SERIAL_IPC_*,
docs/architecture/21-virtual-input-testing-via-virtio-serial.md). The session
adds a named port, `wasmos.test.echo`, beside the kernel-log console on the
same virtio-serial bus, with a host Unix socket as its host side. The guest
client is examples/c/vserial_echo, run as a unit so that its lines land in the
kernel log:

- an OPEN of a name no port carries is refused with NO_SUCH_PORT, and an OPEN of
  the named port succeeds with its host side reported closed;
- a WRITE while the host side is closed is refused with NOT_CONNECTED;
- once the host connects, every byte it sends is read by the client and written
  back, so the host reads it again;
- a client that ends has its port closed for it: a second client opens the same
  port, now with its host side reported open, and echoes too.

The kernel log keeps flowing on port 0 throughout, from the first boot line.
The checks run twice: on the default bus, whose receive queues interrupt on an
MSI-X vector, and on a bus with no MSI-X table, where the driver routes and
acknowledges its INTx line.

A third class boots the bus with max_ports=1, a device that offers no
MULTIPORT: the kernel log is unchanged and an OPEN is refused with NO_MULTIPORT.
"""

import os
import socket
import sys
import time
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
)  # noqa: E402

PROMPT = b"wamos> "
PORT = "wasmos.test.echo"
ECHO = "/boot/examples/vserial_echo.wap"
UNIT = "vserial-echo"
DRIVER_LINE = "[virtio-serial] kernel log on virtio console"


class _Session:
    """One booted session per class, with helpers reading the kernel log."""

    session: QemuSession | None = None

    @classmethod
    def _boot(cls, cfg) -> None:
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def _syslog(self) -> str:
        assert self.session is not None
        return self.session.syslog_tail(1 << 22)

    def _wait_line(
        self, needle: str, count: int, why: str, timeout_s: float = 30
    ) -> str:
        assert self.session is not None
        log = self.session.syslog_wait_count(needle, count, timeout_s)
        if not log:
            self.fail(f"{why}\n--- syslog ---\n{self.session.syslog_tail(8192)}\n")
        return log

    def _run(self, cmd: str, timeout_s: int = 30) -> bytes:
        assert self.session is not None
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(f"no prompt after {cmd!r}\n--- tail ---\n{self.session.tail()}\n")
        return self.session.buf[start:]

    def _submit_echo(self) -> None:
        out = self._run(f"svc submit {UNIT} {ECHO} restart=never -- {PORT}")
        self.assertIn(f"svc: {UNIT} accepted".encode(), out, f"svc submit\n{out!r}")


class _NamedPortChecks(_Session):
    """The named-port contract, on the interrupt kind `irq` names."""

    host: socket.socket | None = None
    bus_props: tuple = ()
    irq = ""

    @classmethod
    def setUpClass(cls) -> None:
        cls._boot(cls._config())

    @classmethod
    def _config(cls):
        return replace(
            default_config(), vserial_ports=(PORT,), vserial_bus_props=cls.bus_props
        )

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.host:
            cls.host.close()
            cls.host = None
        super().tearDownClass()

    def _connect(self) -> socket.socket:
        assert self.session is not None
        path = self.session.vserial_socket(PORT)
        deadline = time.monotonic() + 10
        while True:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                sock.connect(path)
                sock.settimeout(1.0)
                return sock
            except OSError:
                sock.close()
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.2)

    def _echo(self, sock: socket.socket, payload: bytes) -> None:
        """Sends `payload` from the host and reads it back."""
        sock.sendall(payload)
        got = b""
        deadline = time.monotonic() + 30
        while len(got) < len(payload) and time.monotonic() < deadline:
            try:
                chunk = sock.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                break
            got += chunk
        self.assertEqual(
            got,
            payload,
            f"the port did not echo what the host sent\n--- syslog ---\n"
            f"{self._syslog()[-8192:]}\n",
        )

    def test_1_the_console_still_carries_the_kernel_log(self) -> None:
        log = self._wait_line(DRIVER_LINE, 1, "virtio_serial did not come up")
        self.assertIn("[kernel] kmain", log, "the replay lost the start of the boot")
        line = log[log.index(DRIVER_LINE) :].split("\n", 1)[0]
        self.assertIn(" multiport", line, f"MULTIPORT was not negotiated: {line!r}")
        self.assertIn(
            f" irq={self.irq} ", line, f"not on its {self.irq} path: {line!r}"
        )

    def test_2_host_bytes_come_back(self) -> None:
        self._submit_echo()
        self._wait_line(
            "vserial-echo: unknown port refused",
            1,
            "an OPEN of a name no port carries was not refused with NO_SUCH_PORT",
        )
        self._wait_line(
            "vserial-echo: open ok host=0",
            1,
            "the named port did not open, or reported its host side open",
        )
        self._wait_line(
            "vserial-echo: write refused, host not connected",
            1,
            "a WRITE with the host side closed was not refused with NOT_CONNECTED",
        )
        type(self).host = self._connect()
        self._echo(self.host, b"hello from the host\n")
        # More than one receive buffer's worth (1 KiB), in one send.
        self._echo(self.host, bytes(range(32, 127)) * 40 + b"\n")
        self.assertNotIn("vserial-echo: read failed", self._syslog())
        self.assertNotIn("vserial-echo: write failed", self._syslog())

    def test_3_an_ended_client_releases_its_port(self) -> None:
        if not self.host:
            self.skipTest("needs the host connection of test_2")
        opened = self._syslog().count("vserial-echo: open ok")
        self._run(f"svc retract {UNIT}")
        # Logged once the process has ended, so its hangup is on its way to
        # the driver ahead of the next client's OPEN.
        self._wait_line(
            f"[supervisor] {UNIT} retracted\n", 1, "the unit did not end", 30
        )
        self._submit_echo()
        self._wait_line(
            "vserial-echo: open ok host=1",
            1,
            "a second client could not open the port its ended predecessor held, "
            "or the host side was not reported open",
        )
        self.assertGreater(self._syslog().count("vserial-echo: open ok"), opened)
        self._echo(self.host, b"second client\n")


@requires_package("system/drivers/virtio_serial.wap", "examples/vserial_echo.wap")
class VirtioSerialMsixTests(_NamedPortChecks, unittest.TestCase):
    """The default bus: the receive queues interrupt on an MSI-X vector."""

    irq = "msi-x"


@requires_package("system/drivers/virtio_serial.wap", "examples/vserial_echo.wap")
class VirtioSerialIntxTests(_NamedPortChecks, unittest.TestCase):
    """A bus with no MSI-X table (vectors=0): the driver routes its INTx line
    and acknowledges every assertion. The entropy device is put on INTx too, so
    a line shared with another routed driver re-fires for that driver if this
    one leaves an assertion unacknowledged."""

    bus_props = ("vectors=0",)
    irq = "intx"

    @classmethod
    def _config(cls):
        return replace(super()._config(), rng_device="virtio-rng-pci,vectors=0")


@requires_package("system/drivers/virtio_serial.wap", "examples/vserial_echo.wap")
class VirtioSerialSinglePortTests(_Session, unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._boot(replace(default_config(), vserial_bus_props=("max_ports=1",)))

    def test_kernel_log_without_multiport(self) -> None:
        log = self._wait_line(DRIVER_LINE, 1, "virtio_serial did not come up")
        self.assertIn("[kernel] kmain", log, "the replay lost the start of the boot")
        line = log[log.index(DRIVER_LINE) :].split("\n", 1)[0]
        self.assertNotIn(
            " multiport", line, f"MULTIPORT on a single-port bus: {line!r}"
        )

    def test_open_is_refused_without_multiport(self) -> None:
        self._submit_echo()
        self._wait_line(
            "vserial-echo: no multiport",
            1,
            "an OPEN on a device without MULTIPORT was not refused with NO_MULTIPORT",
        )


if __name__ == "__main__":
    unittest.main()

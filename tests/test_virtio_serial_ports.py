"""virtio console named ports: what the host sends comes back.

The virtio console driver (src/drivers/char/virtio_serial) negotiates
VIRTIO_CONSOLE_F_MULTIPORT, learns the device's ports over the control queues,
and serves the named-port protocol (VIRTIO_SERIAL_IPC_*,
docs/architecture/21-virtual-input-testing-via-virtio-serial.md). The session
adds named ports beside the kernel-log console on the same virtio-serial bus,
each with a host Unix socket as its host side. The guest client is
examples/c/vserial_echo, run as units so that their lines land in the kernel
log:

- the driver answers the console's CONSOLE_PORT with PORT_OPEN(1) (virtio 1.2
  §5.3.6.2): the console device's last VSERPORT_CHANGE event says open;
- an OPEN of a name no port carries is refused with NO_SUCH_PORT, and an OPEN of
  the named port succeeds with its host side reported closed;
- a WRITE while the host side is closed is refused with NOT_CONNECTED;
- a CLOSE answers the READ waiting on the handle with CLOSED, and the port opens
  again, its guest side open for the device;
- once the host connects, every byte it sends is read by the client and written
  back, so the host reads it again;
- a client that ends has its port closed for it: a second client opens the same
  port, now with its host side reported open, and echoes too;
- a port the device removes answers its client's READ with PORT_REMOVED; once
  the device adds it back the old handle names nothing and the client opens the
  new port by name and echoes;
- an answer the driver sends while the client's queue is full reaches the
  client once it drains the queue;
- two ports whose host sides stop reading hold back their own WRITEs only: the
  kernel log keeps flowing, and every byte arrives once the hosts read.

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
FULL_PORT = "wasmos.test.full"
FLOOD_PORTS = ("wasmos.test.flood1", "wasmos.test.flood2")
PORTS = (PORT, FULL_PORT) + FLOOD_PORTS
ECHO = "/examples/probes/vserial_echo.wap"
UNIT = "vserial-echo"
DRIVER_LINE = "[virtio-serial] kernel log on virtio console"
# More than the host socket, QEMU and the port's transmit buffers hold together,
# so a host that does not read stops the WRITEs.
FLOOD_BYTES = 256 * 1024


def say(port: str, what: str) -> str:
    """A line vserial_echo prints for `port`."""
    return f"vserial-echo {port}: {what}"


def flood_pattern(n: int) -> bytes:
    return bytes(i % 251 for i in range(n))


class _Session:
    """One booted session per class, with helpers reading the kernel log."""

    session: QemuSession | None = None

    @classmethod
    def _boot(cls, cfg) -> None:
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def _base_config(cls):
        # The named ports sit on the kernel-log port's bus, which only the
        # virtio kernel-log port adds (WASMOS_QEMU_KLOG_PORT may say com2).
        return replace(default_config(), klog_port="virtio", enable_monitor=True)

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

    def _submit(self, unit: str, *args: str) -> None:
        out = self._run(f"svc submit {unit} {ECHO} restart=never -- {' '.join(args)}")
        self.assertIn(f"svc: {unit} accepted".encode(), out, f"svc submit\n{out!r}")


class _NamedPortChecks(_Session):
    """The named-port contract, on the interrupt kind `irq` names."""

    hosts: dict = {}
    bus_props: tuple = ()
    irq = ""

    @classmethod
    def setUpClass(cls) -> None:
        cls.hosts = {}
        cls._boot(cls._config())

    @classmethod
    def _config(cls):
        return replace(
            cls._base_config(), vserial_ports=PORTS, vserial_bus_props=cls.bus_props
        )

    @classmethod
    def tearDownClass(cls) -> None:
        for sock in cls.hosts.values():
            sock.close()
        cls.hosts = {}
        super().tearDownClass()

    def _connect(self, port: str) -> socket.socket:
        assert self.session is not None
        path = self.session.vserial_socket(port)
        deadline = time.monotonic() + 10
        while True:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                sock.connect(path)
                sock.settimeout(1.0)
                self.hosts[port] = sock
                return sock
            except OSError:
                sock.close()
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.2)

    def _read_exactly(self, sock: socket.socket, n: int, timeout_s: float) -> bytes:
        got = b""
        deadline = time.monotonic() + timeout_s
        while len(got) < n and time.monotonic() < deadline:
            try:
                chunk = sock.recv(min(65536, n - len(got)))
            except socket.timeout:
                continue
            if not chunk:
                break
            got += chunk
        return got

    def _echo(self, sock: socket.socket, payload: bytes) -> None:
        """Sends `payload` from the host and reads it back."""
        sock.sendall(payload)
        got = self._read_exactly(sock, len(payload), 30)
        self.assertEqual(
            got,
            payload,
            f"the port did not echo what the host sent\n--- syslog ---\n"
            f"{self._syslog()[-8192:]}\n",
        )

    def _guest_side(self, device_id: str, timeout_s: float = 10):
        """The guest-side state QEMU last reported for `device_id`
        (VSERPORT_CHANGE), once it has stayed the same for over a second: QEMU
        sends at most one such event per second per device and holds back the
        rest, and the firmware's own virtio-serial driver reports its open and
        close before ours. None when there is no event."""
        assert self.session is not None and self.session.monitor is not None
        deadline = time.monotonic() + timeout_s
        last, since = None, time.monotonic()
        while True:
            states = [
                e["data"]["open"]
                for e in self.session.monitor.poll_events()
                if e.get("event") == "VSERPORT_CHANGE" and e["data"]["id"] == device_id
            ]
            now_state = states[-1] if states else None
            if now_state != last:
                last, since = now_state, time.monotonic()
            if time.monotonic() - since > 1.5 or time.monotonic() >= deadline:
                return last
            time.sleep(0.25)

    def test_1_the_console_still_carries_the_kernel_log(self) -> None:
        log = self._wait_line(DRIVER_LINE, 1, "virtio_serial did not come up")
        self.assertIn("[kernel] kmain", log, "the replay lost the start of the boot")
        line = log[log.index(DRIVER_LINE) :].split("\n", 1)[0]
        self.assertIn(" multiport", line, f"MULTIPORT was not negotiated: {line!r}")
        self.assertIn(
            f" irq={self.irq} ", line, f"not on its {self.irq} path: {line!r}"
        )
        self.assertIs(
            self._guest_side("klogcon"),
            True,
            "the driver did not answer CONSOLE_PORT with PORT_OPEN(1)",
        )

    def test_2_host_bytes_come_back(self) -> None:
        assert self.session is not None
        self._submit(UNIT, PORT)
        self._wait_line(
            say(PORT, "unknown port refused"),
            1,
            "an OPEN of a name no port carries was not refused with NO_SUCH_PORT",
        )
        self._wait_line(
            say(PORT, "open ok host=0"),
            1,
            "the named port did not open, or reported its host side open",
        )
        self._wait_line(
            say(PORT, "write refused, host not connected"),
            1,
            "a WRITE with the host side closed was not refused with NOT_CONNECTED",
        )
        self._wait_line(
            say(PORT, "close answered the waiting read"),
            1,
            "a CLOSE did not answer the READ waiting on the handle with CLOSED",
        )
        self._wait_line(
            say(PORT, "closed and reopened host=0"),
            1,
            "the port did not open again after a CLOSE",
        )
        self.assertIs(
            self._guest_side(self.session.vserial_device_id(PORT)),
            True,
            "the device does not see the reopened port's guest side open",
        )
        host = self._connect(PORT)
        self._echo(host, b"hello from the host\n")
        # More than one receive buffer's worth (1 KiB), in one send.
        self._echo(host, bytes(range(32, 127)) * 40 + b"\n")
        self.assertNotIn(say(PORT, "read failed"), self._syslog())
        self.assertNotIn(say(PORT, "write failed"), self._syslog())

    def test_3_an_ended_client_releases_its_port(self) -> None:
        if PORT not in self.hosts:
            self.skipTest("needs the host connection of test_2")
        self._run(f"svc retract {UNIT}")
        # Logged once the process has ended, so its hangup is on its way to
        # the driver ahead of the next client's OPEN.
        self._wait_line(
            f"[supervisor] {UNIT} retracted\n", 1, "the unit did not end", 30
        )
        self._submit(UNIT, PORT)
        self._wait_line(
            say(PORT, "closed and reopened host=1"),
            1,
            "a second client could not open the port its ended predecessor held, "
            "or the host side was not reported open",
        )
        self._echo(self.hosts[PORT], b"second client\n")

    def test_4_a_removed_port_comes_back(self) -> None:
        assert self.session is not None
        if PORT not in self.hosts:
            self.skipTest("needs the echo client of test_3")
        self.session.vserial_unplug(PORT)
        self._wait_line(
            say(PORT, "port removed"),
            1,
            "the READ waiting on a removed port was not answered PORT_REMOVED",
        )
        self.hosts.pop(PORT).close()
        self.session.vserial_replug(PORT)
        host = self._connect(PORT)
        self._wait_line(
            say(PORT, "handle released"),
            1,
            "the handle of a removed port still named the port the device added back",
        )
        self._wait_line(
            say(PORT, "re-added port opened"),
            1,
            "the client could not open the port the device added back",
        )
        self._echo(host, b"after the port came back\n")

    def test_5_an_answer_outlasts_a_full_client_queue(self) -> None:
        host = self._connect(FULL_PORT)
        self._submit("vserial-full", FULL_PORT, "full")
        log = self._wait_line(
            say(FULL_PORT, "answer "),
            1,
            "the full-queue client reported nothing",
        )
        self.assertIn(
            say(FULL_PORT, "answer survived a full queue"),
            log,
            "the WRITE's answer, sent while the client's queue was full, was lost",
        )
        self.assertEqual(self._read_exactly(host, 5, 10), b"full\n")

    def test_6_a_stalled_port_holds_back_only_itself(self) -> None:
        hosts = [self._connect(port) for port in FLOOD_PORTS]
        for index, port in enumerate(FLOOD_PORTS):
            self._submit(f"vserial-flood{index}", port, "flood", str(FLOOD_BYTES))
        for port in FLOOD_PORTS:
            self._wait_line(say(port, "open ok host=1"), 1, f"{port} did not open")
        # The hosts read nothing: both ports' WRITEs stop once QEMU stops
        # taking their bytes. The kernel log must not stop with them.
        time.sleep(3)
        self._submit("vserial-probe", "wasmos.test.probe")
        self._wait_line(
            say("wasmos.test.probe", "unknown port refused"),
            1,
            "the kernel log stopped while two named ports' hosts were not reading",
        )
        for port, host in zip(FLOOD_PORTS, hosts):
            got = self._read_exactly(host, FLOOD_BYTES, 120)
            self.assertEqual(len(got), FLOOD_BYTES, f"{port} lost bytes")
            self.assertEqual(got, flood_pattern(FLOOD_BYTES), f"{port} bytes differ")
        for port in FLOOD_PORTS:
            self._wait_line(
                say(port, f"flood wrote {FLOOD_BYTES}"), 1, f"{port} did not finish"
            )


@requires_package(
    "system/drivers/virtio_serial.wap", "/examples/probes/vserial_echo.wap"
)
class VirtioSerialMsixTests(_NamedPortChecks, unittest.TestCase):
    """The default bus: the receive queues interrupt on an MSI-X vector."""

    irq = "msi-x"


@requires_package(
    "system/drivers/virtio_serial.wap", "/examples/probes/vserial_echo.wap"
)
class VirtioSerialIntxTests(_NamedPortChecks, unittest.TestCase):
    """A bus with no MSI-X table (vectors=0): the driver reports its INTx path
    and every check above holds with the receive queues interrupting there."""

    bus_props = ("vectors=0",)
    irq = "intx"


@requires_package(
    "system/drivers/virtio_serial.wap", "/examples/probes/vserial_echo.wap"
)
class VirtioSerialSinglePortTests(_Session, unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._boot(replace(cls._base_config(), vserial_bus_props=("max_ports=1",)))

    def test_kernel_log_without_multiport(self) -> None:
        log = self._wait_line(DRIVER_LINE, 1, "virtio_serial did not come up")
        self.assertIn("[kernel] kmain", log, "the replay lost the start of the boot")
        line = log[log.index(DRIVER_LINE) :].split("\n", 1)[0]
        self.assertNotIn(
            " multiport", line, f"MULTIPORT on a single-port bus: {line!r}"
        )

    def test_open_is_refused_without_multiport(self) -> None:
        self._submit(UNIT, PORT)
        self._wait_line(
            say(PORT, "no multiport"),
            1,
            "an OPEN on a device without MULTIPORT was not refused with NO_MULTIPORT",
        )


if __name__ == "__main__":
    unittest.main()

"""The TLS client of libtls.wlp (wasmos/tls.h; docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries").

examples/c/libtls_client talks to TLS servers on the host through libtls.wlp's
TLS client over a plain net-stack TCP socket: the handshake, the certificate
verification and the records all run in the guest process's native mbedTLS
payload, and net-stack carries TCP only. The client loads the system trust
store asynchronously from the keyring, which publishes the CA roots of the
system bundle (wasmos_tls_trust_system_async; #1049), and maps them read-only
without copying them; a second load in the same process answers the same
count without asking the keyring again. Each
host server speaks one protocol version, so a run says which version it
exercised, and listens on a port the kernel picks, which the guest is told on
its command line. The servers record what they saw of each connection -- the
SNI, the client's close_notify, the bytes of an echo -- and the tests check
that record too:

- HTTP servers (TLS 1.3 and 1.2) whose certificate a test CA signed for
  subjectAltName IP:10.0.2.2 and DNS:tls.wasmos.test: the client verifies the
  chain and the name -- as the address, with no SNI (RFC 6066, 3), or as the
  DNS name, sent as SNI -- negotiates that version, and prints the body. The
  servers end with a close_notify, which the client answers with its own;
- the same servers with the client asking for another DNS name
  (WASMOS_ERR_TLS_CERT_HOSTNAME), and a server whose certificate names
  tls.wasmos.test only, with CN=10.0.2.2, for a client asking for the
  address: an address matches iPAddress subjectAltNames only, so it fails the
  same way -- as it does against a certificate with no subjectAltName at all
  and CN=10.0.2.2, which mbedTLS's own name check would accept;
- servers with a self-signed ("rogue") certificate: the chain leads to no
  trust anchor (WASMOS_ERR_TLS_CERT_UNTRUSTED), and every later session call
  answers that latched code;
- echo servers: the client sends 256 KiB of a fixed pattern -- far more than
  the session's 18 KiB buffers and the socket's 16 KiB rings, so writes
  answer WANT_WRITE and the pump moves partial chunks both ways -- checks
  every byte that comes back, and closes with its own close_notify, after
  which a write and a second close_notify answer WASMOS_ERR_TLS_CLOSED. The
  server checks every byte it received;
- reset servers: after the handshake they read nothing, then close with
  SO_LINGER 0 -- a TCP reset -- while the client has more queued than its TX
  ring holds. The client ends with WASMOS_ERR_NET_RESET instead of waiting
  for ring space that never comes;
- upload servers (Regression: #1057): the client sends 2 MiB of the
  pattern while the server reads nothing for a while -- long enough for the
  client's TX ring to fill and the client to park -- then reads it all, and
  sends nothing back until it has; then it answers
  "got <n>" and its close_notify. With no data arriving, only net-stack's
  NET_IPC_TX_SPACE_NOTIFY ends the client's waits for room in its full TX
  ring, so the upload completes only if that wakeup is never lost;
- "last word" servers (Regression: #1056): they answer the request, send
  close_notify, and reset the connection, all before the client (run with
  `late`) reads. The client still gets the body and WASMOS_ERR_TLS_CLOSED:
  what arrived before a reset reaches the session before the reset is
  reported.

The client drives the session in both of its modes: as event-loop code
(wasmos_tls_net_pump) and through the blocking helpers of wasmos/tls_net.h.

The trust store is hermetic: the session boots a private system volume
(QemuConfig.volume_prepare) whose system bundle, system/net/certificates/
ca-certs.pem, holds the test CA alone, so the keyring publishes that one
root and the tree's own system image is never written.

A handshake needs randomness from random_get, which an aarch64 host CPU
under HVF may lack (tests/test_random_get.py; #649). The client then fails
every handshake closed with WASMOS_ERR_CRYPTO_NO_ENTROPY, which the test
requires in place of the outcomes above. Where the CPU model has the
instruction (x86_64, aarch64 under TCG) the test requires the entropy and the
handshakes; LibtlsClientNoEntropyTest requires the failure on an x86_64 CPU
with RDRAND turned off.
"""

import os
import queue
import re
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from dataclasses import replace

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (  # noqa: E402
    QemuSession,
    build_config_enabled,
    default_accel,
    default_config,
    requires_package,
    skip_unless_built,
)

_HOST = "10.0.2.2"
_NAME = "tls.wasmos.test"
_ECHO_BYTES = 256 * 1024
# What the client offers a reset server: it never all fits.
_RESET_BYTES = 4 * 1024 * 1024
# How long a reset server lets the client fill its TX ring before the reset.
_RESET_AFTER_S = 3.0
# How long a "last word" server lets its response and close_notify reach the
# guest before the reset; well inside the client's `late` wait (LATE_MS).
_LASTWORD_RESET_S = 0.5
# An upload: many times the 16 KiB TX ring and what the host side buffers.
_UPLOAD_BYTES = 2 * 1024 * 1024
# How long an upload server reads nothing first. The guest's TCP peer is
# QEMU's user-mode network, which acknowledges what the host socket's buffers
# still take; the stall lets those fill, so the client's TX ring stays full,
# the client parks, and once the server reads, net-stack frees the ring only
# from drains that acknowledgements start, never from the client's own
# doorbells.
_UPLOAD_STALL_S = 3.0
_BODY = b"wasmos-libtls-body-7"
_RESPONSE = (
    b"HTTP/1.0 200 OK\r\n"
    b"Content-Type: text/plain\r\n"
    b"Content-Length: " + str(len(_BODY)).encode() + b"\r\n"
    b"Connection: close\r\n"
    b"\r\n" + _BODY
)
# The client's lines (examples/c/libtls_client/libtls_client.c).
ENTROPY = re.compile(rb"libtls_client: entropy (available|unavailable)")
TRUST = re.compile(rb"libtls_client: trust (-?\d+)")
TRUST_LATER = re.compile(rb"libtls_client: trust-later (-?\d+) (settled|asked)")
TRUST_AGAIN = re.compile(rb"libtls_client: trust-again (-?\d+)")
TRUST_API = b"libtls_client: trust-api ok"
HANDSHAKE_OK = re.compile(rb"libtls_client: handshake ok ([0-9a-f]{4}) ([0-9a-f]{4})")
HANDSHAKE_FAIL = re.compile(rb"libtls_client: handshake -?\d+ (\S+)")
LATCHED = b"libtls_client: latched ok"
END = re.compile(rb"libtls_client: end -?\d+ (\S+)")
ECHO = re.compile(rb"libtls_client: echo (ok \d+|mismatch \d+|-?\d+ \S+)")
CLOSE = re.compile(rb"libtls_client: close (-?\d+)")
AFTER_CLOSE = re.compile(rb"libtls_client: after-close (-?\d+) (-?\d+)")
UPLOAD = re.compile(rb"libtls_client: upload (sent \d+|-?\d+ \S+)")
UPLOAD_REPLY = re.compile(rb"libtls_client: upload reply ([^\r\n]*)")
DONE = b"libtls_client: done"
REFUSALS = b"libtls_client: refusals ok"
# WASMOS_ERR_TLS_CLOSED (abi/errors.yaml: domain tls 49, code 11).
TLS_CLOSED = -((49 << 16) | 11)
# The cipher suites a TLS 1.3 and a TLS 1.2 session may agree on with
# OpenSSL's defaults (RFC 8446, B.4; RFC 8422, RFC 5289, RFC 7905).
SUITES_13 = {"1301", "1302", "1303"}
SUITES_12 = {"c02f", "c030", "cca8"}
V13 = ssl.TLSVersion.TLSv1_3
V12 = ssl.TLSVersion.TLSv1_2


def _echo_bytes(offset: int, count: int) -> bytes:
    """Bytes [offset, offset+count) of the client's echo pattern
    (echo_byte in libtls_client.c)."""
    return bytes(
        ((i * 2654435761) & 0xFFFFFFFF) >> 24 for i in range(offset, offset + count)
    )


def _openssl(args: list) -> None:
    subprocess.run(
        ["openssl"] + args,
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def _gen_pki(d: str) -> dict:
    """A test CA; a server certificate it signs for subjectAltName
    IP:10.0.2.2 and DNS:tls.wasmos.test; one it signs for DNS:tls.wasmos.test
    alone, with CN=10.0.2.2; one it signs with no subjectAltName and
    CN=10.0.2.2; and a self-signed certificate for the address. Raises on any
    openssl failure."""
    p = {
        name: os.path.join(d, name)
        for name in (
            "ca.key", "ca.pem", "srv.key", "srv.csr", "srv.pem", "srv.cnf",
            "dns.key", "dns.csr", "dns.pem", "dns.cnf", "cn.key", "cn.csr", "cn.pem",
            "cn.cnf", "rogue.key", "rogue.pem",
        )
    }  # fmt: skip
    usage = (
        "keyUsage=critical,digitalSignature,keyEncipherment\n"
        "extendedKeyUsage=serverAuth\n"
    )
    with open(p["srv.cnf"], "w") as fh:
        fh.write("subjectAltName=IP:%s,DNS:%s\n" % (_HOST, _NAME) + usage)
    with open(p["dns.cnf"], "w") as fh:
        fh.write("subjectAltName=DNS:%s\n" % _NAME + usage)
    with open(p["cn.cnf"], "w") as fh:
        fh.write(usage)
    _openssl(
        [
            "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-keyout", p["ca.key"], "-out", p["ca.pem"],
            "-subj", "/CN=WASMOS libtls Test CA",
            "-addext", "basicConstraints=critical,CA:TRUE",
            "-addext", "keyUsage=critical,keyCertSign,cRLSign",
        ]
    )  # fmt: skip
    for leaf, cn in (
        ("srv", "WASMOS libtls test server"),
        ("dns", _HOST),
        ("cn", _HOST),
    ):
        _openssl(
            [
                "req", "-newkey", "rsa:2048", "-nodes", "-keyout", p[leaf + ".key"],
                "-out", p[leaf + ".csr"], "-subj", "/CN=" + cn,
            ]
        )  # fmt: skip
        _openssl(
            [
                "x509", "-req", "-in", p[leaf + ".csr"], "-CA", p["ca.pem"],
                "-CAkey", p["ca.key"], "-CAcreateserial", "-out", p[leaf + ".pem"],
                "-days", "1", "-extfile", p[leaf + ".cnf"],
            ]
        )  # fmt: skip
    _openssl(
        [
            "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-keyout", p["rogue.key"], "-out", p["rogue.pem"], "-subj", "/CN=" + _HOST,
            "-addext", "subjectAltName=IP:" + _HOST,
        ]
    )  # fmt: skip
    return p


class _Server:
    """A TLS server on a port the kernel picks, speaking only `version`, run
    on a thread until stop(). Each connection it serves puts one record on
    `results`: the SNI the client sent ("sni", None for none), the handshake
    error if any ("handshake"), and per `mode`:

    - "http": answers one request with _RESPONSE, then ends the session with
      a close_notify and waits for the client's ("close_notify": "ok" or the
      error);
    - "echo": sends back what it receives until the client's close_notify,
      checking it against the echo pattern ("echo": the count, "mismatch":
      the first wrong offset), then answers with its own ("close_notify");
    - "reset": reads nothing, and after _RESET_AFTER_S closes with SO_LINGER
      0, a TCP reset ("reset": True);
    - "upload": reads nothing for _UPLOAD_STALL_S, then reads _UPLOAD_BYTES,
      checking them against the echo pattern ("upload": the count,
      "mismatch": the first wrong offset), and sends nothing until then; answers "got <count>" and ends the session with a
      close_notify, waiting for the client's ("close_notify");
    - "lastword": answers one request with _RESPONSE, sends its close_notify
      without waiting for the client's, and after _LASTWORD_RESET_S closes
      with SO_LINGER 0 ("reset": True)."""

    def __init__(self, cert: str, key: str, version: ssl.TLSVersion, mode: str) -> None:
        self.mode = mode
        self.results: queue.Queue = queue.Queue()
        self._stop = threading.Event()
        self._sni = [None]
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = version
        ctx.maximum_version = version
        ctx.load_cert_chain(certfile=cert, keyfile=key)

        def on_sni(sslobj, name, sslctx) -> None:
            self._sni[0] = name

        ctx.sni_callback = on_sni
        self._ctx = ctx
        self._srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if mode in ("reset", "upload"):
            # A small receive buffer, inherited by the accepted socket, so
            # the client's ciphertext backs up into its TX ring.
            self._srv.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        self._srv.bind(("0.0.0.0", 0))
        self._srv.listen(4)
        # accept() wakes every so often to see stop(): closing a socket that
        # another thread is blocked accepting on does not free its port on
        # every host.
        self._srv.settimeout(0.2)
        self.port = self._srv.getsockname()[1]
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        self._thread.join(timeout=30)
        self._srv.close()

    def drain(self) -> None:
        """Drops the records of earlier connections."""
        while not self.results.empty():
            self.results.get_nowait()

    def result(self, timeout_s: float = 30.0) -> dict:
        return self.results.get(timeout=timeout_s)

    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _ = self._srv.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            conn.settimeout(60)
            self._sni[0] = None
            record = {}
            try:
                tls = self._ctx.wrap_socket(conn, server_side=True)
            except OSError as exc:
                record["handshake"] = repr(exc)
                record["sni"] = self._sni[0]
                sys.stderr.write("[tls-server %d] handshake: %r\n" % (self.port, exc))
                conn.close()
                self.results.put(record)
                continue
            record["sni"] = self._sni[0]
            try:
                getattr(self, "_" + self.mode)(tls, record)
            except OSError as exc:
                record.setdefault("error", repr(exc))
                sys.stderr.write(
                    "[tls-server %d] %s: %r\n" % (self.port, self.mode, exc)
                )
            finally:
                tls.close()
                self.results.put(record)

    def _http(self, tls, record: dict) -> None:
        tls.recv(2048)
        tls.sendall(_RESPONSE)
        record["close_notify"] = "pending"
        try:
            tls.unwrap()
            record["close_notify"] = "ok"
        except OSError as exc:
            record["close_notify"] = repr(exc)

    def _echo(self, tls, record: dict) -> None:
        count = 0
        while True:
            data = tls.recv(65536)
            if not data:
                break  # the client's close_notify
            if "mismatch" not in record and data != _echo_bytes(count, len(data)):
                expect = _echo_bytes(count, len(data))
                record["mismatch"] = count + next(
                    i for i in range(len(data)) if data[i] != expect[i]
                )
            tls.sendall(data)
            count += len(data)
        record["echo"] = count
        try:
            tls.unwrap()
            record["close_notify"] = "ok"
        except OSError as exc:
            record["close_notify"] = repr(exc)

    def _upload(self, tls, record: dict) -> None:
        count = 0
        time.sleep(_UPLOAD_STALL_S)
        while count < _UPLOAD_BYTES:
            data = tls.recv(65536)
            if not data:
                break
            if "mismatch" not in record and data != _echo_bytes(count, len(data)):
                expect = _echo_bytes(count, len(data))
                record["mismatch"] = count + next(
                    i for i in range(len(data)) if data[i] != expect[i]
                )
            count += len(data)
        record["upload"] = count
        tls.sendall(b"got %d" % count)
        record["close_notify"] = "pending"
        try:
            tls.unwrap()
            record["close_notify"] = "ok"
        except OSError as exc:
            record["close_notify"] = repr(exc)

    def _lastword(self, tls, record: dict) -> None:
        tls.recv(2048)
        tls.sendall(_RESPONSE)
        tls.setblocking(False)
        try:
            tls.unwrap()
        except (ssl.SSLWantReadError, ssl.SSLWantWriteError):
            pass  # ours is sent; the client's is not awaited
        time.sleep(_LASTWORD_RESET_S)
        tls.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        record["reset"] = True

    def _reset(self, tls, record: dict) -> None:
        time.sleep(_RESET_AFTER_S)
        tls.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        record["reset"] = True


def _requires_entropy(cfg) -> bool:
    """Whether the guest CPU has a random-number instruction, so random_get
    must be served: an x86_64 CPU model, or any under TCG."""
    accel = os.environ.get("WASMOS_QEMU_ACCEL", "").strip() or default_accel(cfg.arch)
    return cfg.arch == "x86_64" or accel == "tcg"


class _ClientSession:
    """A booted guest with the test's trust store in place, and the host's
    servers, keyed by name."""

    session = None
    tmpdir = None
    servers: dict = {}

    @classmethod
    def boot(cls, cfg, servers: dict) -> None:
        """`servers` maps a name to (certificate, version, mode), the
        certificate one of _gen_pki's "srv", "dns" or "rogue"."""
        if shutil.which("openssl") is None:
            raise unittest.SkipTest("openssl not available to generate test certs")
        skip_unless_built(
            cfg.esp_dir, reason="ESP dir missing; build the project first"
        )
        cls.tmpdir = tempfile.TemporaryDirectory()
        try:
            pki = _gen_pki(cls.tmpdir.name)
        except (OSError, subprocess.CalledProcessError) as exc:
            cls.tmpdir.cleanup()
            cls.tmpdir = None
            raise unittest.SkipTest("could not generate test PKI: %r" % exc)

        def install_ca(tree: str) -> None:
            ca_dir = os.path.join(tree, "system", "net", "certificates")
            os.makedirs(ca_dir, exist_ok=True)
            shutil.copyfile(pki["ca.pem"], os.path.join(ca_dir, "ca-certs.pem"))

        cls.servers = {}
        for name, (cert, version, mode) in servers.items():
            cls.servers[name] = _Server(
                pki[cert + ".pem"], pki[cert + ".key"], version, mode
            )
        cls.session = QemuSession(
            replace(cfg, volume_prepare=install_ca), timeout_s=180, echo=True
        )
        cls.session.start()
        cls.session.require_prompt(timeout_s=120)
        if not cls.session.expect(b"[net-stack] eth0 10.0.2.15/24 ready", timeout_s=90):
            raise RuntimeError("net-stack interface not ready")
        cls.session.send_command("cd /wasmos/examples", timeout_s=30)

    @classmethod
    def shutdown(cls) -> None:
        for srv in cls.servers.values():
            srv.stop()
        cls.servers = {}
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None
        if cls.tmpdir is not None:
            cls.tmpdir.cleanup()
            cls.tmpdir = None

    def run_client(
        self,
        server: str,
        host: str,
        mode: str,
        echo: int = 0,
        late: bool = False,
        upload: int = 0,
    ) -> tuple:
        """Runs the client against server `server` to its last line; returns
        (start, entropy)."""
        session = self.session
        srv = self.servers[server]
        srv.drain()
        command = "libtls_client %s %d %s %s" % (_HOST, srv.port, host, mode)
        if echo:
            command += " echo %d" % echo
        elif upload:
            command += " upload %d" % upload
        elif late:
            command += " late"
        start = session.send_command(command, timeout_s=30)
        if not session.expect_from(start, ENTROPY, timeout_s=60):
            self.fail(f"libtls_client did not start\n--- tail ---\n{session.tail()}\n")
        done = re.compile(
            rb"libtls_client: (done|setup failed|no net.stack"
            rb"|connect -?\d+|open -?\d+|refusals FAIL)"
        )
        if not session.expect_from(start, done, timeout_s=300):
            self.fail(f"libtls_client did not finish\n--- tail ---\n{session.tail()}\n")
        self.assertIn(REFUSALS, session.buf[start:], "argument refusals")
        trust = TRUST.search(session.buf, start)
        self.assertIsNotNone(trust)
        self.assertEqual(int(trust.group(1)), 1, "the test CA is the one trust anchor")
        # Regression: #1061 -- a load in flight with another was refused
        # xfer_buffer.ALREADY_BORROWED, the process holding one borrow on a
        # store the keyring shared.
        again = TRUST_AGAIN.search(session.buf, start)
        self.assertIsNotNone(again)
        self.assertEqual(
            int(again.group(1)), 1, "a load in flight with it, the same count"
        )
        later = TRUST_LATER.search(session.buf, start)
        self.assertIsNotNone(later)
        self.assertEqual(int(later.group(1)), 1, "a load after them, the same count")
        # Regression: #1058 -- a load after an earlier one added roots asked
        # the keyring for the store again.
        self.assertEqual(
            later.group(2), b"settled", "a later load asks the keyring nothing"
        )
        self.assertIn(TRUST_API, session.buf[start:], "PENDING, cancel")
        return start, ENTROPY.search(session.buf, start).group(1) == b"available"

    def _no_entropy(self, start: int) -> None:
        self.assertFalse(_requires_entropy(self.cfg), "random_get unserved")
        fail = HANDSHAKE_FAIL.search(self.session.buf, start)
        self.assertIsNotNone(fail, "no handshake result")
        self.assertEqual(fail.group(1), b"crypto.NO_ENTROPY", "fails closed")
        self.assertIn(LATCHED, self.session.buf[start:], "the code is latched")
        self.assertNotIn(_BODY, self.session.buf[start:])


_E2E_SERVERS = {
    "http13": ("srv", V13, "http"),
    "http12": ("srv", V12, "http"),
    "dns13": ("dns", V13, "http"),
    "cn13": ("cn", V13, "http"),
    "rogue13": ("rogue", V13, "http"),
    "rogue12": ("rogue", V12, "http"),
    "echo13": ("srv", V13, "echo"),
    "echo12": ("srv", V12, "echo"),
    "reset13": ("srv", V13, "reset"),
    "reset12": ("srv", V12, "reset"),
    "upload13": ("srv", V13, "upload"),
    "upload12": ("srv", V12, "upload"),
    "lastword13": ("srv", V13, "lastword"),
    "lastword12": ("srv", V12, "lastword"),
}


@requires_package("system/drivers/virtio_net.wap")
@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_LIBTLS_CLIENT"),
    "the tree does not build libtls_client",
)
class LibtlsClientE2ETest(_ClientSession, unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cfg = default_config()
        try:
            cls.boot(cls.cfg, _E2E_SERVERS)
        except Exception:
            cls.shutdown()
            raise

    @classmethod
    def tearDownClass(cls) -> None:
        cls.shutdown()

    def _handshake_ok(self, start: int, version: str, suites: set) -> None:
        ok = HANDSHAKE_OK.search(self.session.buf, start)
        self.assertIsNotNone(
            ok, f"handshake failed\n--- tail ---\n{self.session.tail()}\n"
        )
        self.assertEqual(ok.group(1).decode(), version, "negotiated version")
        self.assertIn(ok.group(2).decode(), suites, "negotiated cipher suite")

    def _sni(self, record: dict, host: str) -> None:
        """A DNS name goes out as SNI; an address does not (RFC 6066, 3)."""
        expect = None if host == _HOST else host
        self.assertEqual(record.get("sni"), expect, "SNI")

    def _positive(
        self, server: str, host: str, mode: str, version: str, suites: set
    ) -> None:
        start, entropy = self.run_client(server, host, mode)
        if not entropy:
            self._no_entropy(start)
            return
        buf = self.session.buf
        self._handshake_ok(start, version, suites)
        self.assertIn(b"libtls_client: body " + _BODY, buf[start:], "response body")
        end = END.search(buf, start)
        self.assertEqual(end.group(1), b"tls.CLOSED", "the server's close_notify")
        self.assertEqual(int(CLOSE.search(buf, start).group(1)), 0, "close_notify sent")
        self.assertIn(DONE, buf[start:])
        record = self.servers[server].result()
        self._sni(record, host)
        self.assertEqual(
            record.get("close_notify"), "ok", "the server got ours: %r" % record
        )

    def _negative(self, server: str, host: str, mode: str, code: bytes) -> None:
        start, entropy = self.run_client(server, host, mode)
        if not entropy:
            self._no_entropy(start)
            return
        fail = HANDSHAKE_FAIL.search(self.session.buf, start)
        self.assertIsNotNone(fail, f"handshake did not fail\n{self.session.tail()}")
        self.assertEqual(fail.group(1), code)
        self.assertIn(LATCHED, self.session.buf[start:], "later calls answer the code")
        self.assertNotIn(_BODY, self.session.buf[start:], "body of a refused server")
        self._sni(self.servers[server].result(), host)

    def _echo(self, server: str, mode: str, version: str, suites: set) -> None:
        start, entropy = self.run_client(server, _HOST, mode, echo=_ECHO_BYTES)
        if not entropy:
            self._no_entropy(start)
            return
        buf = self.session.buf
        self._handshake_ok(start, version, suites)
        echo = ECHO.search(buf, start)
        self.assertIsNotNone(echo, f"no echo result\n{self.session.tail()}")
        self.assertEqual(
            echo.group(1), b"ok %d" % _ECHO_BYTES, "the echo came back whole"
        )
        self.assertEqual(int(CLOSE.search(buf, start).group(1)), 0, "close_notify sent")
        after = AFTER_CLOSE.search(buf, start)
        self.assertIsNotNone(after)
        self.assertEqual(
            (int(after.group(1)), int(after.group(2))),
            (TLS_CLOSED, TLS_CLOSED),
            "a write and a second close_notify after ours",
        )
        record = self.servers[server].result()
        self.assertNotIn("mismatch", record, "the server's check of what it received")
        self.assertEqual(record.get("echo"), _ECHO_BYTES, "bytes the server received")
        self.assertEqual(record.get("close_notify"), "ok", "the client's close_notify")

    def _reset(self, server: str, mode: str) -> None:
        start, entropy = self.run_client(server, _HOST, mode, echo=_RESET_BYTES)
        if not entropy:
            self._no_entropy(start)
            return
        echo = ECHO.search(self.session.buf, start)
        self.assertIsNotNone(echo, f"no echo result\n{self.session.tail()}")
        self.assertRegex(
            echo.group(1), rb"^-\d+ net\.RESET$", "the reset ends the transfer"
        )
        self.assertTrue(
            self.servers[server].result().get("reset"), "the server reset it"
        )

    def _upload(self, server: str, mode: str) -> None:
        start, entropy = self.run_client(server, _HOST, mode, upload=_UPLOAD_BYTES)
        if not entropy:
            self._no_entropy(start)
            return
        buf = self.session.buf
        upload = UPLOAD.search(buf, start)
        self.assertIsNotNone(upload, f"no upload result\n{self.session.tail()}")
        self.assertEqual(
            upload.group(1), b"sent %d" % _UPLOAD_BYTES, "the upload went out"
        )
        reply = UPLOAD_REPLY.search(buf, start)
        self.assertIsNotNone(reply, f"no reply\n{self.session.tail()}")
        self.assertEqual(
            reply.group(1), b"got %d" % _UPLOAD_BYTES, "the server's answer"
        )
        end = END.search(buf, start)
        self.assertIsNotNone(end, f"no end\n{self.session.tail()}")
        self.assertEqual(end.group(1), b"tls.CLOSED", "the server's close_notify")
        self.assertEqual(int(CLOSE.search(buf, start).group(1)), 0, "close_notify sent")
        record = self.servers[server].result()
        self.assertNotIn("mismatch", record, "the server's check of what it received")
        self.assertEqual(
            record.get("upload"), _UPLOAD_BYTES, "bytes the server received"
        )
        self.assertEqual(record.get("close_notify"), "ok", "the client's close_notify")

    def _lastword(self, server: str, mode: str) -> None:
        start, entropy = self.run_client(server, _HOST, mode, late=True)
        if not entropy:
            self._no_entropy(start)
            return
        buf = self.session.buf
        self.assertIn(
            b"libtls_client: body " + _BODY, buf[start:], "the data before the reset"
        )
        end = END.search(buf, start)
        self.assertIsNotNone(end, f"no end\n{self.session.tail()}")
        self.assertEqual(
            end.group(1), b"tls.CLOSED", "the close_notify before the reset"
        )
        self.assertTrue(
            self.servers[server].result().get("reset"), "the server reset it"
        )

    def test_a_entropy_is_served_where_the_cpu_has_it(self) -> None:
        start, entropy = self.run_client("http13", _HOST, "loop")
        if _requires_entropy(self.cfg):
            self.assertTrue(entropy, "random_get")

    def test_b_tls13_address_event_loop(self) -> None:
        self._positive("http13", _HOST, "loop", "0304", SUITES_13)

    def test_c_tls13_dns_name_blocking(self) -> None:
        self._positive("http13", _NAME, "block", "0304", SUITES_13)

    def test_d_tls12_dns_name_event_loop(self) -> None:
        self._positive("http12", _NAME, "loop", "0303", SUITES_12)

    def test_e_tls12_address_blocking(self) -> None:
        self._positive("http12", _HOST, "block", "0303", SUITES_12)

    def test_f_tls13_rogue_certificate_is_untrusted(self) -> None:
        self._negative("rogue13", _HOST, "loop", b"tls.CERT_UNTRUSTED")

    def test_g_tls12_rogue_certificate_is_untrusted(self) -> None:
        self._negative("rogue12", _HOST, "block", b"tls.CERT_UNTRUSTED")

    def test_h_tls13_other_dns_name_is_refused(self) -> None:
        self._negative("http13", "wrong.example", "loop", b"tls.CERT_HOSTNAME")

    def test_i_tls12_other_dns_name_is_refused(self) -> None:
        self._negative("http12", "wrong.example", "block", b"tls.CERT_HOSTNAME")

    def test_j_address_needs_an_ip_subject_alt_name(self) -> None:
        self._negative("dns13", _HOST, "loop", b"tls.CERT_HOSTNAME")

    def test_j2_address_is_not_matched_against_the_common_name(self) -> None:
        self._negative("cn13", _HOST, "block", b"tls.CERT_HOSTNAME")

    def test_k_tls13_echo_event_loop(self) -> None:
        self._echo("echo13", "loop", "0304", SUITES_13)

    def test_l_tls12_echo_blocking(self) -> None:
        self._echo("echo12", "block", "0303", SUITES_12)

    def test_m_tls13_reset_ends_the_event_loop(self) -> None:
        self._reset("reset13", "loop")

    def test_n_tls12_reset_ends_the_blocking_write(self) -> None:
        self._reset("reset12", "block")

    def test_o_trust_outlives_a_keyring_restart(self) -> None:
        """Regression: #1061 -- trust pointed into the keyring's store, so a
        keyring that ended took it from every client that had loaded it: the
        handshake after the restart answered CERT_UNTRUSTED. A client that
        loaded trust, then waits while the keyring is killed and started
        again, handshakes."""
        session = self.session
        srv = self.servers["http13"]
        srv.drain()

        def keyring_starts() -> int:
            log = session.buf + session.syslog_tail(1 << 20).encode()
            return log.count(b"[keyring] ready")

        before = keyring_starts()
        start = session.send_command(
            "spawn libtls_client %s %d %s loop pause 30" % (_HOST, srv.port, _HOST),
            timeout_s=30,
        )
        if not session.expect_from(start, re.compile(rb"libtls_client: paused"), 120):
            self.fail(
                f"libtls_client did not load trust\n--- tail ---\n{session.tail()}\n"
            )
        self.assertEqual(int(TRUST.search(session.buf, start).group(1)), 1)
        if ENTROPY.search(session.buf, start).group(1) != b"available":
            self.skipTest("no entropy: no handshake to make after the restart")
        session.send_command("svc kill keyring", timeout_s=30)
        deadline = time.monotonic() + 60
        while keyring_starts() <= before and time.monotonic() < deadline:
            time.sleep(0.5)
        self.assertGreater(keyring_starts(), before, "the keyring did not start again")
        done = re.compile(rb"libtls_client: (done|connect -?\d+|open -?\d+)")
        if not session.expect_from(start, done, timeout_s=300):
            self.fail(f"libtls_client did not finish\n--- tail ---\n{session.tail()}\n")
        self.assertIn(b"libtls_client: resumed", session.buf[start:])
        self._handshake_ok(start, "0304", SUITES_13)

    def test_p_trust_taken_after_the_keyring_ended(self) -> None:
        """Regression: #1061 -- a keyring that ended after it answered revoked
        its borrow of the client's buffer with it, and the load's unborrow
        failure was its result though the store was written whole: the
        client had no trust. A client that holds the answered loads while the
        keyring is killed, then finishes them, has its root and handshakes."""
        session = self.session
        srv = self.servers["http13"]
        srv.drain()

        def keyring_starts() -> int:
            log = session.buf + session.syslog_tail(1 << 20).encode()
            return log.count(b"[keyring] ready")

        before = keyring_starts()
        start = session.send_command(
            "spawn libtls_client %s %d %s loop hold 20" % (_HOST, srv.port, _HOST),
            timeout_s=30,
        )
        if not session.expect_from(start, re.compile(rb"libtls_client: holding"), 120):
            self.fail(
                f"libtls_client's loads were not answered\n--- tail ---\n{session.tail()}\n"
            )
        session.send_command("svc kill keyring", timeout_s=30)
        deadline = time.monotonic() + 60
        while keyring_starts() <= before and time.monotonic() < deadline:
            time.sleep(0.5)
        self.assertGreater(keyring_starts(), before, "the keyring did not start again")
        if not session.expect_from(start, TRUST_LATER, timeout_s=120):
            self.fail(
                f"libtls_client loaded no trust\n--- tail ---\n{session.tail()}\n"
            )
        self.assertEqual(int(TRUST.search(session.buf, start).group(1)), 1)
        self.assertEqual(int(TRUST_AGAIN.search(session.buf, start).group(1)), 1)
        if ENTROPY.search(session.buf, start).group(1) != b"available":
            self.skipTest("no entropy: no handshake to make")
        done = re.compile(rb"libtls_client: (done|connect -?\d+|open -?\d+)")
        if not session.expect_from(start, done, timeout_s=300):
            self.fail(f"libtls_client did not finish\n--- tail ---\n{session.tail()}\n")
        self._handshake_ok(start, "0304", SUITES_13)

    def test_q_tls13_data_before_a_reset_event_loop(self) -> None:
        self._lastword("lastword13", "loop")

    def test_r_tls12_data_before_a_reset_blocking(self) -> None:
        self._lastword("lastword12", "block")

    def test_s_tls13_upload_event_loop(self) -> None:
        self._upload("upload13", "loop")

    def test_t_tls12_upload_blocking(self) -> None:
        self._upload("upload12", "block")


@requires_package("system/drivers/virtio_net.wap")
@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_LIBTLS_CLIENT"),
    "the tree does not build libtls_client",
)
class LibtlsClientNoEntropyTest(_ClientSession, unittest.TestCase):
    """On a CPU without a random-number instruction random_get answers
    UNSUPPORTED and the TLS client fails closed: the handshake, which needs
    randomness for its ClientHello and key share, answers
    WASMOS_ERR_CRYPTO_NO_ENTROPY and nothing reaches the server. The CPU is
    x86_64's "max" model with RDRAND turned off; QEMU's aarch64 "max" has no
    property that removes RNDR."""

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        if cfg.arch != "x86_64":
            raise unittest.SkipTest(
                "only an x86_64 CPU model drops its RNG instruction"
            )
        cls.cfg = replace(cfg, cpu_props="rdrand=off")
        try:
            cls.boot(cls.cfg, {"http13": ("srv", V13, "http")})
        except Exception:
            cls.shutdown()
            raise

    @classmethod
    def tearDownClass(cls) -> None:
        cls.shutdown()

    def test_handshake_fails_closed_with_a_named_error(self) -> None:
        start, entropy = self.run_client("http13", _HOST, "block")
        self.assertFalse(entropy, "random_get served without RDRAND")
        fail = HANDSHAKE_FAIL.search(self.session.buf, start)
        self.assertIsNotNone(fail)
        self.assertEqual(fail.group(1), b"crypto.NO_ENTROPY")
        self.assertIn(LATCHED, self.session.buf[start:], "the code is latched")
        self.assertNotIn(_BODY, self.session.buf[start:])


if __name__ == "__main__":
    unittest.main()

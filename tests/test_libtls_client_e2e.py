"""The TLS client of libtls.wlp (wasmos/tls.h; docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries").

examples/c/libtls_client fetches https://10.0.2.2:<port>/ through
libtls.wlp's TLS client over a plain net-stack TCP socket: the handshake,
the certificate verification and the records all run in the guest process's
native mbedTLS payload, and net-stack carries TCP only. The host runs four
Python TLS servers, each pinned to one protocol version, so a run says which
version it exercised:

- a TLS 1.3 and a TLS 1.2 server whose certificate a test CA signed, for
  subjectAltName IP:10.0.2.2: the client verifies the chain and the name,
  negotiates that version, and prints the body. The servers end with a
  close_notify, which the client answers with its own;
- a TLS 1.3 and a TLS 1.2 server with a self-signed ("rogue") certificate for
  the same name: the chain leads to no trust anchor, so the handshake fails
  with WASMOS_ERR_TLS_CERT_UNTRUSTED and no body is printed;
- the first two servers again, with the client asking for another host
  name: the chain verifies, the name does not (WASMOS_ERR_TLS_CERT_HOSTNAME).

The client drives the session in both of its modes: as event-loop code
(wasmos_tls_net_pump) and through the blocking helpers of wasmos/tls_net.h.

The trust store is hermetic: the session boots a private copy of the ESP
(QemuConfig.esp_prepare) whose system bundle, system/net/certificates/
ca-certs.pem, holds the test CA alone, so the tree's own ESP is never
written.

A handshake needs randomness from random_get, which an aarch64 host CPU
under HVF may lack (tests/test_random_get.py; #649). The client then fails
every handshake closed with WASMOS_ERR_CRYPTO_NO_ENTROPY, which the test
requires in place of the outcomes above. Where the CPU model has the
instruction (x86_64, aarch64 under TCG) the test requires the entropy and the
handshakes; LibtlsClientNoEntropyTest requires the failure on an x86_64 CPU
with RDRAND turned off.
"""

import os
import re
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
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
_PORT_OK13 = 5590
_PORT_OK12 = 5591
_PORT_ROGUE13 = 5592
_PORT_ROGUE12 = 5593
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
HANDSHAKE_OK = re.compile(rb"libtls_client: handshake ok ([0-9a-f]{4}) ([0-9a-f]{4})")
HANDSHAKE_FAIL = re.compile(rb"libtls_client: handshake -?\d+ (\S+)")
END = re.compile(rb"libtls_client: end -?\d+ (\S+)")
CLOSE = re.compile(rb"libtls_client: close (-?\d+)")
DONE = b"libtls_client: done"
REFUSALS = b"libtls_client: refusals ok"
# The cipher suites a TLS 1.3 and a TLS 1.2 session may agree on with
# OpenSSL's defaults (RFC 8446, B.4; RFC 8422, RFC 5289, RFC 7905).
SUITES_13 = {"1301", "1302", "1303"}
SUITES_12 = {"c02f", "c030", "cca8"}


def _openssl(args: list) -> None:
    subprocess.run(
        ["openssl"] + args,
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def _gen_pki(d: str) -> dict:
    """A test CA, a server certificate it signs for subjectAltName
    IP:10.0.2.2, and a self-signed certificate for the same name. Raises on
    any openssl failure."""
    p = {
        name: os.path.join(d, name)
        for name in (
            "ca.key",
            "ca.pem",
            "srv.key",
            "srv.csr",
            "srv.pem",
            "rogue.key",
            "rogue.pem",
            "ext.cnf",
        )
    }
    with open(p["ext.cnf"], "w") as fh:
        fh.write(
            "subjectAltName=IP:10.0.2.2\n"
            "keyUsage=critical,digitalSignature,keyEncipherment\n"
            "extendedKeyUsage=serverAuth\n"
        )
    _openssl(
        [
            "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-keyout", p["ca.key"], "-out", p["ca.pem"],
            "-subj", "/CN=WASMOS libtls Test CA",
            "-addext", "basicConstraints=critical,CA:TRUE",
            "-addext", "keyUsage=critical,keyCertSign,cRLSign",
        ]
    )  # fmt: skip
    _openssl(
        [
            "req", "-newkey", "rsa:2048", "-nodes",
            "-keyout", p["srv.key"], "-out", p["srv.csr"], "-subj", "/CN=10.0.2.2",
        ]
    )  # fmt: skip
    _openssl(
        [
            "x509", "-req", "-in", p["srv.csr"], "-CA", p["ca.pem"],
            "-CAkey", p["ca.key"], "-CAcreateserial", "-out", p["srv.pem"],
            "-days", "1", "-extfile", p["ext.cnf"],
        ]
    )  # fmt: skip
    _openssl(
        [
            "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-keyout", p["rogue.key"], "-out", p["rogue.pem"], "-subj", "/CN=10.0.2.2",
            "-addext", "subjectAltName=IP:10.0.2.2",
        ]
    )  # fmt: skip
    return p


def _serve(cert: str, key: str, port: int, version: ssl.TLSVersion) -> socket.socket:
    """A TLS server that speaks only `version`: it answers each request with
    _RESPONSE and ends the session with a close_notify."""
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = version
    ctx.maximum_version = version
    ctx.load_cert_chain(certfile=cert, keyfile=key)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", port))
    srv.listen(4)

    def run() -> None:
        while True:
            try:
                conn, _ = srv.accept()
            except OSError:
                return
            with conn:
                conn.settimeout(30)
                try:
                    tls = ctx.wrap_socket(conn, server_side=True)
                except OSError as exc:
                    # A client that refuses the certificate ends here; the
                    # reason goes to the log for a handshake that should not.
                    sys.stderr.write("[tls-server %d] handshake: %r\n" % (port, exc))
                    continue
                try:
                    tls.recv(2048)
                    tls.sendall(_RESPONSE)
                    tls.unwrap()
                except OSError:
                    pass
                finally:
                    tls.close()

    threading.Thread(target=run, daemon=True).start()
    return srv


def _requires_entropy(cfg) -> bool:
    """Whether the guest CPU has a random-number instruction, so random_get
    must be served: an x86_64 CPU model, or any under TCG."""
    accel = os.environ.get("WASMOS_QEMU_ACCEL", "").strip() or default_accel(cfg.arch)
    return cfg.arch == "x86_64" or accel == "tcg"


class _ClientSession:
    """A booted guest with the test's trust store in place."""

    session = None
    tmpdir = None
    servers: list = []

    @classmethod
    def boot(cls, cfg) -> None:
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

        def install_ca(esp: str) -> None:
            ca_dir = os.path.join(esp, "system", "net", "certificates")
            os.makedirs(ca_dir, exist_ok=True)
            shutil.copyfile(pki["ca.pem"], os.path.join(ca_dir, "ca-certs.pem"))

        v13 = ssl.TLSVersion.TLSv1_3
        v12 = ssl.TLSVersion.TLSv1_2
        cls.servers = [
            _serve(pki["srv.pem"], pki["srv.key"], _PORT_OK13, v13),
            _serve(pki["srv.pem"], pki["srv.key"], _PORT_OK12, v12),
            _serve(pki["rogue.pem"], pki["rogue.key"], _PORT_ROGUE13, v13),
            _serve(pki["rogue.pem"], pki["rogue.key"], _PORT_ROGUE12, v12),
        ]
        cls.session = QemuSession(
            replace(cfg, esp_prepare=install_ca), timeout_s=180, echo=True
        )
        cls.session.start()
        cls.session.require_prompt(timeout_s=120)
        if not cls.session.expect(b"[net-stack] eth0 10.0.2.15/24 ready", timeout_s=90):
            raise RuntimeError("net-stack interface not ready")
        cls.session.send_command("cd /boot/examples", timeout_s=30)

    @classmethod
    def shutdown(cls) -> None:
        for srv in cls.servers:
            srv.close()
        cls.servers = []
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None
        if cls.tmpdir is not None:
            cls.tmpdir.cleanup()
            cls.tmpdir = None

    def run_client(self, port: int, host: str, mode: str) -> tuple:
        """Runs the client to its last line; returns (start, entropy)."""
        session = self.session
        start = session.send_command(
            "libtls_client %s %d %s %s" % (_HOST, port, host, mode), timeout_s=30
        )
        if not session.expect_from(start, ENTROPY, timeout_s=60):
            self.fail(f"libtls_client did not start\n--- tail ---\n{session.tail()}\n")
        done = re.compile(
            rb"libtls_client: (done|handshake -?\d+ \S+|setup failed|no net.stack"
            rb"|connect -?\d+|open -?\d+|write -?\d+|refusals FAIL)"
        )
        if not session.expect_from(start, done, timeout_s=180):
            self.fail(f"libtls_client did not finish\n--- tail ---\n{session.tail()}\n")
        self.assertIn(REFUSALS, session.buf[start:], "argument refusals")
        trust = TRUST.search(session.buf, start)
        self.assertIsNotNone(trust)
        self.assertEqual(int(trust.group(1)), 1, "the test CA is the one trust anchor")
        return start, ENTROPY.search(session.buf, start).group(1) == b"available"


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
            cls.boot(cls.cfg)
        except Exception:
            cls.shutdown()
            raise

    @classmethod
    def tearDownClass(cls) -> None:
        cls.shutdown()

    def _no_entropy(self, start: int) -> None:
        self.assertFalse(_requires_entropy(self.cfg), "random_get unserved")
        fail = HANDSHAKE_FAIL.search(self.session.buf, start)
        self.assertIsNotNone(fail, "no handshake result")
        self.assertEqual(fail.group(1), b"crypto.NO_ENTROPY", "fails closed")
        self.assertNotIn(_BODY, self.session.buf[start:])

    def _positive(self, port: int, mode: str, version: str, suites: set) -> None:
        start, entropy = self.run_client(port, _HOST, mode)
        if not entropy:
            self._no_entropy(start)
            return
        buf = self.session.buf
        ok = HANDSHAKE_OK.search(buf, start)
        self.assertIsNotNone(
            ok, f"handshake failed\n--- tail ---\n{self.session.tail()}\n"
        )
        self.assertEqual(ok.group(1).decode(), version, "negotiated version")
        self.assertIn(ok.group(2).decode(), suites, "negotiated cipher suite")
        self.assertIn(b"libtls_client: body " + _BODY, buf[start:], "response body")
        end = END.search(buf, start)
        self.assertEqual(end.group(1), b"tls.CLOSED", "the server's close_notify")
        self.assertEqual(int(CLOSE.search(buf, start).group(1)), 0, "close_notify sent")
        self.assertIn(DONE, buf[start:])

    def _negative(self, port: int, host: str, mode: str, code: bytes) -> None:
        start, entropy = self.run_client(port, host, mode)
        if not entropy:
            self._no_entropy(start)
            return
        fail = HANDSHAKE_FAIL.search(self.session.buf, start)
        self.assertIsNotNone(fail, f"handshake did not fail\n{self.session.tail()}")
        self.assertEqual(fail.group(1), code)
        self.assertNotIn(_BODY, self.session.buf[start:], "body of a refused server")

    def test_a_entropy_is_served_where_the_cpu_has_it(self) -> None:
        start, entropy = self.run_client(_PORT_OK13, _HOST, "loop")
        if _requires_entropy(self.cfg):
            self.assertTrue(entropy, "random_get")

    def test_b_tls13_verified_event_loop(self) -> None:
        self._positive(_PORT_OK13, "loop", "0304", SUITES_13)

    def test_c_tls13_verified_blocking(self) -> None:
        self._positive(_PORT_OK13, "block", "0304", SUITES_13)

    def test_d_tls12_verified_event_loop(self) -> None:
        self._positive(_PORT_OK12, "loop", "0303", SUITES_12)

    def test_e_tls12_verified_blocking(self) -> None:
        self._positive(_PORT_OK12, "block", "0303", SUITES_12)

    def test_f_tls13_rogue_certificate_is_untrusted(self) -> None:
        self._negative(_PORT_ROGUE13, _HOST, "loop", b"tls.CERT_UNTRUSTED")

    def test_g_tls12_rogue_certificate_is_untrusted(self) -> None:
        self._negative(_PORT_ROGUE12, _HOST, "block", b"tls.CERT_UNTRUSTED")

    def test_h_tls13_other_host_name_is_refused(self) -> None:
        self._negative(_PORT_OK13, "wrong.example", "loop", b"tls.CERT_HOSTNAME")

    def test_i_tls12_other_host_name_is_refused(self) -> None:
        self._negative(_PORT_OK12, "wrong.example", "block", b"tls.CERT_HOSTNAME")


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
            cls.boot(cls.cfg)
        except Exception:
            cls.shutdown()
            raise

    @classmethod
    def tearDownClass(cls) -> None:
        cls.shutdown()

    def test_handshake_fails_closed_with_a_named_error(self) -> None:
        start, entropy = self.run_client(_PORT_OK13, _HOST, "block")
        self.assertFalse(entropy, "random_get served without RDRAND")
        fail = HANDSHAKE_FAIL.search(self.session.buf, start)
        self.assertIsNotNone(fail)
        self.assertEqual(fail.group(1), b"crypto.NO_ENTROPY")
        self.assertNotIn(_BODY, self.session.buf[start:])


if __name__ == "__main__":
    unittest.main()

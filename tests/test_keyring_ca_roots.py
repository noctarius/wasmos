"""The TLS CA roots the keyring publishes (KEYRING_IPC_CA_ROOTS_REQ; #1049).

At its start the keyring reads the system CA bundle,
/boot/system/net/certificates/ca-certs.pem, decodes each CERTIFICATE block to
DER and publishes the roots in a transfer buffer it owns: a header (format
version, generation, count, size), an offset/length table, then the DER
(wasmos_keyring_ca_store_t, src/drivers/include/wasmos_driver_abi.h). Any
process may ask for a READ borrow on it; libtls.wlp's system trust load maps
it and adds each root where it lies (docs/architecture/41-dynamic-libraries.md).

Each class boots a private copy of the ESP (QemuConfig.esp_prepare) whose
bundle the test writes:

- KeyringCaRootsTest: two test CAs, with a private key, a "TRUSTED
  CERTIFICATE" block and a CERTIFICATE block whose base64 is broken between
  them. The keyring publishes exactly the two certificates, in bundle order
  (examples/c/keyring_ca_probe reads the store as any process may and prints
  each root's length and FNV-1a, which the test computes from the bundle); the
  probe's grant is read-only, and a second request from the same process is
  refused, since a process holds one borrow per buffer. libtls_client's trust
  load takes both roots, and a second load answers the same count.
- KeyringNoCaRootsTest: a bundle with no certificate that decodes. The keyring
  publishes no store: the probe is answered keyring.NO_CA_ROOTS and libtls's
  trust load tls.NO_TRUST.
"""

import base64
import os
import re
import shutil
import subprocess
import sys
import tempfile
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
    default_config,
    skip_unless_built,
)

PUBLISHED = re.compile(
    rb"\[keyring\] published (\d+) TLS CA root\(s\), generation (\d+), (\d+) bytes"
)
SKIPPED = re.compile(rb"\[keyring\] skipped (\d+) CERTIFICATE block\(s\) whose base64")
NO_ROOTS = re.compile(rb"\[keyring\] no TLS CA roots, ([^(\r\n]+) \(")
PROBE_STORE = re.compile(rb"keyring_ca_probe: store (\d+) (\d+) (\d+) (\d+)")
PROBE_ROOT = re.compile(rb"keyring_ca_probe: root (\d+) (\d+) ([0-9a-f]{8})")
PROBE_CODE = re.compile(rb"keyring_ca_probe: (refused|writable|again) -?\d+ (\S+)")
PROBE_END = re.compile(rb"keyring_ca_probe: (done|no keyring|setup failed|map -?\d+)")
CLIENT_TRUST = re.compile(rb"libtls_client: trust (-?\d+)")
CLIENT_TRUST_AGAIN = re.compile(rb"libtls_client: trust-again (-?\d+)")
# The client's last line: after its refusals when it holds no trust, after its
# connection attempt otherwise (to a closed port: the test reads trust only).
CLIENT_REFUSALS = re.compile(rb"libtls_client: refusals (ok|FAIL)")
CLIENT_END = re.compile(rb"libtls_client: (done|no net.stack|connect -?\d+|open -?\d+)")
# WASMOS_ERR_TLS_NO_TRUST (abi/errors.yaml: domain tls 49, code 4).
TLS_NO_TRUST = -((49 << 16) | 4)
# wasmos_keyring_ca_store_t and wasmos_keyring_ca_root_t.
HEADER_BYTES = 16
ROOT_BYTES = 8

_BROKEN_CERT = "-----BEGIN CERTIFICATE-----\nnot*base64\n-----END CERTIFICATE-----\n"


def _fnv1a(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def _pem_body_der(pem: str) -> bytes:
    body = pem.split("-----", 2)[2].split("-----END", 1)[0]
    return base64.b64decode("".join(body.split()))


def _make_ca(d: str, name: str) -> tuple:
    """A self-signed P-256 CA; returns (certificate PEM, key PEM)."""
    cert = os.path.join(d, name + ".pem")
    key = os.path.join(d, name + ".key")
    subprocess.run(
        [
            "openssl",
            "req",
            "-x509",
            "-newkey",
            "ec",
            "-pkeyopt",
            "ec_paramgen_curve:prime256v1",
            "-nodes",
            "-keyout",
            key,
            "-out",
            cert,
            "-days",
            "30",
            "-subj",
            "/CN=" + name,
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    with open(cert) as f:
        cert_pem = f.read()
    with open(key) as f:
        key_pem = f.read()
    return cert_pem, key_pem


class _BundleSession:
    """A booted guest whose system CA bundle is `bundle`."""

    session = None
    tmpdir = None

    @classmethod
    def make_bundle(cls, d: str) -> str:
        raise NotImplementedError

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        skip_unless_built(
            cfg.esp_dir, reason="ESP dir missing; build the project first"
        )
        if shutil.which("openssl") is None:
            raise unittest.SkipTest("openssl not available to generate test certs")
        cls.tmpdir = tempfile.TemporaryDirectory()
        try:
            bundle = cls.make_bundle(cls.tmpdir.name)
        except (OSError, subprocess.CalledProcessError) as exc:
            cls.tmpdir.cleanup()
            cls.tmpdir = None
            raise unittest.SkipTest("could not generate test certificates: %r" % exc)

        def install_bundle(esp: str) -> None:
            ca_dir = os.path.join(esp, "system", "net", "certificates")
            os.makedirs(ca_dir, exist_ok=True)
            with open(os.path.join(ca_dir, "ca-certs.pem"), "w") as f:
                f.write(bundle)

        cls.session = QemuSession(
            replace(cfg, esp_prepare=install_bundle), timeout_s=180, echo=True
        )
        cls.session.start()
        cls.session.require_prompt(timeout_s=120)
        cls.session.send_command("cd /boot/examples", timeout_s=30)

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None
        if cls.tmpdir is not None:
            cls.tmpdir.cleanup()
            cls.tmpdir = None

    def run_probe(self) -> bytes:
        session = self.session
        start = session.send_command("keyring_ca_probe", timeout_s=30)
        if not session.expect_from(start, PROBE_END, timeout_s=60):
            self.fail(
                f"keyring_ca_probe did not finish\n--- tail ---\n{session.tail()}\n"
            )
        out = session.buf[start:]
        self.assertIn(b"keyring_ca_probe: done", out)
        return out

    def run_client_trust(self) -> tuple:
        """libtls_client's two trust loads; the connection after them is not
        looked at."""
        session = self.session
        start = session.send_command(
            "libtls_client 10.0.2.2 1 tls.wasmos.test", timeout_s=30
        )
        if not session.expect_from(start, CLIENT_REFUSALS, timeout_s=60):
            self.fail(
                f"libtls_client loaded no trust\n--- tail ---\n{session.tail()}\n"
            )
        trust = int(CLIENT_TRUST.search(session.buf, start).group(1))
        again = int(CLIENT_TRUST_AGAIN.search(session.buf, start).group(1))
        if trust > 0 and not session.expect_from(start, CLIENT_END, timeout_s=60):
            self.fail(f"libtls_client did not finish\n--- tail ---\n{session.tail()}\n")
        return trust, again

    def boot_log(self) -> bytes:
        """The console output so far, and the kernel log where it is apart."""
        return self.session.buf + self.session.syslog_tail(1 << 20).encode()


@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_KEYRING_CA_PROBE")
    and build_config_enabled("WASMOS_PROBE_LIBTLS_CLIENT"),
    "the tree does not build keyring_ca_probe and libtls_client",
)
class KeyringCaRootsTest(_BundleSession, unittest.TestCase):
    roots: list = []

    @classmethod
    def make_bundle(cls, d: str) -> str:
        first, first_key = _make_ca(d, "wasmos-test-root-a")
        second, _ = _make_ca(d, "wasmos-test-root-b")
        trusted = first.replace(
            "BEGIN CERTIFICATE", "BEGIN TRUSTED CERTIFICATE"
        ).replace("END CERTIFICATE", "END TRUSTED CERTIFICATE")
        cls.roots = [_pem_body_der(first), _pem_body_der(second)]
        return (
            "# test bundle\n"
            + first
            + first_key
            + trusted
            + _BROKEN_CERT
            + "\n"
            + second
        )

    def test_a_keyring_publishes_the_certificates_of_the_bundle(self) -> None:
        published = PUBLISHED.search(self.boot_log())
        self.assertIsNotNone(published, "the keyring published no store")
        count, generation, size = (int(g) for g in published.groups())
        self.assertEqual(count, 2, "the two CERTIFICATE blocks, nothing else")
        self.assertEqual(generation, 1)
        self.assertEqual(
            size, HEADER_BYTES + ROOT_BYTES * 2 + sum(len(r) for r in self.roots)
        )
        skipped = SKIPPED.search(self.boot_log())
        self.assertIsNotNone(skipped, "the broken CERTIFICATE block is reported")
        self.assertEqual(int(skipped.group(1)), 1)

    def test_b_any_process_reads_exactly_the_roots_read_only(self) -> None:
        out = self.run_probe()
        store = PROBE_STORE.search(out)
        self.assertIsNotNone(store, out.decode("utf-8", "replace"))
        version, generation, count, size = (int(g) for g in store.groups())
        self.assertEqual((version, generation, count), (1, 1, 2))
        self.assertEqual(
            size, HEADER_BYTES + ROOT_BYTES * 2 + sum(len(r) for r in self.roots)
        )
        seen = [(int(i), int(n), int(h, 16)) for i, n, h in PROBE_ROOT.findall(out)]
        want = [(i, len(r), _fnv1a(r)) for i, r in enumerate(self.roots)]
        self.assertEqual(seen, want, "the roots, in bundle order, byte for byte")
        codes = {what: name for what, name in PROBE_CODE.findall(out)}
        self.assertEqual(codes.get(b"writable"), b"xfer_buffer.INSUFFICIENT_RIGHTS")
        self.assertEqual(codes.get(b"again"), b"xfer_buffer.ALREADY_BORROWED")
        self.assertNotIn(b"refused", codes)

    def test_c_libtls_trusts_the_published_roots(self) -> None:
        trust, again = self.run_client_trust()
        self.assertEqual(trust, 2, "both roots parse and are trusted")
        self.assertEqual(again, 2, "a second load answers from the store it holds")


@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_KEYRING_CA_PROBE")
    and build_config_enabled("WASMOS_PROBE_LIBTLS_CLIENT"),
    "the tree does not build keyring_ca_probe and libtls_client",
)
class KeyringNoCaRootsTest(_BundleSession, unittest.TestCase):
    @classmethod
    def make_bundle(cls, d: str) -> str:
        _, key = _make_ca(d, "wasmos-test-root-c")
        return "no certificates here\n" + key + _BROKEN_CERT

    def test_a_keyring_publishes_no_store(self) -> None:
        self.assertIsNone(PUBLISHED.search(self.boot_log()))
        reason = NO_ROOTS.search(self.boot_log())
        self.assertIsNotNone(reason, "the keyring says why it publishes nothing")
        self.assertEqual(
            reason.group(1), b"the bundle holds no CERTIFICATE block that decodes"
        )

    def test_b_the_request_is_answered_no_ca_roots(self) -> None:
        out = self.run_probe()
        codes = {what: name for what, name in PROBE_CODE.findall(out)}
        self.assertEqual(codes.get(b"refused"), b"keyring.NO_CA_ROOTS")
        self.assertIsNone(PROBE_STORE.search(out))

    def test_c_libtls_answers_no_trust(self) -> None:
        trust, again = self.run_client_trust()
        self.assertEqual(trust, TLS_NO_TRUST)
        self.assertEqual(again, TLS_NO_TRUST)


if __name__ == "__main__":
    unittest.main()

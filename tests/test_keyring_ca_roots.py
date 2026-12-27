"""The TLS CA roots the keyring answers (KEYRING_IPC_CA_ROOTS_REQ; #1049).

At its start the keyring reads the system CA bundle,
/boot/system/net/certificates/ca-certs.pem, and decodes each CERTIFICATE block
to DER into a store in its own memory: a header (format version, generation,
count, size), an offset/length table, then the DER (wasmos_keyring_ca_store_t,
src/drivers/include/wasmos_driver_abi.h). A process asks for it by lending the
keyring WRITE on a transfer buffer it owns; the keyring writes the store whole
when it fits and answers its size either way. libtls.wlp's system trust load
copies each root into the library heap and releases the buffer
(docs/architecture/41-dynamic-libraries.md), so nothing is shared between
processes.

Each class boots a private copy of the ESP (QemuConfig.esp_prepare) whose
bundle the test writes:

- KeyringCaRootsTest: two test CAs, with a private key, a "TRUSTED
  CERTIFICATE" block and a CERTIFICATE block whose base64 is broken between
  them. The keyring answers exactly the two certificates, in bundle order
  (examples/c/keyring_ca_probe asks as any process may, first with a buffer
  too small, which is answered with the size and left unwritten, and prints
  each root's length and FNV-1a, which the test computes from the bundle).
  libtls_client's trust load takes both roots, and a second load answers the
  same count. With the keyring stopped, a process that registers the name
  "keyring" without keyring.register is not asked: the load answers
  tls.TRUST_SOURCE. The keyring started again answers as before.
- KeyringLargeCaBundleTest: one test CA many times over, a store larger than
  the buffer libtls lends first: libtls asks again with a buffer of the size
  answered and trusts every root.
- KeyringNoCaRootsTest: a bundle with no certificate that decodes. The keyring
  holds no store: the probe is answered keyring.NO_CA_ROOTS and libtls's
  trust load tls.NO_TRUST.
- KeyringAbsentCaBundleTest: no bundle at all, answered the same way.
- KeyringCaReadRetryTest, in a tree configured with
  configs/fragments/keyring-ca-faults.config: the keyring's first two bundle
  reads are answered fs.CLIENT_INFLIGHT, and the third, after a pause, holds
  the roots.
"""

import base64
import os
import re
import shutil
import subprocess
import sys
import tempfile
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
    default_config,
    skip_unless_built,
)

PUBLISHED = re.compile(
    rb"\[keyring\] published (\d+) TLS CA root\(s\), generation (\d+), (\d+) bytes"
)
SKIPPED = re.compile(rb"\[keyring\] skipped (\d+) malformed CERTIFICATE block\(s\)")
NO_ROOTS = re.compile(rb"\[keyring\] no TLS CA roots, ([^(\r\n]+) \(([^)\r\n]+)\)")
PROBE_IDENTITY = re.compile(rb"keyring_ca_probe: identity (-?\d+)")
PROBE_SMALL = re.compile(rb"keyring_ca_probe: small (\d+) (\d+)")
PROBE_STORE = re.compile(rb"keyring_ca_probe: store (\d+) (\d+) (\d+) (\d+)")
PROBE_ROOT = re.compile(rb"keyring_ca_probe: root (\d+) (\d+) ([0-9a-f]{8})")
PROBE_REFUSED = re.compile(rb"keyring_ca_probe: refused -?\d+ (\S+)")
PROBE_END = re.compile(
    rb"keyring_ca_probe: (done|no keyring|setup failed|map -?\d+|store malformed"
    rb"|root \d+ outside)"
)
CLIENT_TRUST = re.compile(rb"libtls_client: trust (-?\d+)")
CLIENT_TRUST_AGAIN = re.compile(rb"libtls_client: trust-again (-?\d+)")
# The client's last line: after its refusals when it holds no trust, after its
# connection attempt otherwise (to a closed port: the test reads trust only).
CLIENT_REFUSALS = re.compile(rb"libtls_client: refusals (ok|FAIL)")
CLIENT_END = re.compile(rb"libtls_client: (done|no net.stack|connect -?\d+|open -?\d+)")
# WASMOS_ERR_TLS_NO_TRUST and WASMOS_ERR_TLS_TRUST_SOURCE (abi/errors.yaml:
# domain tls 49, codes 4 and 13).
TLS_NO_TRUST = -((49 << 16) | 4)
TLS_TRUST_SOURCE = -((49 << 16) | 13)
# wasmos_keyring_ca_store_t and wasmos_keyring_ca_root_t.
HEADER_BYTES = 16
ROOT_BYTES = 8
# The buffer the probe lends first.
PROBE_SMALL_BYTES = 16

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


def _store_size(roots: list) -> int:
    return HEADER_BYTES + ROOT_BYTES * len(roots) + sum(len(r) for r in roots)


class _BundleSession:
    """A booted guest whose system CA bundle is what make_bundle returns, or
    none when it returns None."""

    session = None
    tmpdir = None
    cfg = None

    @classmethod
    def make_bundle(cls, d: str):
        raise NotImplementedError

    @classmethod
    def setUpClass(cls) -> None:
        cls.cfg = default_config()
        skip_unless_built(
            cls.cfg.esp_dir, reason="ESP dir missing; build the project first"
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
            path = os.path.join(ca_dir, "ca-certs.pem")
            if bundle is None:
                if os.path.exists(path):
                    os.remove(path)
                return
            os.makedirs(ca_dir, exist_ok=True)
            with open(path, "w") as f:
                f.write(bundle)

        cls.session = QemuSession(
            replace(cls.cfg, esp_prepare=install_bundle), timeout_s=180, echo=True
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

    def boot_log(self) -> bytes:
        """The console output so far, and the kernel log where it is apart."""
        return self.session.buf + self.session.syslog_tail(1 << 20).encode()

    def run_probe(self) -> bytes:
        session = self.session
        start = session.send_command("keyring_ca_probe", timeout_s=30)
        if not session.expect_from(start, PROBE_END, timeout_s=60):
            self.fail(
                f"keyring_ca_probe did not finish\n--- tail ---\n{session.tail()}\n"
            )
        out = bytes(session.buf[start:])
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

    def wait_log_count(self, needle: bytes, count: int, timeout_s: float) -> bool:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self.boot_log().count(needle) >= count:
                return True
            time.sleep(0.5)
        return False


_PROBES_BUILT = build_config_enabled(
    "WASMOS_PROBE_KEYRING_CA_PROBE"
) and build_config_enabled("WASMOS_PROBE_LIBTLS_CLIENT")
_PROBES_SKIP = "the tree does not build keyring_ca_probe and libtls_client"


@unittest.skipUnless(_PROBES_BUILT, _PROBES_SKIP)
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

    def test_a_keyring_holds_the_certificates_of_the_bundle(self) -> None:
        published = PUBLISHED.search(self.boot_log())
        self.assertIsNotNone(published, "the keyring built no store")
        count, generation, size = (int(g) for g in published.groups())
        self.assertEqual(count, 2, "the two CERTIFICATE blocks, nothing else")
        self.assertEqual(generation, 1)
        self.assertEqual(size, _store_size(self.roots))
        skipped = SKIPPED.search(self.boot_log())
        self.assertIsNotNone(skipped, "the broken CERTIFICATE block is reported")
        self.assertEqual(int(skipped.group(1)), 1)

    def test_b_any_process_gets_exactly_the_roots_in_its_own_buffer(self) -> None:
        out = self.run_probe()
        self.assertEqual(
            int(PROBE_IDENTITY.search(out).group(1)), 1, "keyring.register"
        )
        small = PROBE_SMALL.search(out)
        self.assertIsNotNone(small, out.decode("utf-8", "replace"))
        self.assertEqual(
            (int(small.group(1)), int(small.group(2))),
            (0, _store_size(self.roots)),
            "a buffer too small is not written, and the size is answered",
        )
        store = PROBE_STORE.search(out)
        self.assertIsNotNone(store, out.decode("utf-8", "replace"))
        version, generation, count, size = (int(g) for g in store.groups())
        self.assertEqual((version, generation, count), (1, 1, 2))
        self.assertEqual(size, _store_size(self.roots))
        seen = [(int(i), int(n), int(h, 16)) for i, n, h in PROBE_ROOT.findall(out)]
        want = [(i, len(r), _fnv1a(r)) for i, r in enumerate(self.roots)]
        self.assertEqual(seen, want, "the roots, in bundle order, byte for byte")
        self.assertIsNone(PROBE_REFUSED.search(out))

    def test_c_libtls_trusts_the_roots(self) -> None:
        trust, again = self.run_client_trust()
        self.assertEqual(trust, 2, "both roots parse and are trusted")
        self.assertEqual(again, 2, "a second load answers the count the first added")

    def test_d_a_process_posing_as_the_keyring_is_not_asked(self) -> None:
        """Regression: #1061 -- libtls asked whatever process registered the
        name "keyring", which any process may while the keyring is stopped."""
        session = self.session
        ready = self.boot_log().count(b"[keyring] ready")
        session.send_command("svc stop keyring", timeout_s=30)
        self.assertTrue(
            self.wait_log_count(b"[supervisor] keyring stopped", 1, 30),
            f"the keyring did not stop\n--- tail ---\n{session.tail()}\n",
        )
        # The impostor lives until the test ends it with a LIST request, so
        # the client's lookup cannot outlast it however slow the guest is.
        start = session.send_command(
            "spawn keyring_ca_probe impostor 600", timeout_s=30
        )
        if not session.expect_from(
            start, re.compile(rb"keyring_ca_probe: impostor (registered|refused)"), 30
        ):
            self.fail(f"the impostor did not start\n--- tail ---\n{session.tail()}\n")
        try:
            self.assertIn(
                b"impostor registered", session.buf[start:], "the name is free"
            )
            trust, _ = self.run_client_trust()
            self.assertEqual(trust, TLS_TRUST_SOURCE, "a name without keyring.register")
        finally:
            # Ends the impostor even when an assertion failed, so no later
            # test meets a "keyring" that is not one.
            session.send_command("keyring_ca_probe list 0", timeout_s=30)
        if not session.expect_from(
            start, re.compile(rb"keyring_ca_probe: impostor done"), 60
        ):
            self.fail(f"the impostor did not end\n--- tail ---\n{session.tail()}\n")
        self.assertNotIn(
            b"impostor asked", session.buf[start:], "no request reached the impostor"
        )
        # The keyring started again builds its store again and answers.
        session.send_command("svc start keyring", timeout_s=30)
        self.assertTrue(
            self.wait_log_count(b"[keyring] ready", ready + 1, 60),
            f"the keyring did not start again\n--- tail ---\n{session.tail()}\n",
        )
        trust, again = self.run_client_trust()
        self.assertEqual((trust, again), (2, 2))

    def _ask_into_a_lent_buffer(self, request: str) -> tuple:
        """A victim lends the keyring READ and WRITE on a buffer filled with
        0xAA; another process sends `request` naming it. The answer's code
        name, and whether the victim's buffer is intact."""
        session = self.session
        start = session.send_command("spawn keyring_ca_probe victim 20", timeout_s=30)
        victim = re.compile(rb"keyring_ca_probe: victim (\d+)\r?\n")
        if not session.expect_from(start, victim, 30):
            self.fail(
                f"the victim did not lend its buffer\n--- tail ---\n{session.tail()}\n"
            )
        buffer = int(victim.search(session.buf, start).group(1))
        at = session.send_command(
            "keyring_ca_probe %s %d" % (request, buffer), timeout_s=30
        )
        answer = re.compile(
            rb"keyring_ca_probe: " + request.encode() + rb" (-?\d+) (\S+)"
        )
        if not session.expect_from(at, answer, 30):
            self.fail(
                f"the {request} request was not answered\n--- tail ---\n{session.tail()}\n"
            )
        end = re.compile(rb"keyring_ca_probe: victim (intact|written)")
        if not session.expect_from(start, end, 60):
            self.fail(f"the victim did not end\n--- tail ---\n{session.tail()}\n")
        return (
            answer.search(session.buf, at).group(2),
            end.search(session.buf, start).group(1),
        )

    def test_e_a_listing_goes_only_into_a_buffer_the_sender_lent(self) -> None:
        """Regression: #1061 -- KEYRING_IPC_LIST_REQ wrote into whatever
        buffer it named that the keyring held WRITE on, and every TLS client
        lends it WRITE on its trust buffer until the roots are written: a
        process could overwrite another's roots with the listing."""
        code, victim = self._ask_into_a_lent_buffer("list")
        self.assertEqual(victim, b"intact", "the victim's buffer")
        self.assertEqual(code, b"keyring.BAD_REQUEST")

    def test_f_ca_roots_go_only_into_a_buffer_the_sender_lent(self) -> None:
        code, victim = self._ask_into_a_lent_buffer("ca-roots")
        self.assertEqual(victim, b"intact", "the victim's buffer")
        self.assertEqual(code, b"keyring.BAD_REQUEST")

    def test_g_a_change_reads_only_a_buffer_the_sender_lent(self) -> None:
        """A change request naming another process's buffer is refused for
        the buffer before the sender's authority is looked at."""
        code, victim = self._ask_into_a_lent_buffer("remove-key")
        self.assertEqual(victim, b"intact", "the victim's buffer")
        self.assertEqual(code, b"keyring.BAD_REQUEST")


# The retry class needs a tree configured with the keyring-ca-faults fragment;
# CI's step for it sets WASMOS_REQUIRE_KEYRING_CA_FAULTS=1, which turns a tree
# without it into a failure rather than a skip.
_RETRY_READY = _PROBES_BUILT and build_config_enabled("WASMOS_KEYRING_CA_READ_FAULTS")
_RETRY_REQUIRED = os.environ.get("WASMOS_REQUIRE_KEYRING_CA_FAULTS", "") == "1"


@unittest.skipUnless(
    _RETRY_READY or _RETRY_REQUIRED,
    "the tree is not configured with configs/fragments/keyring-ca-faults.config",
)
class KeyringCaReadRetryTest(_BundleSession, unittest.TestCase):
    """The keyring's first two bundle reads are answered fs.CLIENT_INFLIGHT
    (WASMOS_KEYRING_CA_READ_FAULTS)."""

    @classmethod
    def setUpClass(cls) -> None:
        if not _RETRY_READY:
            raise RuntimeError(
                "WASMOS_REQUIRE_KEYRING_CA_FAULTS=1, but the tree does not build "
                "keyring_ca_probe and libtls_client with "
                "CONFIG_WASMOS_KEYRING_CA_READ_FAULTS=y"
            )
        super().setUpClass()

    @classmethod
    def make_bundle(cls, d: str) -> str:
        cert, _ = _make_ca(d, "wasmos-test-root-retry")
        return cert

    def test_an_inflight_capped_bundle_read_is_made_again(self) -> None:
        """Regression: #1061 -- one bundle read that failed for want of a
        resource left the keyring without roots until its next start."""
        log = self.boot_log()
        again = re.compile(
            rb"\[keyring\] cannot read the bundle \(fs\.CLIENT_INFLIGHT\), read again"
        )
        # The console and the kernel log each carry the keyring's lines once.
        seen = max(
            len(again.findall(self.session.buf)),
            len(again.findall(self.session.syslog_tail(1 << 20).encode())),
        )
        self.assertEqual(seen, 2, "both CLIENT_INFLIGHT answers are retried")
        published = PUBLISHED.search(log)
        self.assertIsNotNone(published, f"no roots after the retries\n{log[-3000:]!r}")
        self.assertEqual(int(published.group(1)), 1)
        self.assertEqual(self.run_client_trust(), (1, 1))


@unittest.skipUnless(_PROBES_BUILT, _PROBES_SKIP)
class KeyringLargeCaBundleTest(_BundleSession, unittest.TestCase):
    # One test CA repeated: more DER than the 192 KiB libtls lends first
    # (tls_facade.c, TRUST_FIRST_CAPACITY), less PEM than the 1 MiB the
    # keyring reads.
    COPIES = 640
    roots: list = []

    @classmethod
    def make_bundle(cls, d: str) -> str:
        cert, _ = _make_ca(d, "wasmos-test-root-large")
        cls.roots = [_pem_body_der(cert)] * cls.COPIES
        return cert * cls.COPIES

    def test_libtls_asks_again_with_a_buffer_of_the_size_answered(self) -> None:
        published = PUBLISHED.search(self.boot_log())
        self.assertIsNotNone(published, "the keyring built no store")
        self.assertEqual(int(published.group(1)), self.COPIES)
        self.assertEqual(int(published.group(3)), _store_size(self.roots))
        self.assertGreater(_store_size(self.roots), 192 * 1024, "the store outgrows it")
        # Without the second request nothing is written and nothing trusted.
        self.assertEqual(self.run_client_trust(), (self.COPIES, self.COPIES))


@unittest.skipUnless(_PROBES_BUILT, _PROBES_SKIP)
class KeyringNoCaRootsTest(_BundleSession, unittest.TestCase):
    @classmethod
    def make_bundle(cls, d: str) -> str:
        _, key = _make_ca(d, "wasmos-test-root-c")
        return "no certificates here\n" + key + _BROKEN_CERT

    def test_a_keyring_holds_no_store(self) -> None:
        self.assertIsNone(PUBLISHED.search(self.boot_log()))
        reason = NO_ROOTS.search(self.boot_log())
        self.assertIsNotNone(reason, "the keyring says why it holds nothing")
        self.assertEqual(
            reason.group(1), b"the bundle holds no CERTIFICATE block that decodes"
        )

    def test_b_the_request_is_answered_no_ca_roots(self) -> None:
        out = self.run_probe()
        refused = PROBE_REFUSED.search(out)
        self.assertIsNotNone(refused, out.decode("utf-8", "replace"))
        self.assertEqual(refused.group(1), b"keyring.NO_CA_ROOTS")
        self.assertIsNone(PROBE_STORE.search(out))

    def test_c_libtls_answers_no_trust(self) -> None:
        self.assertEqual(self.run_client_trust(), (TLS_NO_TRUST, TLS_NO_TRUST))


@unittest.skipUnless(_PROBES_BUILT, _PROBES_SKIP)
class KeyringAbsentCaBundleTest(_BundleSession, unittest.TestCase):
    @classmethod
    def make_bundle(cls, d: str):
        return None

    def test_an_absent_bundle_leaves_no_roots(self) -> None:
        self.assertIsNone(PUBLISHED.search(self.boot_log()))
        reason = NO_ROOTS.search(self.boot_log())
        self.assertIsNotNone(reason, "the keyring says why it holds nothing")
        self.assertEqual(reason.group(1), b"cannot read the bundle")
        self.assertEqual(reason.group(2), b"fs.NOT_FOUND", "not retried: not transient")
        self.assertNotIn(b"read again", self.boot_log())
        refused = PROBE_REFUSED.search(self.run_probe())
        self.assertIsNotNone(refused)
        self.assertEqual(refused.group(1), b"keyring.NO_CA_ROOTS")
        self.assertEqual(self.run_client_trust(), (TLS_NO_TRUST, TLS_NO_TRUST))


if __name__ == "__main__":
    unittest.main()

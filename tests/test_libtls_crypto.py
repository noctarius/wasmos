"""The crypto API of libtls.wlp (wasmos/crypto.h; docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries").

examples/c/libtls_probe is a position-independent main module that needs
libtls.wlp from /wasmos/system/lib, a native-backed library whose native payload
is mbedTLS 3.6 behind the PSA Crypto API. The probe runs the published
known-answer vector of every primitive -- the FIPS 180-4 and FIPS 202 hashes,
HMAC (RFC 4231), HKDF (RFC 5869), AES-GCM (the GCM specification's test cases
4 and 16), ChaCha20-Poly1305 (RFC 8439), X25519 (RFC 7748), P-256 ECDH
(RFC 5903), deterministic ECDSA (RFC 6979), Ed25519 (RFC 8032, 7.1) -- plus
RSA signatures OpenSSL made, the refusals of a forged tag, signature (an
altered message, R or S, S plus the group order, another key, an Ed25519
public key that decodes to no point), off-curve point, malformed key and NULL
buffer, and randomness from the kernel's entropy through the facade. Each
check prints a line of its own, so a failure names the primitive and what it
computed.

A fixed-layout main module in each other language (examples/rust/libtls_rust,
examples/go/libtls_go, examples/zig/libtls_zig,
examples/assemblyscript/libtls_as) takes the library through the SDK's
binding: SHA-256 of "abc", a ChaCha20-Poly1305 seal under RFC 8439 2.8.2's
key, nonce and AAD, the refused open of that seal with a flipped tag byte,
HMAC, and Ed25519 under RFC 8032's TEST 3: the public key, the signature,
its verification, and the refused verification of that signature with a
flipped byte; then the TLS client's binding (wasmos/tls.h), with a session
that never meets a peer: the refusals before a trust anchor and of an empty
host, a trust anchor added from PEM (wasmos_tls_trust_pem of an embedded
ISRG Root X2), and a session's id, version and free.

Every check that draws randomness -- key generation, and the blinding mbedTLS
applies to every elliptic-curve scalar multiplication -- needs random_get
(Ed25519 signing is deterministic and needs it only to generate a key),
which an aarch64 host CPU under HVF may lack (tests/test_random_get.py). The
probe then expects those checks to fail with WASMOS_ERR_CRYPTO_NO_ENTROPY;
where the CPU model has the instruction (x86_64, aarch64 under TCG) the test
requires the entropy and the answers.
"""

import os
from dataclasses import replace
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    build_config_enabled,
    default_accel,
    default_config,
)

# Every check the probe makes, in the order it prints them. A name printed
# twice is a check made twice (both public keys, both sides of a key
# agreement).
CHECKS = [
    "sha256",
    "sha384",
    "sha512",
    "sha3-256",
    "sha3-384",
    "sha3-512",
    "hash-short",
    "hash-alg",
    "hmac-sha256",
    "hmac-sha512",
    "hmac-empty",
    "hmac-sha384",
    "hmac-sha3-256",
    "hmac-longkey",
    "hmac-longkey-sha512",
    "hmac-8k",
    "hmac-8k-sha3-512",
    "hmac-verify",
    "hmac-verify-short",
    "hmac-verify-forged",
    "hmac-verify-8k",
    "hkdf-extract",
    "hkdf-expand",
    "hkdf-empty",
    "hkdf-sha384",
    "hkdf-sha3-256",
    "aes128-gcm",
    "aes128-gcm-open",
    "aes128-gcm-forged",
    "aes256-gcm",
    "aes256-gcm-open",
    "aes256-gcm-forged",
    "chacha20-poly1305",
    "chacha20-poly1305-open",
    "chacha20-poly1305-forged",
    "x25519-public",
    "x25519-public",
    "x25519",
    "x25519",
    "p256-ecdh-public",
    "p256-ecdh-public",
    "p256-ecdh",
    "p256-ecdh",
    "p256-ecdh-offcurve",
    "x25519-low-order-0",
    "x25519-low-order-1",
    "ecdsa-sign",
    "ecdsa-verify",
    "ecdsa-verify-other",
    "ecdsa-tampered-r",
    "ecdsa-tampered-s",
    "ecdsa-r-zero",
    "ecdsa-s-order",
    *["ed25519-public", "ed25519-sign", "ed25519-verify"] * 4,
    "ed25519-tampered-msg",
    "ed25519-tampered-r",
    "ed25519-tampered-s",
    "ed25519-s-plus-order",
    "ed25519-other-key",
    "ed25519-pub-not-on-curve",
    "ed25519-null-sig",
    "ed25519-verify-null-pub",
    "ed25519-verify-null-sig",
    "ed25519-public-null-priv",
    "ed25519-public-null-pub",
    "rsa-pkcs1v15",
    "rsa-pkcs1v15-rsapublickey",
    "rsa-pss",
    "rsa-pss-forged",
    "rsa-badkey",
    "rsa-pss-strict",
    "rsa-pss-salt20",
    "rsa-pss-strict-salt20",
    "rsa-pkcs1v15-forged",
    "rsa-weak",
    "rsa-weak-pkcs1-pss-strict",
    "rsa-too-large",
    "random",
    "x25519-keypair",
    "p256-keypair",
    "ecdsa-fresh",
    "ed25519-keypair",
    "ed25519-keypair-priv",
]
ENTROPY = re.compile(rb"libtls_probe: entropy (available|unavailable)")
SUMMARY = re.compile(rb"libtls_probe: (\d+) passed (\d+) failed")
# A check that passed by answering WASMOS_ERR_CRYPTO_NO_ENTROPY.
NO_ENTROPY_RESULT = re.compile(rb"libtls_probe: (\S+) ok no-entropy")
# The checks that draw randomness, in the order the probe makes them: key
# generation, and every elliptic-curve operation with a private key (mbedTLS
# blinds the scalar multiplication). Without entropy each must answer
# WASMOS_ERR_CRYPTO_NO_ENTROPY and nothing else may; ed25519-keypair-priv
# also requires the failed key pair to leave its private key buffer zeroed.
ENTROPY_CHECKS = [
    "x25519-public",
    "x25519-public",
    "x25519",
    "x25519",
    "p256-ecdh-public",
    "p256-ecdh-public",
    "p256-ecdh",
    "p256-ecdh",
    "ecdsa-sign",
    "random",
    "x25519-keypair",
    "p256-keypair",
    "ecdsa-fresh",
    "ed25519-keypair",
    "ed25519-keypair-priv",
]
RESULT = re.compile(rb"libtls_probe: (\S+) (ok|FAIL[^\r\n]*)")
# What every language probe prints after its name: SHA-256 of "abc" (32
# bytes; first 0xba, last 0xad), the seal of "wasmos" (22 bytes; first
# ciphertext byte 0xe8, last tag byte 0xa2, computed with Python's
# cryptography package), and WASMOS_ERR_CRYPTO_AUTH (-0x00300005).
# Then HMAC-SHA-256 of "abc" under the key "abc" (32 bytes), its
# verification (0) and that of a forged tag (AUTH again). Then Ed25519 under
# RFC 8032 7.1's TEST 3: the public key (0; first byte 0xfc), the signature of
# 0xaf 0x82 (0; first byte 0x62, last 0x0a), its verification (0), and that
# of the signature with its first byte flipped (WASMOS_ERR_CRYPTO_SIGNATURE,
# -0x00300006). None of these draws randomness.
LANGUAGE_TAIL = (
    b": sha256 32 186 173 chacha 22 232 162 forged -3145733"
    b" hmac 32 verify 0 -3145733"
    b" ed25519 0 252 0 98 10 verify 0 -3145734"
)
# The Rust and AssemblyScript probes go on to compare "abc" with itself and
# with "abd" through their timingsafe wrappers: Rust's eq is a bool (1, 0) and
# AssemblyScript's bcmp a C-style result (0, 1); both orderings are 0, -1.
RUST_TIMINGSAFE_TAIL = b" timingsafe 1 0 0 -1"
# Then every language probe opens a TLS session without a peer
# (wasmos/tls.h): one before any trust anchor is loaded
# (WASMOS_ERR_TLS_NO_TRUST, -0x00310004), the anchors wasmos_tls_trust_pem
# added from the probe's embedded ISRG Root X2 (1), one for an empty host (WASMOS_ERR_CRYPTO_BAD_ARGS,
# -0x00300001), the process's first session id (generation 1, slot 1:
# 0x10001), its version before a handshake (0), and freeing it twice (0, then
# WASMOS_ERR_TLS_BAD_SESSION, -0x00310003). None of it needs randomness.
TLS_TAIL = (
    b": tls untrusted -3211268 trust 1 bad -3145729 open 65537 version 0"
    b" free 0 -3211267"
)
AS_TIMINGSAFE_TAIL = b" timingsafe 0 1 0 -1"
# Kernel log: a link-set member instantiated from its package's AOT binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for libtls.wlp"


@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_LIBTLS_PROBE"),
    "the tree does not run link sets or does not build libtls_probe",
)
class LibtlsCryptoTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cfg = default_config()
        cls.session = QemuSession(cls.cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.send_command("cd /examples/probes", timeout_s=30)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _run_probe(self) -> None:
        start = self.session.send_command("libtls_probe", timeout_s=60)
        if not self.session.expect_from(start, ENTROPY, timeout_s=60):
            self.fail(
                f"libtls_probe did not start\n--- tail ---\n{self.session.tail()}\n"
            )
        entropy = ENTROPY.search(self.session.buf, start)
        accel = os.environ.get("WASMOS_QEMU_ACCEL", "").strip() or default_accel(
            self.cfg.arch
        )
        if self.cfg.arch == "x86_64" or accel == "tcg":
            # The CPU model has the instruction, so random_get must be served.
            self.assertEqual(entropy.group(1), b"available", "random_get")
        if not self.session.expect_from(start, SUMMARY, timeout_s=90):
            self.fail(
                f"libtls_probe printed no summary\n--- tail ---\n{self.session.tail()}\n"
            )
        summary = SUMMARY.search(self.session.buf, start)
        results = RESULT.findall(self.session.buf, start)
        names = [name.decode() for name, _ in results]
        failed = [
            f"{name.decode()}: {verdict.decode()}"
            for name, verdict in results
            if verdict != b"ok"
        ]
        self.assertEqual(failed, [], "known-answer checks failed")
        self.assertEqual(names, CHECKS, "the probe did not make every check")
        named = [n.decode() for n in NO_ENTROPY_RESULT.findall(self.session.buf, start)]
        want = ENTROPY_CHECKS if entropy.group(1) == b"unavailable" else []
        self.assertEqual(named, want, "the checks answering NO_ENTROPY")
        self.assertEqual(
            (int(summary.group(1)), int(summary.group(2))), (len(CHECKS), 0), "summary"
        )

    def test_a_every_primitive_matches_its_known_answer(self):
        self._run_probe()

    def test_b_the_library_loads_again_after_the_process_exits(self):
        # Each run maps the payload and its fiber stacks and frees them at exit;
        # the PSA core starts afresh in each process.
        for _ in range(3):
            self._run_probe()

    @unittest.skipUnless(
        build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"),
        "the tree does not load AOT binaries of link sets",
    )
    def test_c_the_facade_runs_from_its_aot_binary(self):
        self._run_probe()
        log = self.session.syslog_tail(1 << 20)
        self.assertIn(
            AOT_MEMBER,
            log,
            f"libtls.wlp not from AOT\n--- kernel log ---\n{log[-4096:]}",
        )


class LibtlsLanguagesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.send_command("cd /examples/probes", timeout_s=30)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _runs(self, command: str, tail: bytes = b"") -> None:
        start = self.session.send_command(command, timeout_s=60)
        for line in (
            command.encode() + LANGUAGE_TAIL + tail,
            command.encode() + TLS_TAIL,
        ):
            if not self.session.expect_from(start, line, timeout_s=60):
                self.fail(
                    f"{command}: no {line!r}\n--- tail ---\n{self.session.tail()}\n"
                )

    @unittest.skipUnless(
        build_config_enabled("WASMOS_PROBE_LIBTLS_RUST"), "no libtls_rust"
    )
    def test_rust(self):
        self._runs("libtls_rust", RUST_TIMINGSAFE_TAIL)

    @unittest.skipUnless(build_config_enabled("WASMOS_PROBE_LIBTLS_GO"), "no libtls_go")
    def test_go(self):
        self._runs("libtls_go")

    @unittest.skipUnless(
        build_config_enabled("WASMOS_PROBE_LIBTLS_ZIG"), "no libtls_zig"
    )
    def test_zig(self):
        self._runs("libtls_zig")

    @unittest.skipUnless(build_config_enabled("WASMOS_PROBE_LIBTLS_AS"), "no libtls_as")
    def test_assemblyscript(self):
        self._runs("libtls_as", AS_TIMINGSAFE_TAIL)


@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_LIBTLS_PROBE"),
    "the tree does not run link sets or does not build libtls_probe",
)
class LibtlsNoEntropyTest(unittest.TestCase):
    """On a CPU without a random-number instruction random_get answers
    UNSUPPORTED, and libtls fails closed: every check that draws randomness
    answers WASMOS_ERR_CRYPTO_NO_ENTROPY, which the probe requires once it
    reports "entropy unavailable", while the deterministic checks still
    match their known answers. The CPU is x86_64's "max" model with RDRAND
    turned off; QEMU's aarch64 "max" has no property that removes RNDR."""

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        if cfg.arch != "x86_64":
            raise unittest.SkipTest(
                "only an x86_64 CPU model drops its RNG instruction"
            )
        cls.session = QemuSession(
            replace(cfg, cpu_props="rdrand=off"), timeout_s=120, echo=True
        )
        cls.session.start()
        cls.session.require_prompt()
        cls.session.send_command("cd /examples/probes", timeout_s=30)

    @classmethod
    def tearDownClass(cls):
        if getattr(cls, "session", None):
            cls.session.send("halt")
            cls.session.close()

    def test_randomness_fails_closed_with_a_named_error(self):
        start = self.session.send_command("libtls_probe", timeout_s=60)
        if not self.session.expect_from(start, SUMMARY, timeout_s=90):
            self.fail(
                f"libtls_probe printed no summary\n--- tail ---\n{self.session.tail()}\n"
            )
        entropy = ENTROPY.search(self.session.buf, start)
        self.assertIsNotNone(entropy)
        self.assertEqual(
            entropy.group(1), b"unavailable", "random_get served without RDRAND"
        )
        failed = [
            f"{n.decode()}: {v.decode()}"
            for n, v in RESULT.findall(self.session.buf, start)
            if v != b"ok"
        ]
        self.assertEqual(failed, [], "checks failed without entropy")
        named = [n.decode() for n in NO_ENTROPY_RESULT.findall(self.session.buf, start)]
        self.assertEqual(named, ENTROPY_CHECKS, "the checks answering NO_ENTROPY")
        summary = SUMMARY.search(self.session.buf, start)
        self.assertEqual(
            (int(summary.group(1)), int(summary.group(2))), (len(CHECKS), 0)
        )


if __name__ == "__main__":
    unittest.main()

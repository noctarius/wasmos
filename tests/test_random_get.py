"""WASI random_get gives a guest hardware entropy or a failure, never zeros.

Guest toolchains call wasi_snapshot_preview1.random_get without the program
asking -- Rust std seeds HashMap from it, Zig std.crypto.random and Go
crypto/rand read it -- so the kernel fills it from the CPU's random-number
instruction (RDRAND on x86_64, RNDR on aarch64) or fails the call where the
CPU has none. examples/c/random_probe reads two blocks and names the outcome.

Every x86_64 CPU the tests run on has RDRAND (`-cpu max`, or the host's under
KVM), and so does aarch64 under TCG (`-cpu max` has FEAT_RNG); an aarch64 host
CPU under HVF may lack it (Apple M1), where the call must fail instead.
WASI random_get is linked under WARP only, and wasm3 refuses a module that
imports it, so the case runs under WARP.

Regression: #646 -- random_get filled the buffer with zeros and reported
success, so every guest whose toolchain drew randomness through WASI got
predictable values with no way to tell.
"""

import os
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
    requires_package,
)

OK = b"random-probe: entropy ok"
UNAVAILABLE = b"random-probe: unavailable"
FAILED = b"random-probe: FAILED"


@requires_package("examples/random_probe.wap")
@unittest.skipUnless(
    build_config_enabled("WASMOS_WASM_RUNTIME_WARP"),
    "WASI random_get is linked under WARP only",
)
class RandomGetTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.cfg = default_config()
        cls.session = QemuSession(cls.cfg, timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_random_get_is_entropy_or_a_failure(self):
        """Two reads are unequal and not all zero, or the call fails where the
        CPU has no random-number instruction."""
        mark = self.session.mark()
        self.session.send("random_probe")
        self.session.expect_from(mark, b"random-probe: ", timeout_s=60)
        self.session.expect_from(mark, b"\n", timeout_s=10)
        out = bytes(self.session.buf[mark:])
        self.assertNotIn(FAILED, out, f"random_probe\n{out!r}")
        accel = os.environ.get("WASMOS_QEMU_ACCEL", "").strip() or default_accel(
            self.cfg.arch
        )
        if self.cfg.arch == "x86_64" or accel == "tcg":
            # The CPU model has the instruction, so the call must be served.
            self.assertIn(OK, out, f"random_probe\n{out!r}")
        else:
            self.assertTrue(OK in out or UNAVAILABLE in out, f"random_probe\n{out!r}")


if __name__ == "__main__":
    unittest.main()

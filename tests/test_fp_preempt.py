"""A preempted ring-3 thread resumes with its own floating-point registers.

examples/c/fp_preempt runs a tight f64 loop whose eight accumulators the WARP
compiler keeps in floating-point registers (xmm on x86_64, v registers on
aarch64) and checks each against its exact closed form after every round.
Several instances with different tags run at once on a single CPU, so the
timer preempts each of them mid-loop and the others run on the same registers
in between. Each instance prints "ok" only when every round was exact.

Regression: #769 -- a preempted ring-3 thread lost its FP/SIMD state on both
architectures: x86_64 saved no xmm/x87 state at all, and aarch64 resumed a
preempted thread with only d8..d15 from its last voluntary switch, so a guest
interrupted mid-computation resumed with another thread's values.
"""

import os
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
    default_config,
    requires_package,
)

PROBE = "/boot/examples/fp_preempt"
TAGS = (11, 22, 33)
ROUNDS = 300


@requires_package("examples/fp_preempt.wap")
@unittest.skipUnless(
    build_config_enabled("WASMOS_WASM_RUNTIME_WARP"),
    "only WARP runs guests in ring 3, where the timer preempts them",
)
class FpPreemptTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # One CPU: the instances can only make progress by preempting each
        # other, so every one of them is interrupted mid-loop many times. A
        # single-CPU boot to the prompt takes 150-170 s under TCG.
        cfg.smp_count = 1
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=300)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_concurrent_float_loops_stay_exact(self):
        """Every instance finishes all its rounds with exact sums."""
        start = self.session.mark()
        # Typed without waiting for each echo: an instance already running
        # prints into the middle of the next command's echo.
        for tag in TAGS:
            self.session.send(f"spawn {PROBE} {tag} {ROUNDS}")
        for tag in TAGS:
            line = re.compile(rb"fp-preempt %d: [^\r\n]*\r?\n" % tag)
            if not self.session.expect_from(start, line, timeout_s=240):
                self.fail(
                    f"fp_preempt {tag} never reported\n--- tail ---\n"
                    f"{self.session.tail()}\n"
                )
        out = bytes(self.session.buf[start:])
        failed = re.findall(rb"fp-preempt \d+: FAILED[^\r\n]*", out)
        self.assertEqual(
            failed,
            [],
            "a preempted guest resumed with another thread's FP registers",
        )
        for tag in TAGS:
            self.assertIn(b"fp-preempt %d: ok %d" % (tag, ROUNDS), out)


if __name__ == "__main__":
    unittest.main()

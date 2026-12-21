"""The saturating float-to-int conversions (WebAssembly 2.0, 0xFC 0x00..0x07).

examples/c/trunc_sat runs each of the eight over its edge values -- zero and
negative zero, fractions, the largest values inside each destination's range,
the first ones outside it, infinities and NaN -- and prints the input's and the
result's bit patterns. This test computes what the specification says each
result is (NaN gives 0, a value beyond the range gives its nearest limit,
anything else truncates toward zero) and compares.

WARP's ahead-of-time compiler refused these opcodes (a sanctioned patch adds
them, AGENTS.md); wasm3 always had them. Run it under both runtimes: they must
agree with the specification and so with each other.
"""

import math
import os
import re
import struct
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config

LINE = re.compile(
    rb"\[trunc-sat\] (i(?:32|64)_[su]_f(?:32|64)) ([0-9a-f]+) ([0-9a-f]{16})\r?\n"
)
# One line per operation per input: 20 f32 inputs x 4 + 20 f64 inputs x 4.
EXPECTED_LINES = 160


def expected(op: str, bits: int) -> int:
    """The specified result of `op` on the float with bit pattern `bits`, as
    the unsigned 64-bit value the guest prints (a 32-bit result zero-extended)."""
    dst, signedness, src = op.split("_")
    x = (
        struct.unpack("<f", struct.pack("<I", bits))[0]
        if src == "f32"
        else struct.unpack("<d", struct.pack("<Q", bits))[0]
    )
    width = 32 if dst == "i32" else 64
    lo, hi = (
        (-(1 << (width - 1)), (1 << (width - 1)) - 1)
        if signedness == "s"
        else (0, (1 << width) - 1)
    )
    if math.isnan(x):
        value = 0
    elif math.isinf(x):
        value = hi if x > 0 else lo
    else:
        value = max(lo, min(hi, math.trunc(x)))
    return value & ((1 << width) - 1)


class TruncSatTest(unittest.TestCase):
    def test_every_conversion_matches_the_specification(self):
        session = QemuSession(default_config(), timeout_s=180, echo=True)
        session.start()
        try:
            session.require_prompt()
            start = session.send_command("spawn /boot/examples/trunc_sat", timeout_s=60)
            self.assertTrue(
                session.expect_from(start, b"[trunc-sat] done", timeout_s=90),
                f"trunc_sat never finished (an AOT refusal or a trap)\n--- tail ---\n{session.tail()}",
            )
            lines = LINE.findall(session.buf[start:])
            self.assertEqual(len(lines), EXPECTED_LINES, f"{len(lines)} result lines")
            wrong = []
            for op, inp, out in lines:
                op = op.decode()
                want = expected(op, int(inp, 16))
                if int(out, 16) != want:
                    wrong.append(
                        f"{op}({inp.decode()}) = {out.decode()}, expected {want:016x}"
                    )
            self.assertEqual(wrong, [], "\n".join(wrong))
        finally:
            session.send("halt")
            session.close()


if __name__ == "__main__":
    unittest.main()

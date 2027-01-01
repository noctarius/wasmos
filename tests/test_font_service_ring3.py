"""font-service runs in ring 3 / EL0 (#175 P2; docs/architecture/11-ring3-
isolation-and-separation.md, "Native Service Isolation").

font-service is a native `.wap` built for the ring-3 loader
(src/services/font_service/BUILD.py, native(ring3=True)). The process the
"font" service name resolves to reports ring 3 in /sys/proc/<pid>/ring, and it
answers the requests a client makes of it: font_probe's bench mode opens a
handle and runs GET_METRICS, MEASURE_GLYPH and RASTER_GLYPH_INTO against it,
the last of which rasterises through stb_truetype's floating point. Every
iteration must give the same measure answer and mask checksum, and those must
be the known-good ones, so FP/SIMD state lost across a preemption or an
interrupt in the service (#769, #796) fails the test rather than passing with
a wrong glyph.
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

from qemu_test_framework import QemuSession, default_config, requires_package

PROMPT = b"wamos> "
BENCH_RUNS = 20
# Each outcome is matched to its line end: a serial read can stop inside a
# number, and an unanchored match would take the digits read so far.
BENCH_LINE = re.compile(
    rb"font-probe: bench (metrics|measure|raster) n=(\d+) ticks=\d+ hz=\d+\r?\n"
)
BENCH_END = re.compile(
    rb"font-probe: (bench glyphs [^\r\n]*|bench failed [^\r\n]*|"
    rb"open failed -?\d+|request failed -?\d+|no font service)\r?\n"
)
GLYPHS = re.compile(
    rb"font-probe: bench glyphs w=(\d+) h=(\d+) x0=(-?\d+) y0=(-?\d+) "
    rb"advance=(-?\d+) sum=(0x[0-9a-f]{8})\r?\n"
)
# font_probe's BENCH_TEXT in roboto.ttf at 14 px: its measure answer and the
# FNV-1a checksum of its coverage mask. The same on x86_64 and aarch64, and
# from the ring-0 build of the service.
KNOWN_GLYPHS = (b"249", b"13", b"0", b"-10", b"250", b"0x940f0490")


@requires_package("system/services/fontsvc.wap")
@requires_package("/examples/probes/font_probe.wap")
class FontServiceRing3Test(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
        cls.addClassCleanup(cls._stop_session)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def _stop_session(cls):
        try:
            cls.session.send("halt")
        except RuntimeError:
            pass
        cls.session.close()

    def _run(self, cmd: str, timeout_s: int = 60) -> bytes:
        """Send `cmd` and return what it printed before the next prompt's line
        (the prompt is `<cwd> wamos> `)."""
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"no prompt after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        out = bytes(self.session.buf[start:])
        out = out[: out.index(PROMPT)]
        return out[: out.rfind(b"\n") + 1].replace(b"\r\n", b"\n")

    def _value(self, path: str) -> bytes:
        """What `cat path` printed, without the log lines sharing the console."""
        out = self._run(f"cat {path}")
        lines = [ln for ln in out.split(b"\n") if ln and not ln.startswith(b"[")]
        return lines[-1].strip() if lines else b""

    def test_a_font_service_runs_in_ring3(self):
        """/sys/proc/<pid>/ring reads 3 for the process serving "font"."""
        pid = self._value("/sys/services/font/pid").decode()
        self.assertRegex(pid, r"^\d+$", "the font service is not registered")
        self.assertEqual(self._value(f"/sys/proc/{pid}/ring"), b"3")

    def test_b_font_requests_are_served(self):
        """Metrics, measure and raster requests succeed, every iteration
        answers the same, and the answer is the known-good one."""
        start = self.session.send_command(f"font_probe bench {BENCH_RUNS}")
        self.assertTrue(
            self.session.expect_from(start, BENCH_END, timeout_s=60),
            f"font_probe reported nothing\n--- tail ---\n{self.session.tail()}\n",
        )
        out = bytes(self.session.buf[start:])
        ops = {m.group(1): int(m.group(2)) for m in BENCH_LINE.finditer(out)}
        self.assertEqual(
            ops,
            {b"metrics": BENCH_RUNS, b"measure": BENCH_RUNS, b"raster": BENCH_RUNS},
            f"font_probe bench did not complete\n{out!r}",
        )
        glyphs = GLYPHS.search(out)
        self.assertIsNotNone(glyphs, f"font_probe reported no glyph result\n{out!r}")
        self.assertEqual(
            glyphs.groups(), KNOWN_GLYPHS, "measure or raster answer is wrong"
        )


if __name__ == "__main__":
    unittest.main()

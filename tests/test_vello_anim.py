"""Vello's playground scene animated in a libui window (docs/architecture/41-dynamic-libraries.md,
docs/architecture/20-graphics-framebuffer-and-compositor.md "Canvas").

examples/c/vello_anim is a position-independent C main module whose link set
is libc.wlp, libui.wlp and libvector.wlp (wasmos/libvector.h: Vello's CPU
renderer with its glyph backend, built from Rust). It draws the Vello playground's welcome
scene (vello_scene.c: a gradient, a ring of twelve circles turning with time, a
translucent rounded card and "Hello, Vello!" in Roboto read from
/wasmos/system/fonts/roboto.ttf) into a libui CANVAS each frame, copies the
pixels into the window surface with ui_canvas_blit, and asks for the next frame
with a timer on the window's loop.

What is pinned:
  oracle    the scene at t = 0 and t = 1 s rendered at 640x400 has the
            checksums the same C source and crate built for the host print
            (LIBVECTOR_HOST, `-ffp-contract=off`): text included, WARP renders
            Vello bit-exactly
  frame 0   the first frame the window draws is 640x400 and has the t = 0
            checksum: the canvas fills the window's content and the live
            path renders what the oracle did
  animates  every frame asked for is drawn, the last one at a later time and
            with a different checksum
  on screen screendumps show the twelve circle colours (vello_scene.c's hsl()
            bytes) in hundreds of pixels each, at different places in two
            dumps taken while the scene turns

The frame rate is printed, paced (16 ms timer) and unpaced (0 ms), with the
ticks spent rendering and copying. Why this test needs a DISPLAY: the
compositor paints and a screendump reads only with a display device, which
-nographic removes; `display = "none"` keeps it without a host window.

The subject is a package a switch can leave out (WASMOS_LIB_VECTOR and
WASMOS_EXAMPLE_VELLO_ANIM); the tests skip only then.
"""

import os
import re
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    await_desktop_apps,
    build_config_enabled,
    default_config,
    requires_package,
)

# The host oracle (vello_anim.c built with -DLIBVECTOR_HOST against the crate
# built for the host, scalar and NEON alike, and the ESP's roboto.ttf).
ORACLE_T0 = "b51819d0"
ORACLE_T1 = "92a92ac4"
ORACLE = re.compile(rb"vello_anim: oracle t=(\d+) fnv1a ([0-9a-f]{8})\r?\n")
FRAME0 = re.compile(rb"vello_anim: frame 0 (\d+)x(\d+) fnv1a ([0-9a-f]{8})\r?\n")
SUMMARY = re.compile(
    rb"vello_anim: frames (\d+) elapsed (-?\d+) render (\d+) blit (\d+) \((\d+) Hz\) "
    rb"last t=(-?\d+) fnv1a ([0-9a-f]{8})\r?\n"
)
BLIT = re.compile(rb"vello_anim: blit (\d+)x(\d+) x(\d+) ticks (\d+) \((\d+) Hz\)\r?\n")
PACED_FRAMES = 240
UNPACED_FRAMES = 200
# Kernel log: a member of a link set instantiated from its package's AOT binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for {}"


def _byte(v: float) -> int:
    b = v * 255.0 + 0.5
    return 0 if b < 0 else 255 if b > 255 else int(b)


def scene_hsl(hue: float, sat: float, light: float):
    """vello_scene.c's scene_hsl, the bytes a circle is filled with."""
    h = hue - 360.0 * int(hue / 360.0)
    chroma = (1.0 - abs(2.0 * light - 1.0)) * sat
    hp = h / 60.0
    x = chroma * (1.0 - abs(hp - 2.0 * int(hp / 2.0) - 1.0))
    r, g, b = [
        (chroma, x, 0),
        (x, chroma, 0),
        (0, chroma, x),
        (0, x, chroma),
        (x, 0, chroma),
        (chroma, 0, x),
    ][min(int(hp), 5)]
    m = light - chroma / 2.0
    return bytes((_byte(r + m), _byte(g + m), _byte(b + m)))


RING = [scene_hsl(i * 30.0, 0.75, 0.62) for i in range(12)]


def read_ppm(path: str):
    """(width, height, rgb bytes) of a binary PPM screendump."""
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        raise ValueError(f"{path}: not a binary PPM")
    fields = data[2:].split(maxsplit=3)
    width, height = int(fields[0]), int(fields[1])
    return width, height, data[len(data) - width * height * 3 :]


def colour_positions(pixels: bytes, rgb: bytes) -> set:
    """The pixel indices whose colour is exactly `rgb`."""
    found, at = set(), pixels.find(rgb)
    while at != -1:
        if at % 3 == 0:
            found.add(at // 3)
            at = pixels.find(rgb, at + 3)
        else:
            at = pixels.find(rgb, at + 1)
    return found


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package("system/lib/libvector.wlp", "/examples/probes/vello_anim.wap")
class VelloAnimationTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmpdir = tempfile.mkdtemp(prefix="wasmos-vello-")
        cfg = default_config()
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)
        # A demo window opening after ours would cover it.
        await_desktop_apps(cls.session)
        start = cls.session.send_command("cd /examples/probes", timeout_s=30)
        cls.session.expect_from(start, b"/examples/probes wamos>", timeout_s=30)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _shot(self, name: str):
        path = os.path.join(self.tmpdir, f"{name}.ppm")
        self.session.monitor.screendump(path, fmt="ppm")
        return read_ppm(path)

    def _run(self, command: str, frames: int, shots: bool):
        """Run `command`; returns (oracle checksums by ms, frame-0 match,
        summary groups, screendumps taken while it ran)."""
        before = self.session.syslog_tail(1 << 20)
        start = self.session.send_command(command, timeout_s=30)
        if not self.session.expect_from(start, FRAME0, timeout_s=120):
            self.fail(f"{command}: no first frame\n--- tail ---\n{self.session.tail()}")
        dumps = []
        if shots:
            for i in range(2):
                self.session._pump(1.0)
                dumps.append(self._shot(f"{command.split()[0]}-{i}"))
        if not self.session.expect_from(start, SUMMARY, timeout_s=180):
            self.fail(f"{command}: no summary\n--- tail ---\n{self.session.tail()}")
        out = bytes(self.session.buf[start:])
        oracle = {int(ms): s.decode() for ms, s in ORACLE.findall(out)}
        frame0 = FRAME0.search(out)
        summary = SUMMARY.search(out).groups()
        frames_drawn, elapsed, render, blit, hz = (int(v) for v in summary[:5])
        rate = (frames_drawn - 1) * hz / elapsed if elapsed > 0 else float("inf")
        print(
            f"{command}: {frames_drawn} frames in {elapsed} ticks = {rate:.1f} fps; "
            f"render {1000.0 * render / hz / frames_drawn:.2f} ms/frame, "
            f"blit {1000.0 * blit / hz / frames_drawn:.2f} ms/frame",
            file=sys.stderr,
        )
        blit = BLIT.search(out)
        if blit:
            _bw, _bh, rounds, ticks, bhz = (int(v) for v in blit.groups())
            print(
                f"{command}: ui_canvas_blit of 640x400 {1000.0 * ticks / bhz / rounds:.2f} ms",
                file=sys.stderr,
            )
        if build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"):
            log = self.session.syslog_tail(1 << 20)
            for member in ("vello-anim", "libvector.wlp", "libui.wlp", "libc.wlp"):
                marker = AOT_MEMBER.format(member)
                self.assertGreater(
                    log.count(marker), before.count(marker), f"{member} not from AOT"
                )
        return oracle, frame0, summary, dumps

    def test_the_scene_renders_the_oracle_and_animates_on_screen(self):
        oracle, frame0, summary, dumps = self._run(
            f"vello_anim {PACED_FRAMES} 16", PACED_FRAMES, shots=True
        )
        self.assertEqual(oracle, {0: ORACLE_T0, 1000: ORACLE_T1}, "oracle frames")
        self.assertEqual(
            (int(frame0.group(1)), int(frame0.group(2)), frame0.group(3).decode()),
            (640, 400, ORACLE_T0),
            "the window's first frame is the t = 0 frame at 640x400",
        )
        self.assertEqual(int(summary[0]), PACED_FRAMES, "every frame was drawn")
        self.assertGreater(int(summary[5]), 0, "the last frame is later than the first")
        self.assertNotEqual(summary[6].decode(), ORACLE_T0, "and differs from it")

        (_w, _h, first), (_w2, _h2, second) = dumps
        shown, moved = 0, 0
        for rgb in RING:
            a, b = colour_positions(first, rgb), colour_positions(second, rgb)
            if len(a) >= 300 and len(b) >= 300:
                shown += 1
                if len(a ^ b) >= 100:
                    moved += 1
        self.assertGreaterEqual(shown, 10, "the ring's colours are on screen")
        self.assertGreaterEqual(moved, 10, "and its circles move between screendumps")

    def test_the_unpaced_frame_rate(self):
        _oracle, _frame0, summary, _dumps = self._run(
            f"vello_anim {UNPACED_FRAMES} 0", UNPACED_FRAMES, shots=False
        )
        self.assertEqual(int(summary[0]), UNPACED_FRAMES, "every frame was drawn")


if __name__ == "__main__":
    unittest.main()

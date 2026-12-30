"""SGR colours and attributes reach the screen as exact pixels, on a text slot
and in the graphical terminal.

Both renderers draw the 16-byte terminal cell (wasmos/term_cell.h; doc 20,
"Cell Rendering"): a truecolour SGR is its RGB, a 256-colour index is xterm's
RGB for it (libterm resolves it), a base colour is the renderer's VGA palette,
inverse swaps the colours after bold brightened the foreground, and an
underline is a line in the foreground colour. Each probe is an `echo -e` of
four blank cells in one SGR, so its colour fills whole cells (a background, or
a foreground made the background by inverse) or one underline row, and the
screen is read back with a screendump.

A colour is counted as the number of pixels exactly that colour, against a
screendump taken before the probes: the desktop under the terminal window can
hold a probe's colour anywhere, so only the increase is the probe's. A probe
drawn as the nearest palette colour adds no pixel of its own colour.

The text slot is vt-2, which shows no kernel log, so no log burst scrolls a
probe away: binding serial to it (`tty -s 2`) starts its shell, `tty 2` shows
it, and the probes are sent through serial. The graphical terminal hosts its
shell on a pseudo slot, which serial does not reach, so its probes are typed
with the monitor's sendkey into its window (the newest window has the
keyboard focus).

Nothing waits a fixed time for a frame: the baseline is taken once two
screendumps in a row hold as many pixels of each probe colour, and the probes are counted from screendumps
taken until every probe shows or the deadline passes.

Why this test needs a DISPLAY: a screendump reads the display device, which
-nographic removes; `display = "none"` keeps it without a host window.
"""

import os
import re
import sys
import tempfile
import time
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
    default_config,
    requires_package,
)

SESSION = re.compile(rb"\[terminal\] session on slot (\d+), shell pid (\d+)\r?\n")
# gfx_compositor's border colour for the focused window: the terminal's,
# once its window is on screen.
FOCUS_BORDER = (0x7E, 0xC8, 0xFF)

# (name, SGR parameters, colour drawn, whole cells or one line). The cube
# index 208 is 16 + 36*5 + 6*2 + 0: (255, 135, 0); grey 244 is 8 + 10*12.
PROBES = [
    ("truecolour", "48;2;18;52;86", (0x12, 0x34, 0x56), "cells"),
    ("256-colour cube", "48;5;208", (0xFF, 0x87, 0x00), "cells"),
    ("256-colour grey", "48;5;244", (0x80, 0x80, 0x80), "cells"),
    ("palette blue", "44", (0x00, 0x00, 0xAA), "cells"),
    ("inverse truecolour", "7;38;2;250;128;1", (0xFA, 0x80, 0x01), "cells"),
    ("bold red, inverse", "1;7;31", (0xFF, 0x55, 0x55), "cells"),
    ("underline", "4;38;2;1;200;3", (0x01, 0xC8, 0x03), "line"),
]
CELLS = 4
# The fewest pixels four cells add: both renderers' cells are at least 8 x 16.
MIN_CELL_PIXELS = CELLS * 8 * 16
# An underline is at least a pixel tall across the four cells, and is never a
# whole cell tall.
MIN_LINE_PIXELS = CELLS * 8
MAX_LINE_PIXELS = CELLS * 16 * 4
# How long a screen may take to settle or to show every probe; generous for
# aarch64 under TCG.
SETTLE_S = 60.0

SENDKEY = {
    " ": "spc",
    "\n": "ret",
    "-": "minus",
    '"': "shift-apostrophe",
    "\\": "backslash",
    "[": "bracket_left",
    ";": "semicolon",
}


def probe_command(sgr: str) -> str:
    return f'echo -e "\\e[{sgr}m{" " * CELLS}\\e[0m"'


def read_ppm(path: str):
    """(width, height, rgb bytes) of a binary PPM screendump."""
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        raise ValueError(f"{path}: not a binary PPM")
    fields = data[2:].split(maxsplit=3)
    width, height = int(fields[0]), int(fields[1])
    return width, height, data[len(data) - width * height * 3 :]


def count_colour(pixels: bytes, rgb) -> int:
    """The number of pixels exactly `rgb`."""
    needle = bytes(rgb)
    count, at = 0, pixels.find(needle)
    while at != -1:
        if at % 3 == 0:
            count += 1
            at = pixels.find(needle, at + 3)
        else:
            at = pixels.find(needle, at + 1)
    return count


def focused_box(width: int, pixels: bytes):
    """(left, top, right, bottom) of the FOCUS_BORDER pixels, or None."""
    needle = bytes(FOCUS_BORDER)
    xs, ys = [], []
    at = pixels.find(needle)
    while at != -1:
        if at % 3 == 0:
            xs.append((at // 3) % width)
            ys.append((at // 3) // width)
            at = pixels.find(needle, at + 3)
        else:
            at = pixels.find(needle, at + 1)
    if not xs:
        return None
    return min(xs), min(ys), max(xs), max(ys)


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
class TermCellColourTests(unittest.TestCase):
    session: QemuSession

    @classmethod
    def setUpClass(cls):
        cls.tmpdir = tempfile.mkdtemp(prefix="wasmos-termcolour-")
        cfg = default_config()
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _shot_full(self, name: str):
        path = os.path.join(self.tmpdir, f"{name}.ppm")
        self.session.monitor.screendump(path, fmt="ppm")
        return read_ppm(path)

    def _shot(self, name: str) -> bytes:
        return self._shot_full(name)[2]

    def _focused(self, name: str):
        width, _height, pixels = self._shot_full(name)
        return focused_box(width, pixels)

    def _command(self, command: str, expect: bytes = b"wamos> "):
        start = self.session.send_command(command, timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, expect, timeout_s=30),
            f"no {expect!r} after {command!r}.\n--- tail ---\n{self.session.tail()}\n",
        )

    def _settled(self, name: str) -> bytes:
        """A screendump whose probe-colour counts equal the one before it's,
        or the last one taken when they kept changing until SETTLE_S passed.
        Only the counts are compared: the menu bar's clock and the demo
        windows keep other pixels changing."""

        def counts(pixels):
            return [count_colour(pixels, rgb) for _n, _s, rgb, _k in PROBES]

        previous = self._shot(name)
        deadline = time.monotonic() + SETTLE_S
        while time.monotonic() < deadline:
            self.session._pump(0.5)
            current = self._shot(name)
            if counts(current) == counts(previous):
                return current
            previous = current
        return previous

    def _failures(self, before: bytes, after: bytes) -> list:
        failures = []
        for name, sgr, rgb, shape in PROBES:
            added = count_colour(after, rgb) - count_colour(before, rgb)
            if shape == "cells":
                ok = added >= MIN_CELL_PIXELS
                want = f">= {MIN_CELL_PIXELS}"
            else:
                ok = MIN_LINE_PIXELS <= added <= MAX_LINE_PIXELS
                want = f"{MIN_LINE_PIXELS}..{MAX_LINE_PIXELS}"
            if not ok:
                failures.append(
                    f"{name} (SGR {sgr}): {added} pixels of #{bytes(rgb).hex()} added, "
                    f"want {want}"
                )
        return failures

    def _check(self, where: str, before: bytes, name: str):
        """Re-dump until every probe shows, or SETTLE_S passes."""
        deadline = time.monotonic() + SETTLE_S
        while True:
            failures = self._failures(before, self._shot(name))
            if not failures or time.monotonic() >= deadline:
                break
            self.session._pump(0.5)
        self.assertEqual(
            failures,
            [],
            f"{where} did not draw every probe in its exact colour.\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )

    def test_1_a_text_slot_draws_exact_colours(self):
        self._command("tty -s 2", expect=b"WAMOS CLI")
        self._command("tty 2")
        before = self._settled("vt2-before")
        for _name, sgr, _rgb, _shape in PROBES:
            self._command(probe_command(sgr))
        self._check("the text slot", before, "vt2-after")

    def test_2_the_graphical_terminal_draws_exact_colours(self):
        self._command("tty 0")
        # A demo window presenting after the terminal's would take its focus.
        await_desktop_apps(self.session)
        # The focused window before the terminal's: the terminal's window is
        # on screen once the focus border is somewhere else.
        earlier = self._focused("desktop")
        start = self.session.send_command("spawn terminal")
        self.assertTrue(
            self.session.expect_from(start, SESSION, timeout_s=90),
            f"the terminal opened no session.\n--- tail ---\n{self.session.tail()}\n",
        )
        # The window, the shell's banner and its prompt are drawn after the
        # session line: wait for the focus border to move to the new window,
        # then for the screen to settle.
        deadline = time.monotonic() + SETTLE_S
        while self._focused("terminal-window") in (None, earlier):
            self.assertLess(
                time.monotonic(),
                deadline,
                f"the terminal's window never showed.\n--- tail ---\n{self.session.tail()}\n",
            )
            self.session._pump(0.5)
        before = self._settled("terminal-before")
        for _name, sgr, _rgb, _shape in PROBES:
            for ch in probe_command(sgr) + "\n":
                self.session.monitor.hmp(f"sendkey {SENDKEY.get(ch, ch)}")
                self.session._pump(0.05)
        self._check("the graphical terminal", before, "terminal-after")


if __name__ == "__main__":
    unittest.main()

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

The text slot is vt-1, made visible with `tty 1` and fed through serial. The
graphical terminal hosts its shell on a pseudo slot, which serial does not
reach, so its probes are typed with the monitor's sendkey into its window
(the newest window has the keyboard focus).

Why this test needs a DISPLAY: a screendump reads the display device, which
-nographic removes; `display = "none"` keeps it without a host window.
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
    default_config,
    requires_package,
)

SESSION = re.compile(rb"\[terminal\] session on slot (\d+), shell pid (\d+)\r?\n")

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

    def _shot(self, name: str) -> bytes:
        path = os.path.join(self.tmpdir, f"{name}.ppm")
        self.session.monitor.screendump(path, fmt="ppm")
        return read_ppm(path)[2]

    def _command(self, command: str):
        start = self.session.send_command(command, timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"no prompt after {command!r}.\n--- tail ---\n{self.session.tail()}\n",
        )

    def _check(self, where: str, before: bytes, after: bytes):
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
        self.assertEqual(
            failures,
            [],
            f"{where} did not draw every probe in its exact colour.\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )

    def test_1_a_text_slot_draws_exact_colours(self):
        self._command("tty 1")
        self.session._pump(1.0)
        before = self._shot("vt1-before")
        for _name, sgr, _rgb, _shape in PROBES:
            self._command(probe_command(sgr))
        # The repaint follows the output batch; let it reach the scanout.
        self.session._pump(1.5)
        self._check("the text slot", before, self._shot("vt1-after"))

    def test_2_the_graphical_terminal_draws_exact_colours(self):
        self._command("tty 0")
        # A demo window presenting after the terminal's would take its focus.
        await_desktop_apps(self.session)
        start = self.session.send_command("spawn terminal")
        self.assertTrue(
            self.session.expect_from(start, SESSION, timeout_s=90),
            f"the terminal opened no session.\n--- tail ---\n{self.session.tail()}\n",
        )
        # The shell's banner and prompt are drawn after the session line.
        self.session._pump(3.0)
        before = self._shot("terminal-before")
        for _name, sgr, _rgb, _shape in PROBES:
            for ch in probe_command(sgr) + "\n":
                self.session.monitor.hmp(f"sendkey {SENDKEY.get(ch, ch)}")
                self.session._pump(0.05)
            self.session._pump(0.5)
        self.session._pump(2.0)
        self._check("the graphical terminal", before, self._shot("terminal-after"))


if __name__ == "__main__":
    unittest.main()

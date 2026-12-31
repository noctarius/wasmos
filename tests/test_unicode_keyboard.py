"""A German keyboard types Unicode: the shell receives UTF-8 and the screen
shows the characters, on a text slot and in the graphical terminal.

The boot uses a private system volume whose every layout file
(system/keymaps/*.kmap, among them the one the build's vt reads) holds the
German de(nodeadkeys) layout, so any keymap choice runs it. The monitor's
`sendkey` names keys by their US position; the German layout decodes them:
`semicolon` is ö, `apostrophe` ä, `bracket_left` ü, `minus` ß, AltGr+E (`alt_r-e`)
€, the ISO key `less` < (Shift >, AltGr |), Shift+7 /.

On a text slot (vt-2, bound to serial with `tty -s 2` and shown with `tty 2`,
so its shell's echo and output come back on serial), `echo öäüß€<>|` must
echo and print exactly those characters' UTF-8 bytes (#1227, #1228), and a
Backspace after a two-byte character must remove the whole character from
the line the shell runs (#1230). A screendump of the slot must then hold the
console font's glyphs of ö, ä, ü, ß and € in cells (#1231): the text console
draws 8x16 cells from the screen's origin, a glyph's set bits in one colour
and its clear bits in another.

In the graphical terminal (keys reach the vt, which forwards each key's code
point to the compositor, which gives it to the focused window, whose libui
canvas hands it to the terminal, which writes it as UTF-8 to its pseudo
slot), `mkdir /tmp/öäüß€` typed into the window must create a directory whose
name `ls` in /tmp on serial prints as exactly those bytes.

Why this test needs a DISPLAY: the screendump reads the display device and
the terminal needs a compositor window; `display = "none"` keeps the device
without a host window.
"""

import os
import re
import shutil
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

from qemu_test_framework import (
    QemuSession,
    await_desktop_apps,
    default_config,
    requires_package,
)

KEYMAPS = os.path.join(ROOT, "scripts", "system", "keymaps")
FONT = os.path.join(ROOT, "src", "drivers", "gpu", "framebuffer", "font_console16.h")
LOADED = re.compile(
    rb"\[vt\] keymap loaded: /wasmos/system/keymaps/[\w-]+\.kmap \(\d+ rows\)"
)
SESSION = re.compile(rb"\[terminal\] session on slot (\d+), shell pid (\d+)\r?\n")
FOCUS_BORDER = (0x7E, 0xC8, 0xFF)

GERMAN = "öäüß€"
TEXT = GERMAN + "<>|"
UTF8 = TEXT.encode("utf-8")
# Each character's sendkey name on the German layout.
SENDKEY = {
    "ö": "semicolon",
    "ä": "apostrophe",
    "ü": "bracket_left",
    "ß": "minus",
    "€": "alt_r-e",
    "<": "less",
    ">": "shift-less",
    "|": "alt_r-less",
    "/": "shift-7",
    " ": "spc",
    "\n": "ret",
    "\b": "backspace",
}
SETTLE_S = 60.0


def sendkey_names(text: str) -> list:
    names = []
    for ch in text:
        if ch in SENDKEY:
            names.append(SENDKEY[ch])
        elif ch.isalnum() and ch.isascii() and ch == ch.lower() and ch not in "yz":
            names.append(ch)
        else:
            raise ValueError(f"no German sendkey name for {ch!r}")
    return names


def read_ppm(path: str):
    """(width, height, rgb bytes) of a binary PPM screendump."""
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        raise ValueError(f"{path}: not a binary PPM")
    fields = data[2:].split(maxsplit=3)
    width, height = int(fields[0]), int(fields[1])
    return width, height, data[len(data) - width * height * 3 :]


def focused_box(width: int, pixels: bytes):
    """(left, top, right, bottom) of the focused window's border, or None."""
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


def regular_glyphs() -> dict:
    """Code point -> 16 row bytes of the console font's regular face."""
    with open(FONT, encoding="utf-8") as f:
        text = f.read()
    table = text[text.index("font_console16_cp[") :]
    table = table[table.index("{") + 1 : table.index("};")]
    cps = [int(v, 16) for v in re.findall(r"0x([0-9a-f]{4})", table)]
    face = text[text.index("font_console16_regular[") :]
    rows = re.findall(r"\{((?:0x[0-9a-f]{2}, ){15}0x[0-9a-f]{2})\}", face)
    return {cp: bytes(int(b, 16) for b in r.split(", ")) for cp, r in zip(cps, rows)}


def cells_showing(width: int, height: int, pixels: bytes, glyph: bytes) -> int:
    """How many 8x16 cells from the origin draw `glyph`: every set bit one
    colour, every clear bit another."""
    found = 0
    for y0 in range(0, height - 15, 16):
        for x0 in range(0, width - 7, 8):
            ink = paper = None
            ok = True
            for y in range(16):
                row = pixels[
                    ((y0 + y) * width + x0) * 3 : ((y0 + y) * width + x0 + 8) * 3
                ]
                for x in range(8):
                    px = row[x * 3 : x * 3 + 3]
                    if glyph[y] & (0x80 >> x):
                        ink = ink or px
                        ok = px == ink
                    else:
                        paper = paper or px
                        ok = px == paper
                    if not ok:
                        break
                if not ok:
                    break
            if ok and ink is not None and ink != paper:
                found += 1
    return found


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
class UnicodeKeyboardTest(unittest.TestCase):
    session: QemuSession

    @classmethod
    def setUpClass(cls):
        # Screendumps (_screen) are written here.
        cls.tmpdir = tempfile.mkdtemp(prefix="wasmos-unicode-kbd-")

        def german_everywhere(tree):
            # Whichever layout file the build's vt reads holds the German layout.
            installed = os.path.join(tree, "system", "keymaps")
            for name in os.listdir(installed):
                if name.endswith(".kmap"):
                    shutil.copyfile(
                        os.path.join(KEYMAPS, "de-nodeadkeys.kmap"),
                        os.path.join(installed, name),
                    )

        cfg = replace(default_config(), volume_prepare=german_everywhere)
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
        shutil.rmtree(cls.tmpdir, ignore_errors=True)

    def _command(self, command: str, expect: bytes = b"wamos> "):
        start = self.session.send_command(command, timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, expect, timeout_s=30),
            f"no {expect!r} after {command!r}.\n--- tail ---\n{self.session.tail()}\n",
        )
        return start

    def _type(self, text: str):
        for name in sendkey_names(text):
            self.session.monitor.hmp(f"sendkey {name}")
            self.session._pump(0.1)

    def _shot(self, name: str):
        path = os.path.join(self.tmpdir, f"{name}.ppm")
        self.session.monitor.screendump(path, fmt="ppm")
        return read_ppm(path)

    def _focused(self, name: str):
        width, _height, pixels = self._shot(name)
        return focused_box(width, pixels)

    def test_0_the_german_layout_is_loaded(self):
        self.assertTrue(
            self.session.expect_from(0, LOADED, timeout_s=60),
            f"the vt never loaded the layout file\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_1_a_text_slot_receives_and_shows_utf8(self):
        self._command("tty -s 2", expect=b"WAMOS CLI")
        self._command("tty 2")
        mark = self.session.mark()
        self._type("echo " + TEXT + "\n")
        self.assertTrue(
            self.session.expect_from(mark, b"echo " + UTF8, timeout_s=30),
            f"the shell did not echo {UTF8!r}\n--- tail ---\n{self.session.tail()}\n",
        )
        printed = re.compile(rb"\n" + re.escape(UTF8) + rb"\r?\n")
        self.assertTrue(
            self.session.expect_from(mark, printed, timeout_s=30),
            f"echo did not print {UTF8!r}\n--- tail ---\n{self.session.tail()}\n",
        )
        # Backspace removes ü's two bytes together.
        mark = self.session.mark()
        self._type("echo ab" + "ü" + "\b" + "c\n")
        self.assertTrue(
            self.session.expect_from(mark, re.compile(rb"\nabc\r?\n"), timeout_s=30),
            f"Backspace left part of a character\n--- tail ---\n{self.session.tail()}\n",
        )

        glyphs = regular_glyphs()
        missing = list(GERMAN)
        deadline = time.monotonic() + SETTLE_S
        while missing and time.monotonic() < deadline:
            width, height, pixels = self._shot("vt2")
            missing = [
                ch
                for ch in missing
                if not cells_showing(width, height, pixels, glyphs[ord(ch)])
            ]
            if missing:
                self.session._pump(0.5)
        self.assertEqual(
            missing, [], "the text slot does not show these characters' glyphs"
        )

    def test_2_the_graphical_terminal_types_utf8(self):
        self._command("tty 0")
        await_desktop_apps(self.session)
        earlier = self._focused("desktop")
        start = self.session.send_command("spawn terminal")
        self.assertTrue(
            self.session.expect_from(start, SESSION, timeout_s=90),
            f"the terminal opened no session.\n--- tail ---\n{self.session.tail()}\n",
        )
        # The terminal's window has the focus once the focus border moved.
        deadline = time.monotonic() + SETTLE_S
        while self._focused("terminal") in (None, earlier):
            self.assertLess(
                time.monotonic(), deadline, "the terminal's window never showed"
            )
            self.session._pump(0.5)
        self.session._pump(2.0)
        self._type("mkdir /tmp/" + GERMAN + "\n")
        want = GERMAN.encode("utf-8")
        found = False
        self._command("cd /tmp")
        for _ in range(10):
            start = self._command("ls")
            if want in bytes(self.session.buf[start:]):
                found = True
                break
            self.session._pump(1.0)
        self._command("cd /")
        self.assertTrue(
            found,
            f"/tmp holds no directory named {want!r}\n--- tail ---\n{self.session.tail()}\n",
        )


if __name__ == "__main__":
    unittest.main()

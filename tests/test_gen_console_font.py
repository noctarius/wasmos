"""The console font generator (scripts/gen_console_font.py).

It reads Terminus Font's 8x16 BDF faces, keeps one sorted code point table for the
regular and bold faces (refusing faces that cover different sets, a glyph that
is not 8x16, or faces without U+FFFD, the box for missing code points), and
writes the renderer's header, the kernel's ASCII header and the licence file
with the font's copyright and licence. The fixture is a few hand-written BDF glyphs; nothing
here downloads.
"""

import os
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from scripts import gen_console_font as gen

ROWS_A = [
    "00",
    "00",
    "3C",
    "42",
    "42",
    "42",
    "42",
    "7E",
    "42",
    "42",
    "42",
    "42",
    "00",
    "00",
    "00",
    "00",
]
ROWS_BOX = [
    "00",
    "00",
    "7E",
    "42",
    "42",
    "42",
    "42",
    "42",
    "42",
    "42",
    "42",
    "7E",
    "00",
    "00",
    "00",
    "00",
]


def glyph(cp, rows, bbx="8 16 0 -4"):
    return "\n".join(
        [
            f"STARTCHAR U+{cp:04X}",
            f"ENCODING {cp}",
            f"BBX {bbx}",
            "BITMAP",
            *rows,
            "ENDCHAR",
        ]
    )


def bdf(*glyphs):
    head = ["STARTFONT 2.1", 'COPYRIGHT "Copyright (C) Test"', f"CHARS {len(glyphs)}"]
    return "\n".join(head + list(glyphs) + ["ENDFONT", ""])


def ascii_glyphs(extra=()):
    return [glyph(cp, ROWS_A) for cp in range(0x20, 0x7F)] + list(extra)


class ConsoleFontGeneratorTest(unittest.TestCase):
    def sources(self, regular, bold):
        return {"ter-u16n.bdf": regular, "ter-u16b.bdf": bold, "OFL.TXT": "OFL text\n"}

    def test_faces_share_one_sorted_table_with_the_replacement(self):
        extra = [glyph(0xFFFD, ROWS_BOX), glyph(0x00F6, ROWS_A)]
        src = self.sources(bdf(*ascii_glyphs(extra)), bdf(*ascii_glyphs(extra)))
        cps, faces, copyright_ = gen.build_faces(src)
        self.assertEqual(cps, sorted(cps))
        self.assertEqual(cps[-1], 0xFFFD)
        self.assertIn(0xF6, cps)
        self.assertEqual(
            faces["regular"][cps.index(0xFFFD)], bytes(int(r, 16) for r in ROWS_BOX)
        )
        self.assertEqual(copyright_, "Copyright (C) Test")
        text = gen.emit_console(cps, faces, copyright_, "OFL text\n")
        self.assertIn(f"#define FONT_CONSOLE16_REPLACEMENT {cps.index(0xFFFD)}u", text)
        self.assertIn(" * OFL text", text)
        self.assertIn("/* U+00F6 ö */", text)

    def test_the_licence_file_credits_the_source_without_its_name(self):
        """The licence file installed on the ESP carries the font's copyright
        and OFL text, and describes the tables as derived from Terminus Font,
        not as that font (its Reserved Font Name)."""
        extra = [glyph(0xFFFD, ROWS_BOX)]
        src = self.sources(bdf(*ascii_glyphs(extra)), bdf(*ascii_glyphs(extra)))
        with tempfile.TemporaryDirectory() as tmp:
            names = gen.generate(src, tmp)
            self.assertIn("OFL-console-font.txt", names)
            with open(os.path.join(tmp, "OFL-console-font.txt"), encoding="utf-8") as f:
                text = f.read()
        self.assertIn("Derived from Terminus Font", text)
        self.assertIn("it is not\n  Terminus Font", text)
        self.assertIn("Copyright (C) Test", text)
        self.assertTrue(text.endswith("OFL text\n"))

    def test_faces_covering_different_sets_are_refused(self):
        src = self.sources(
            bdf(*ascii_glyphs([glyph(0xFFFD, ROWS_BOX), glyph(0xF6, ROWS_A)])),
            bdf(*ascii_glyphs([glyph(0xFFFD, ROWS_BOX)])),
        )
        with self.assertRaises(gen.GenError):
            gen.build_faces(src)

    def test_a_face_without_the_replacement_is_refused(self):
        src = self.sources(bdf(*ascii_glyphs()), bdf(*ascii_glyphs()))
        with self.assertRaises(gen.GenError):
            gen.build_faces(src)

    def test_a_glyph_of_another_size_is_refused(self):
        with self.assertRaises(gen.GenError):
            gen.parse_bdf(bdf(glyph(0x41, ROWS_A[:14], bbx="8 14 0 -4")))

    def test_the_ascii_header_holds_the_95_printable_glyphs(self):
        extra = [glyph(0xFFFD, ROWS_BOX)]
        src = self.sources(bdf(*ascii_glyphs(extra)), bdf(*ascii_glyphs(extra)))
        cps, faces, copyright_ = gen.build_faces(src)
        text = gen.emit_ascii(cps, faces, copyright_, "OFL text\n")
        self.assertIn("static const uint8_t font_8x16[95][16]", text)
        self.assertEqual(text.count("/* U+00"), 95)


if __name__ == "__main__":
    unittest.main()

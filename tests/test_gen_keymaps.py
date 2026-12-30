"""The keymap generator's XKB resolution (scripts/gen_keymaps.py).

The generator turns an XKB layout into the vt's .kmap rows: includes are
followed in order, a later key merges into an earlier one a level at a time
(an empty level keeps what was there; `augment` fills only empty levels;
`replace` starts the key afresh), keysyms become code points through
keysymdef.h, evdev key names become set-1 scancodes, and a key's type decides
which levels count. A whole run writes a .kmap for every layout and variant of
the registry (rules/base.xml), skips one it cannot resolve, removes a .kmap it
no longer writes, and writes the Kconfig menu: a switch per layout file, a
variant's depending on its layout's, and the default-layout choice, each
option depending on its switch. The fixture is a few lines in XKB syntax, not
the upstream tree; nothing here downloads.
"""

import os
import shutil
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from scripts import gen_keymaps as gen

KEYSYMDEF = """
#define XK_space                         0x0020  /* U+0020 SPACE */
#define XK_1                             0x0031  /* U+0031 DIGIT ONE */
#define XK_exclam                        0x0021  /* U+0021 EXCLAMATION MARK */
#define XK_less                          0x003c  /* U+003C LESS-THAN SIGN */
#define XK_greater                       0x003e  /* U+003E GREATER-THAN SIGN */
#define XK_bar                           0x007c  /* U+007C VERTICAL LINE */
#define XK_brokenbar                     0x00a6  /* U+00A6 BROKEN BAR */
#define XK_q                             0x0071  /* U+0071 LATIN SMALL LETTER Q */
#define XK_Q                             0x0051  /* U+0051 LATIN CAPITAL LETTER Q */
#define XK_at                            0x0040  /* U+0040 COMMERCIAL AT */
#define XK_e                             0x0065  /* U+0065 LATIN SMALL LETTER E */
#define XK_E                             0x0045  /* U+0045 LATIN CAPITAL LETTER E */
#define XK_EuroSign                      0x20ac  /* U+20AC EURO SIGN */
#define XK_ordmasculine                  0x00ba  /* U+00BA MASCULINE ORDINAL INDICATOR */
#define XK_masculine                     0x00ba  /* deprecated alias for ordmasculine */
#define XK_asciicircum                   0x005e  /* U+005E CIRCUMFLEX ACCENT */
#define XK_degree                        0x00b0  /* U+00B0 DEGREE SIGN */
#define XK_dead_circumflex               0xfe52
#define XK_Return                        0xff0d  /* U+000D CARRIAGE RETURN */
#define XK_Tab                           0xff09  /* U+0009 CHARACTER TABULATION */
#define XK_ISO_Left_Tab                  0xfe20
#define XK_Shift_L                       0xffe1  /* Left shift */
#define XK_KP_Home                       0xff95
#define XK_KP_7                          0xffb7  /*<U+0037 DIGIT SEVEN>*/
#define XK_KP_Multiply                   0xffaa  /*<U+002A ASTERISK>*/
#define XK_VoidSymbol                    0xffffff  /* Void symbol */
"""

KEYCODES = """
default xkb_keycodes "evdev" {
\tminimum = 8;
\t<TLDE> = 49;
\t<AE01> = 10;
\t<TAB> = 23;
\t<AD01> = 24;
\t<AD03> = 26;
\t<RTRN> = 36;
\t<LFSH> = 50;
\t<AB07> = 58;
\t<SPCE> = 65;
\t<KP7> = 79;
\t<KPMU> = 63;
\t<LSGT> = 94;
\t<AB11> = 97;
\t<KPDV> = 106;
\talias <AC12> = <LSGT>;
};
"""

SYMBOLS = {
    "pc": """
default partial alphanumeric_keys modifier_keys
xkb_symbols "pc105" {
    key <TAB> {[ Tab, ISO_Left_Tab ]};
    key <RTRN> {[ Return ]};
    key <LSGT> {[ less, greater, bar, brokenbar ]};
    key <SPCE> {[ space ]};
    key <LFSH> {[ Shift_L ]};
    include "keypad(x11)"
};
""",
    "keypad": """
xkb_symbols "x11" {
    key <KPMU> {
        type="CTRL+ALT",
        symbols[Group1]= [ KP_Multiply, KP_Multiply, KP_Multiply, KP_Multiply, XF86_ClearGrab ]
    };
    key <KP7> { [ KP_Home, KP_7 ] };
    key <KPDV> { [ KP_Multiply ] };
};
""",
    "latin": """
default partial
xkb_symbols "basic" {
    key <AE01> {[ 1, exclam ]};
    key <AD01> {[ q, Q, at ]};
    key <AD03> {[ e, E ]};
    key <AB07> {[ e, E, U00B5, masculine ]};
    key <AB11> {[ q, Q ]};
};
""",
    "xx": """
// A layout: its default section over latin, a variant over the default.
default
xkb_symbols "basic" {
    include "latin"
    name[Group1]="Test";
    key <TLDE> {[ dead_circumflex, degree ]};
    key <AD03> {[ NoSymbol, NoSymbol, EuroSign, 0x10020ac ]};
};

partial
xkb_symbols "nodeadkeys" {
    include "xx(basic)"
    key <TLDE> {[ asciicircum ]};
    augment key <AD01> {[ e, E, EuroSign, EuroSign ]};
};

partial
xkb_symbols "replaced" {
    include "xx(basic)"
    replace key <AD01> {[ e ]};
};

partial
xkb_symbols "voided" {
    include "xx(basic)"
    key <AE01> {[ any, none ]};
    key <AD01> {[ NoSymbol, VOIDSYMBOL ]};
    key <AB07> {[ U3B, U458 ]};
};

partial
xkb_symbols "broken" {
    include "latin"
    key <AE01> {[ nosuchsym ]};
};
""",
    "yy": """
// Clears every key of pc that types a character.
default
xkb_symbols "basic" {
    key <TAB> {[ VoidSymbol, VoidSymbol ]};
    key <RTRN> {[ VoidSymbol ]};
    key <LSGT> {[ VoidSymbol, VoidSymbol, VoidSymbol, VoidSymbol ]};
    key <SPCE> {[ VoidSymbol ]};
    key <KPMU> {[ VoidSymbol, VoidSymbol, VoidSymbol, VoidSymbol ]};
};
""",
}

# A registry in rules/base.xml's shape: xx with three variants (one that
# cannot resolve), yy (types nothing), and zz (no symbols file).
REGISTRY = """<?xml version="1.0" encoding="UTF-8"?>
<xkbConfigRegistry version="1.1">
  <modelList/>
  <layoutList>
    <layout>
      <configItem><name>xx</name><description>Test "X"</description></configItem>
      <variantList>
        <variant><configItem><name>nodeadkeys</name>
          <description>Test (no dead keys)</description></configItem></variant>
        <variant><configItem><name>broken</name>
          <description>Test (broken)</description></configItem></variant>
        <variant><configItem><name>voided</name>
          <description>Test (voided)</description></configItem></variant>
      </variantList>
    </layout>
    <layout>
      <configItem><name>yy</name><description>Silent</description></configItem>
      <variantList/>
    </layout>
    <layout>
      <configItem><name>zz</name><description>Missing</description></configItem>
      <variantList>
        <variant><configItem><name>v</name>
          <description>Missing (v)</description></configItem></variant>
      </variantList>
    </layout>
    <layout>
      <configItem><name>us</name><description>English (US)</description></configItem>
    </layout>
  </layoutList>
</xkbConfigRegistry>
"""

SYMBOLS["us"] = """
default
xkb_symbols "basic" {
    include "latin"
};
"""


class FakeSources:
    """gen_keymaps.Sources over the fixture instead of the archives."""

    def __init__(self, registry=REGISTRY):
        self.files = {
            "include/X11/keysymdef.h": KEYSYMDEF,
            "keycodes/evdev": KEYCODES,
            "COPYING": "Copyright (c) 1996  X Consortium\n\nPermission notice.\n",
            "rules/base.xml": registry,
        }
        self.files.update({"symbols/" + k: v for k, v in SYMBOLS.items()})
        self.sha = {"xkeyboard-config": "0" * 64, "xorgproto": "1" * 64}

    def symbols(self):
        return dict(SYMBOLS)


def rows(layout, variant=None):
    by_name, by_value = gen.parse_keysymdef(KEYSYMDEF)
    keycodes = gen.parse_keycodes(KEYCODES)
    db = gen.SymbolsDB(SYMBOLS)
    return gen.layout_rows(db, keycodes, by_name, by_value, layout, variant)


class KeymapGeneratorTest(unittest.TestCase):
    def test_include_chain_and_level_merge(self):
        r = rows("xx")
        self.assertEqual(r[0x02], [ord("1"), ord("!"), 0, 0], "latin via include")
        # NoSymbol levels keep latin's e/E; levels 3-4 come from the layout.
        self.assertEqual(r[0x12], [ord("e"), ord("E"), 0x20AC, 0x20AC])
        self.assertEqual(r[0x29], [0, 0xB0, 0, 0], "a dead key types nothing")

    def test_variant_overrides_and_augments(self):
        r = rows("xx", "nodeadkeys")
        # A one-level override replaces level 1 and keeps degree.
        self.assertEqual(r[0x29], [ord("^"), 0xB0, 0, 0])
        # augment fills only the empty fourth level.
        self.assertEqual(r[0x10], [ord("q"), ord("Q"), ord("@"), 0x20AC])

    def test_replace_starts_the_key_afresh(self):
        r = rows("xx", "replaced")
        self.assertEqual(
            r[0x10], [ord("e"), ord("e"), 0, 0], "one level: Shift types it too"
        )

    def test_keysyms_to_code_points(self):
        r = rows("xx")
        self.assertEqual(
            r[0x32], [ord("e"), ord("E"), 0xB5, 0xBA], "U00B5 and an alias"
        )
        self.assertEqual(r[0x1C], [0x0A, 0x0A, 0, 0], "Return is the line terminator")
        self.assertEqual(r[0x0F], [0x09, 0x09, 0, 0], "ISO_Left_Tab is a tab")
        self.assertEqual(r[0x39], [0x20, 0x20, 0, 0])
        self.assertNotIn(0x2A, r, "Shift_L types nothing: no row")

    def test_keycodes_to_scancodes(self):
        r = rows("xx")
        self.assertEqual(
            r[0x56], [ord("<"), ord(">"), ord("|"), 0xA6], "<LSGT> is 0x56"
        )
        self.assertEqual(r[0x73][0], ord("q"), "KEY_RO (89) is set-1 0x73")
        self.assertEqual(
            gen.scancode_of(106), None, "keys above 88 without a set-1 code"
        )

    def test_keypad_types(self):
        r = rows("xx")
        self.assertEqual(r[0x37], [0x2A] * 4, "CTRL+ALT type: levels 1-4")
        self.assertNotIn(
            0x47, r, "KEYPAD: level 2 is Num Lock's, KP_Home types nothing"
        )

    def test_unknown_keysym_is_an_error(self):
        db = gen.SymbolsDB({"pc": 'xkb_symbols "a" { key <SPCE> {[ nosuchsym ]}; };'})
        by_name, by_value = gen.parse_keysymdef(KEYSYMDEF)
        with self.assertRaises(gen.GenError):
            gen.layout_rows(
                db, gen.parse_keycodes(KEYCODES), by_name, by_value, "pc", None
            )

    def test_emitted_file_round_trips_its_rows(self):
        r = rows("xx", "nodeadkeys")
        sha = {"xkeyboard-config": "0" * 64, "xorgproto": "1" * 64}
        text = gen.emit_kmap("xx", "nodeadkeys", r, sha, "Notice line")
        self.assertIn("name xx-nodeadkeys\n", text)
        self.assertIn("# Notice line\n", text)
        parsed = {}
        for line in text.splitlines():
            if line.startswith("0x"):
                vals = [int(v, 16) for v in line.split()]
                parsed[vals[0]] = vals[1:]
        self.assertEqual(parsed, r)

    def test_nosymbol_keeps_and_voidsymbol_clears_a_level(self):
        r = rows("xx", "voided")
        # "any" is NoSymbol: latin's 1 stays; "none" is VoidSymbol: Shift's !
        # is cleared. NOSYMBOL/VOIDSYMBOL read in any case.
        self.assertEqual(r[0x02], [ord("1"), 0, 0, 0])
        self.assertEqual(r[0x10][:2], [ord("q"), 0])
        self.assertEqual(r[0x32][:2], [0x3B, 0x458], "U<hex> of any length")


class KeymapRunTest(unittest.TestCase):
    """A whole run of the generator over the fixture registry."""

    def setUp(self):
        self.out = tempfile.mkdtemp(prefix="gen-keymaps-")
        self.addCleanup(shutil.rmtree, self.out, True)

    def run_gen(self, registry=REGISTRY):
        skipped = []
        written = gen.generate(FakeSources(registry), self.out, skipped.append)
        return written, skipped

    def test_every_resolvable_layout_and_variant_is_written(self):
        written, skipped = self.run_gen()
        self.assertEqual(
            sorted(f for f in written if f.endswith(".kmap")),
            ["us.kmap", "xx-nodeadkeys.kmap", "xx-voided.kmap", "xx.kmap"],
        )
        self.assertIn(gen.LICENSE_FILE, written)
        self.assertIn(gen.KCONFIG_FILE, written)
        reasons = {line.split(":")[0]: line for line in skipped}
        self.assertIn("unknown keysym nosuchsym", reasons["skipped xx-broken"])
        self.assertIn("types no character", reasons["skipped yy"])
        self.assertIn("symbols/zz not found", reasons["skipped zz"])
        self.assertIn("its layout zz is skipped", reasons["skipped zz-v"])
        with open(os.path.join(self.out, "xx-nodeadkeys.kmap"), encoding="utf-8") as f:
            self.assertIn("name xx-nodeadkeys\n", f.read())

    def test_a_kmap_no_longer_generated_is_removed(self):
        stale = os.path.join(self.out, "gone.kmap")
        with open(stale, "w") as f:
            f.write("name gone\n")
        self.run_gen()
        self.assertFalse(os.path.exists(stale))

    def test_the_kconfig_menu(self):
        self.run_gen()
        with open(os.path.join(self.out, gen.KCONFIG_FILE), encoding="utf-8") as f:
            text = f.read()
        blocks = {}
        for block in text.split("\n\n"):
            lines = block.strip().splitlines()
            if lines and lines[0].startswith("config "):
                blocks[lines[0][len("config ") :]] = lines[1:]
        self.assertEqual(blocks["WASMOS_KEYMAP_XX"], ['\tbool "Test \\"X\\""'])
        self.assertEqual(
            blocks["WASMOS_KEYMAP_XX_NODEADKEYS"],
            ['\tbool "Test (no dead keys)"', "\tdepends on WASMOS_KEYMAP_XX"],
        )
        self.assertEqual(
            blocks["WASMOS_KEYMAP_US"], ['\tbool "English (US)"', "\tdefault y"]
        )
        self.assertEqual(
            blocks["WASMOS_KEYMAP_DEFAULT_XX_VOIDED"],
            ['\tbool "Test (voided)"', "\tdepends on WASMOS_KEYMAP_XX_VOIDED"],
        )
        self.assertNotIn("WASMOS_KEYMAP_XX_BROKEN", blocks)
        self.assertNotIn("WASMOS_KEYMAP_DEFAULT_YY", blocks)
        choice = text[text.index("choice\n") : text.index("endchoice")]
        self.assertIn("\tdefault WASMOS_KEYMAP_DEFAULT_US\n", choice)
        self.assertEqual(choice.count("config WASMOS_KEYMAP_DEFAULT_"), 4)

    def test_the_kconfig_menu_loads_in_kconfiglib(self):
        try:
            import kconfiglib
        except ImportError:
            self.skipTest("kconfiglib is not installed")
        self.run_gen()
        top = os.path.join(self.out, "Kconfig.top")
        with open(top, "w") as f:
            f.write(
                'mainmenu "test"\nsource "%s"\n'
                % os.path.join(self.out, gen.KCONFIG_FILE)
            )
        kconf = kconfiglib.Kconfig(top, warn_to_stderr=False)
        syms = kconf.syms
        self.assertEqual(syms["WASMOS_KEYMAP_US"].str_value, "y")
        self.assertEqual(syms["WASMOS_KEYMAP_DEFAULT_US"].str_value, "y")
        # A variant's switch is offered only once its layout's is on, and an
        # option of the default choice only once its switch is.
        self.assertEqual(syms["WASMOS_KEYMAP_XX_NODEADKEYS"].visibility, 0)
        self.assertEqual(syms["WASMOS_KEYMAP_DEFAULT_XX"].visibility, 0)
        syms["WASMOS_KEYMAP_XX"].set_value("y")
        syms["WASMOS_KEYMAP_XX_NODEADKEYS"].set_value("y")
        self.assertEqual(syms["WASMOS_KEYMAP_XX_NODEADKEYS"].str_value, "y")
        syms["WASMOS_KEYMAP_DEFAULT_XX_NODEADKEYS"].set_value("y")
        self.assertEqual(syms["WASMOS_KEYMAP_DEFAULT_XX_NODEADKEYS"].str_value, "y")
        self.assertEqual(syms["WASMOS_KEYMAP_DEFAULT_US"].str_value, "n")

    def test_the_registry_lists_layouts_then_their_variants(self):
        self.assertEqual(
            gen.parse_registry(REGISTRY)[:3],
            [
                ("xx", None, 'Test "X"'),
                ("xx", "nodeadkeys", "Test (no dead keys)"),
                ("xx", "broken", "Test (broken)"),
            ],
        )

    def test_a_missing_default_layout_fails_the_run(self):
        registry = REGISTRY.replace("<name>us</name>", "<name>uu</name>")
        with self.assertRaises(gen.GenError):
            self.run_gen(registry)


if __name__ == "__main__":
    unittest.main()

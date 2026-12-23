"""make_wasmos_app's app manifest and asset table (.wap v14 and later).

The packer turns a linker manifest's [app] tables into the package's
app.manifest asset -- deterministic CBOR written with TinyCBOR -- and packs each
icon the manifest names as an asset of its own, in a table placed where the mem
hints end. An SVG icon TinyVG draws the same is packed as TinyVG, named with the
.tvg extension (the manifest's "icon" names that asset); any other stays SVG. docs/architecture/13-runtime-and-packaging.md ("App Manifest") is the
contract; src/drivers/include/wasmos_wap_format.h the layout.

GOLDEN_MANIFEST is also the fixture of the libsys reader's host test
(tests/unit/test_wap_meta.c), so the writer and the reader are pinned to the
same bytes.
"""

import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

from scripts.qemu_test_framework import default_host_tool_path

GOLDEN_TOML = """\
version = 1
[package]
name = "editor"
entry = "main"
kind = "app"
wants_gui = true

[app]
display_name = "Text Editor"
version = "0.3.0"
category = "Utilities"
description = "Edit plain text"
icon = "ic/edit.svg"

[[app.document]]
name = "Plain text"
extensions = ["txt", "md"]
role = "editor"

[[app.launcher]]
args = []

[[app.launcher]]
name = "New Window"
args = ["--new"]
"""

GOLDEN_MANIFEST = bytes.fromhex(
    "a76469636f6e68656469742e7476676776657273696f6e65302e332e306863617465676f7279695574696c69"
    "7469657369646f63756d656e747381a3646e616d656a506c61696e207465787464726f6c6566656469746f72"
    "6a657874656e73696f6e738263747874626d64696c61756e636865727382a1646172677380a2646172677381"
    "652d2d6e6577646e616d656a4e65772057696e646f776b6465736372697074696f6e6f4564697420706c6169"
    "6e20746578746c646973706c61795f6e616d656b5465787420456469746f72"
)

ICON = (
    b'<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">'
    b'<path d="M4 4h16v16H4z" fill="#000"/></svg>'
)

# wasmos_app_header_t: magic, version, header_size, flags, name_len, entry_len,
# wasm_size, dep_count, cap_count, mem_hint_count, compiled_count, subsystem_tag,
# region_count, signature_size, asset_count, asset_offset, asset_size,
# native_abi.
HEADER = "<8sHHIIIIIIII8sIIIIII"
FLAG_WANTS_GUI = 1 << 7
FORMAT_CBOR = 1
FORMAT_SVG = 2
FORMAT_TVG = 3
TVG_MAGIC = b"\x72\x56\x01"
# An icon TinyVG cannot draw as nanosvg does: a dashed stroke.
DASHED = (
    '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">'
    '<path d="M4 4 L20 20" stroke="#000" stroke-width="2" stroke-linecap="round" '
    'stroke-dasharray="2 2"/></svg>'
)


def header(wap: bytes) -> dict:
    fields = struct.unpack_from(HEADER, wap, 0)
    names = (
        "magic version header_size flags name_len entry_len wasm_size dep_count "
        "cap_count mem_hint_count compiled_count tag region_count signature_size "
        "asset_count asset_offset asset_size native_abi"
    ).split()
    return dict(zip(names, fields))


def assets(wap: bytes, hdr: dict) -> list:
    out = []
    off = hdr["asset_offset"]
    for _ in range(hdr["asset_count"]):
        fmt, nlen, size = struct.unpack_from("<HHI", wap, off)
        off += 8
        name = wap[off : off + nlen].decode()
        off += nlen
        out.append((fmt, name, wap[off : off + size]))
        off += size
    return out


class AppManifestTest(unittest.TestCase):
    def setUp(self):
        self.packer = Path(default_host_tool_path("make_wasmos_app"))
        self.assertTrue(self.packer.exists(), f"{self.packer} must exist")
        self._td = tempfile.TemporaryDirectory()
        self.td = Path(self._td.name)
        (self.td / "ic").mkdir()
        (self.td / "ic" / "edit.svg").write_bytes(ICON)
        self.wasm = self.td / "dummy.wasm"
        self.wasm.write_bytes(b"\x00asm\x01\x00\x00\x00")

    def tearDown(self):
        self._td.cleanup()

    def write(self, text: str) -> Path:
        manifest = self.td / "linker.metadata"
        manifest.write_text(text, encoding="utf-8")
        return manifest

    def svg2tvg(self, svg: Path):
        out = self.td / "converted.tvg"
        result = subprocess.run(
            [str(self.packer), "--svg2tvg", str(svg), str(out)],
            capture_output=True,
            text=True,
        )
        return result, (out.read_bytes() if result.returncode == 0 else None)

    def pack(self, text: str, extra=()):
        out = self.td / "out.wap"
        result = subprocess.run(
            [
                str(self.packer),
                "--manifest",
                str(self.write(text)),
                "--in",
                str(self.wasm),
                "--out",
                str(out),
                *extra,
            ],
            capture_output=True,
            text=True,
        )
        return result, (out.read_bytes() if result.returncode == 0 else None)

    def test_the_manifest_encodes_to_the_golden_bytes(self):
        out = self.td / "m.cbor"
        result = subprocess.run(
            [
                str(self.packer),
                "--print-app-manifest",
                str(self.write(GOLDEN_TOML)),
                str(out),
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out.read_bytes().hex(), GOLDEN_MANIFEST.hex())

    def test_a_system_call_table_tags_only_a_native_package(self):
        """--native-abi names the system-call table of a native image; a wasm
        package has none, so the packer refuses it rather than write a tag the
        kernel would read as a ring-3 image."""
        result, wap = self.pack(GOLDEN_TOML, ("--native-abi", "ring3"))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not native", result.stderr)
        self.assertIsNone(wap)

    def test_assets_sit_where_the_header_says(self):
        result, wap = self.pack(GOLDEN_TOML)
        self.assertEqual(result.returncode, 0, result.stderr)
        hdr = header(wap)
        self.assertEqual(hdr["version"], 16)
        self.assertEqual(hdr["header_size"], struct.calcsize(HEADER))
        self.assertEqual(hdr["native_abi"], 0)
        self.assertTrue(hdr["flags"] & FLAG_WANTS_GUI)
        # Header, name, entry, no deps/caps/regions, two 12-byte mem hints.
        self.assertEqual(
            hdr["asset_offset"],
            hdr["header_size"] + hdr["name_len"] + hdr["entry_len"] + 24,
        )
        table = assets(wap, hdr)
        converted, tvg = self.svg2tvg(self.td / "ic" / "edit.svg")
        self.assertEqual(converted.returncode, 0, converted.stderr)
        self.assertTrue(tvg.startswith(TVG_MAGIC))
        self.assertEqual(
            table,
            [
                (FORMAT_CBOR, "app.manifest", GOLDEN_MANIFEST),
                (FORMAT_TVG, "edit.tvg", tvg),
            ],
        )
        # The payload follows the table directly.
        payload = hdr["asset_offset"] + hdr["asset_size"]
        self.assertEqual(
            wap[payload : payload + hdr["wasm_size"]], self.wasm.read_bytes()
        )

    def test_a_package_without_an_app_table_has_no_assets(self):
        result, wap = self.pack(
            'version = 1\n[package]\nname = "svc"\nentry = "main"\nkind = "service"\n'
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        hdr = header(wap)
        self.assertEqual(
            (hdr["asset_count"], hdr["asset_offset"], hdr["asset_size"]), (0, 0, 0)
        )
        self.assertFalse(hdr["flags"] & FLAG_WANTS_GUI)

    def test_app_keys_do_not_leak_into_the_package_table(self):
        # [[app.document]] has a `name` key, as [package] does.
        result, wap = self.pack(GOLDEN_TOML)
        self.assertEqual(result.returncode, 0, result.stderr)
        hdr = header(wap)
        name = wap[hdr["header_size"] : hdr["header_size"] + hdr["name_len"]]
        self.assertEqual(name, b"editor")

    def test_a_hash_inside_a_string_is_not_a_comment(self):
        text = GOLDEN_TOML.replace(
            'description = "Edit plain text"', 'description = "Edit # text"  # comment'
        )
        out = self.td / "m.cbor"
        result = subprocess.run(
            [str(self.packer), "--print-app-manifest", str(self.write(text)), str(out)],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"Edit # text", out.read_bytes())
        self.assertNotIn(b"comment", out.read_bytes())

    def test_svg_icons_the_renderer_cannot_draw_fail_the_build(self):
        app = '[app]\ndisplay_name = "A"\nicon = "ic/bad.svg"\n'
        base = 'version = 1\n[package]\nname = "a"\nentry = "main"\nkind = "app"\n'
        svg = '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">{}</svg>'
        cases = {
            "text": svg.format(
                '<text x="1" y="9">A</text><rect width="4" height="4"/>'
            ),
            "a <use> reference": svg.format(
                '<defs><path id="p" d="M0 0h4v4z"/></defs><use href="#p"/>'
            ),
            "a stylesheet": svg.format(
                '<style>.a{fill:red}</style><rect class="a" width="4" height="4"/>'
            ),
            "no shape": svg.format(""),
            # A horizontal line is a shape, but with no width/height/viewBox
            # the image takes the shapes' bounds, which are 0 high.
            "no size": '<svg xmlns="http://www.w3.org/2000/svg">'
            '<path d="M0 5 L10 5" stroke="#000"/></svg>',
            "not svg at all": "hello",
            "an element under a prefix bound to SVG": '<svg xmlns="http://www.w3.org/2000/svg" '
            'xmlns:s="http://www.w3.org/2000/svg" width="24" height="24">'
            '<rect width="4" height="4"/><s:path d="M0 0h4v4z"/></svg>',
            "a nested svg": svg.format(
                '<svg width="2" height="2"><rect width="2" height="2"/></svg>'
            ),
        }
        for why, body in cases.items():
            with self.subTest(why):
                (self.td / "ic" / "bad.svg").write_text(body)
                result, _ = self.pack(base + app)
                self.assertNotEqual(result.returncode, 0, f"packed despite {why}")
                self.assertIn("bad.svg", result.stderr)
                if why.startswith("no "):
                    self.assertIn(f"has {why}", result.stderr)

    def test_editor_markup_in_an_svg_icon_is_accepted(self):
        (self.td / "ic" / "ok.svg").write_text(
            '<?xml version="1.0"?>\n<!-- drawn by hand -->\n'
            '<svg xmlns="http://www.w3.org/2000/svg" '
            'xmlns:sodipodi="http://sodipodi.sourceforge.net/DTD/sodipodi-0.dtd" '
            'width="24" height="24"><title>ok</title><sodipodi:namedview/>'
            '<g><circle cx="12" cy="12" r="8" fill="none" stroke="#000"/></g></svg>'
        )
        result, _ = self.pack(
            'version = 1\n[package]\nname = "a"\nentry = "main"\nkind = "app"\n'
            '[app]\ndisplay_name = "A"\nicon = "ic/ok.svg"\n'
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_an_svg_icon_tinyvg_draws_differently_stays_svg(self):
        (self.td / "ic" / "dash.svg").write_text(DASHED)
        result, wap = self.pack(
            'version = 1\n[package]\nname = "a"\nentry = "main"\nkind = "app"\n'
            '[app]\ndisplay_name = "A"\nicon = "ic/dash.svg"\n'
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        table = assets(wap, header(wap))
        self.assertEqual(table[1], (FORMAT_SVG, "dash.svg", DASHED.encode()))

    def test_svg2tvg_names_what_it_cannot_convert(self):
        (self.td / "ic" / "dash.svg").write_text(DASHED)
        result, _ = self.svg2tvg(self.td / "ic" / "dash.svg")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("dashed stroke", result.stderr)

    def test_tvg_icons_are_checked_and_packed_as_they_are(self):
        converted, tvg = self.svg2tvg(self.td / "ic" / "edit.svg")
        self.assertEqual(converted.returncode, 0, converted.stderr)
        (self.td / "ic" / "own.tvg").write_bytes(tvg)
        app = (
            'version = 1\n[package]\nname = "a"\nentry = "main"\nkind = "app"\n'
            '[app]\ndisplay_name = "A"\nicon = "ic/own.tvg"\n'
        )
        result, wap = self.pack(app)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(assets(wap, header(wap))[1], (FORMAT_TVG, "own.tvg", tvg))
        cases = {
            "truncated": tvg[:-1],
            "not TinyVG": b"<svg/>",
            "version 2": tvg[:2] + b"\x02" + tvg[3:],
        }
        for why, body in cases.items():
            with self.subTest(why):
                (self.td / "ic" / "own.tvg").write_bytes(body)
                result, _ = self.pack(app)
                self.assertNotEqual(result.returncode, 0, f"packed despite {why}")
                self.assertIn("own.tvg", result.stderr)
                self.assertIn("TinyVG", result.stderr)

    def test_two_icons_packing_as_one_asset_fail_the_build(self):
        converted, tvg = self.svg2tvg(self.td / "ic" / "edit.svg")
        self.assertEqual(converted.returncode, 0, converted.stderr)
        (self.td / "ic" / "edit.tvg").write_bytes(tvg)
        result, _ = self.pack(
            'version = 1\n[package]\nname = "a"\nentry = "main"\nkind = "app"\n'
            '[app]\ndisplay_name = "A"\nicon = "ic/edit.svg"\n'
            '[[app.launcher]]\nargs = []\nicon = "ic/edit.tvg"\n'
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("edit.tvg", result.stderr)

    def test_invalid_app_tables_fail_the_build(self):
        base = 'version = 1\n[package]\nname = "a"\nentry = "main"\nkind = "app"\n'
        cases = {
            "unknown key": '[app]\ndisplay_name = "A"\ncolour = "red"\n',
            "no display_name": '[app]\nversion = "1"\n',
            "launcher without [app]": "[[app.launcher]]\nargs = []\n",
            "a role that is neither editor nor viewer": '[app]\ndisplay_name = "A"\n'
            '[[app.document]]\nname = "T"\nextensions = ["txt"]\nrole = "owner"\n',
            "an extension with a dot": '[app]\ndisplay_name = "A"\n'
            '[[app.document]]\nname = "T"\nextensions = [".txt"]\n',
            "a document without extensions": '[app]\ndisplay_name = "A"\n'
            '[[app.document]]\nname = "T"\n',
            "an icon that is neither svg nor tvg": '[app]\ndisplay_name = "A"\n'
            'icon = "ic/edit.png"\n',
            "a missing icon": '[app]\ndisplay_name = "A"\nicon = "ic/none.svg"\n',
            "a key given twice": '[app]\ndisplay_name = "A"\ndisplay_name = "B"\n',
            "an unknown app table": '[app]\ndisplay_name = "A"\n[[app.widget]]\n',
            "a value that is not a string": "[app]\ndisplay_name = 3\n",
        }
        for why, app in cases.items():
            with self.subTest(why):
                result, _ = self.pack(base + app)
                self.assertNotEqual(result.returncode, 0, f"packed despite {why}")
                self.assertTrue(result.stderr.strip(), f"no message for {why}")


if __name__ == "__main__":
    unittest.main()

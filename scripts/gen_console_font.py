#!/usr/bin/env python3
"""Generate the text console's bitmap font, derived from Terminus Font.

The framebuffer text renderers (src/drivers/gpu/framebuffer/render.c, linked by
the framebuffer, bochs and ramfb drivers) draw text cells with 8x16 glyphs
converted from Terminus Font's 16-pixel faces, ter-u16n (regular) and ter-u16b
(bold). This script writes, into src/drivers/gpu/framebuffer/:

- font_console16.h: every glyph of both faces, a sorted table of the code
  points they cover (one table for both: the faces cover the same set, which
  the script checks), and the index of U+FFFD, the box a code point without a
  glyph is drawn with;
- font_8x16.h: the printable ASCII glyphs (U+0020..U+007E) of the regular
  face, for the kernel's panic screen (src/kernel/framebuffer.c);
- OFL-console-font.txt: what the tables are derived from and the release's
  OFL.TXT (its copyright notice and the SIL Open Font License 1.1), installed
  on the ESP as system/licenses/OFL-console-font.txt beside the binaries that
  carry the glyphs (scripts/system/BUILD.py).

The tables are a Modified Version of Terminus Font in the OFL's sense (a
format conversion and, for font_8x16.h, a subset), so they are not named
after it: "Terminus Font" is the font's Reserved Font Name (OFL condition 3),
and appears here only to credit the source. Each header carries its
provenance (release, archive SHA-256, BDF files) and the copyright and licence
text. The generated files are checked in, so a build needs no network.

The release archive is downloaded once into a cache directory (default
<repo>/.cache/console-font, gitignored) and verified against the SHA-256 pinned
below; a cached archive whose checksum matches is not fetched again, and
without network access and without a valid cached copy the script fails and
says so.

Bumping the pin: point TERMINUS_VERSION at the new release, replace
TERMINUS_SHA256, regenerate and review the diff.

Usage: gen_console_font.py [--check] [--cache-dir DIR] [--out-dir DIR]
  --check   regenerate into a temporary directory and fail (exit 2) when a
            checked-in file differs; needs the cached archive or the network.
"""

import argparse
import hashlib
import os
import sys
import tarfile
import tempfile
import unicodedata
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
OUT_DIR = os.path.join(ROOT, "src", "drivers", "gpu", "framebuffer")
CACHE_DIR = os.path.join(ROOT, ".cache", "console-font")

TERMINUS_VERSION = "4.49.1"
TERMINUS_SERIES = "4.49"
TERMINUS_URL = (
    f"https://downloads.sourceforge.net/project/terminus-font/"
    f"terminus-font-{TERMINUS_SERIES}/terminus-font-{TERMINUS_VERSION}.tar.gz"
)
TERMINUS_SHA256 = "d961c1b781627bf417f9b340693d64fc219e0113ad3a3af1a3424c7aa373ef79"
TOP = f"terminus-font-{TERMINUS_VERSION}"

FACES = {"regular": "ter-u16n.bdf", "bold": "ter-u16b.bdf"}
WIDTH = 8
HEIGHT = 16
REPLACEMENT = 0xFFFD


class GenError(Exception):
    pass


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch(cache_dir):
    """The verified release archive; fetched if needed."""
    os.makedirs(cache_dir, exist_ok=True)
    path = os.path.join(cache_dir, os.path.basename(TERMINUS_URL))
    if os.path.exists(path) and _sha256(path) == TERMINUS_SHA256:
        return path
    tmp = path + ".part"
    try:
        with urllib.request.urlopen(TERMINUS_URL, timeout=60) as r, open(
            tmp, "wb"
        ) as f:
            f.write(r.read())
    except OSError as e:
        raise GenError(
            f"cannot download {TERMINUS_URL}: {e} (and no valid copy in {cache_dir})"
        )
    got = _sha256(tmp)
    if got != TERMINUS_SHA256:
        os.unlink(tmp)
        raise GenError(f"{TERMINUS_URL}: SHA-256 {got}, pinned {TERMINUS_SHA256}")
    os.replace(tmp, path)
    return path


def read_sources(archive):
    """The BDF faces and OFL.TXT of the release, as text by file name."""
    want = set(FACES.values()) | {"OFL.TXT"}
    out = {}
    with tarfile.open(archive) as tar:
        for m in tar.getmembers():
            name = m.name[len(TOP) + 1 :] if m.name.startswith(TOP + "/") else None
            if m.isfile() and name in want:
                out[name] = tar.extractfile(m).read().decode("utf-8")
    missing = want - set(out)
    if missing:
        raise GenError(f"missing from the archive: {', '.join(sorted(missing))}")
    return out


def parse_bdf(text):
    """(code point -> 16 row bytes, COPYRIGHT) of an 8x16 BDF face; every glyph
    must be 8x16 at offset (0, -4), Terminus's cell."""
    glyphs = {}
    copyright_ = None
    cp = None
    bbx = None
    rows = None
    for line in text.splitlines():
        word, _, rest = line.partition(" ")
        if word == "COPYRIGHT":
            copyright_ = rest.strip().strip('"')
        elif word == "STARTCHAR":
            cp, bbx, rows = None, None, None
        elif word == "ENCODING":
            cp = int(rest)
        elif word == "BBX":
            bbx = tuple(int(v) for v in rest.split())
        elif word == "BITMAP":
            rows = []
        elif word == "ENDCHAR":
            if cp is None or cp < 0:
                continue
            if bbx != (WIDTH, HEIGHT, 0, -4) or rows is None or len(rows) != HEIGHT:
                raise GenError(f"U+{cp:04X}: not an {WIDTH}x{HEIGHT} glyph (BBX {bbx})")
            glyphs[cp] = bytes(rows)
            rows = None
        elif rows is not None:
            rows.append(int(line.strip(), 16))
    if not glyphs:
        raise GenError("no glyphs")
    return glyphs, copyright_


def build_faces(sources):
    """(sorted code points, {face: [16-byte glyph per code point]}, copyright)."""
    faces = {}
    copyright_ = None
    for face, fname in FACES.items():
        glyphs, c = parse_bdf(sources[fname])
        faces[face] = glyphs
        copyright_ = copyright_ or c
    sets = {face: set(g) for face, g in faces.items()}
    first = next(iter(sets.values()))
    for face, s in sets.items():
        if s != first:
            raise GenError(
                f"the {face} face covers other code points than the regular one"
            )
    if REPLACEMENT not in first:
        raise GenError("no U+FFFD glyph to draw missing code points with")
    if max(first) > 0xFFFF:
        raise GenError("a code point above U+FFFF does not fit the 16-bit table")
    cps = sorted(first)
    return cps, {face: [g[cp] for cp in cps] for face, g in faces.items()}, copyright_


def _comment_block(lines):
    out = ["/*"]
    out += [(" * " + line).rstrip() for line in lines]
    out.append(" */")
    return out


def _derivation():
    """Where the tables come from, and that they are not the Reserved Font
    Name's font."""
    return [
        f"Derived from Terminus Font {TERMINUS_VERSION} ({os.path.basename(TERMINUS_URL)},",
        f"  sha256 {TERMINUS_SHA256}):",
        f"  {', '.join(FACES.values())} converted to C bitmap tables.",
        "  A Modified Version under the SIL Open Font License: it is not",
        "  Terminus Font and does not use that Reserved Font Name.",
    ]


def _provenance(what, copyright_, ofl):
    lines = what.splitlines() + [
        "",
        "Generated by scripts/gen_console_font.py; regenerate, do not edit.",
        *_derivation(),
        "Each glyph is 16 bytes, one per row from the top, bit 7 the leftmost",
        "pixel.",
        "",
        f"{copyright_}, licensed under the SIL Open Font",
        "License 1.1, whose text (the release's OFL.TXT) follows.",
        "",
    ]
    return lines + ofl.rstrip("\n").splitlines()


def _shown(cp):
    """The character itself for a glyph's comment, "" when it does not show
    on its own (controls, spaces, marks) or could end the comment."""
    ch = chr(cp)
    if cp < 0x21 or ch in "*/\\" or unicodedata.category(ch)[0] in "CZM":
        return ""
    return ch


def _glyph_line(glyph, cp):
    rows = ", ".join(f"0x{b:02x}" for b in glyph)
    ch = _shown(cp)
    return f"    {{{rows}}}, /* U+{cp:04X}{' ' + ch if ch else ''} */"


def emit_console(cps, faces, copyright_, ofl):
    out = _comment_block(
        _provenance(
            "font_console16.h - the text console's 8x16 faces, regular and bold.",
            copyright_,
            ofl,
        )
    )
    out += [
        "#ifndef FONT_CONSOLE16_H",
        "#define FONT_CONSOLE16_H",
        "",
        "#include <stdint.h>",
        "",
        "/* The code points the faces cover, ascending; glyph i of each face draws",
        " * font_console16_cp[i]. */",
        f"#define FONT_CONSOLE16_COUNT {len(cps)}u",
        "/* The index of U+FFFD, the box a code point without a glyph is drawn",
        " * with. */",
        f"#define FONT_CONSOLE16_REPLACEMENT {cps.index(REPLACEMENT)}u",
        "",
        "/* clang-format off */",
        f"static const uint16_t font_console16_cp[{len(cps)}] = {{",
    ]
    for i in range(0, len(cps), 12):
        out.append("    " + ", ".join(f"0x{cp:04x}" for cp in cps[i : i + 12]) + ",")
    out.append("};")
    for face, glyphs in faces.items():
        out += ["", f"static const uint8_t font_console16_{face}[{len(cps)}][16] = {{"]
        out += [_glyph_line(g, cp) for g, cp in zip(glyphs, cps)]
        out.append("};")
    out += ["/* clang-format on */", "", "#endif", ""]
    return "\n".join(out)


def emit_ascii(cps, faces, copyright_, ofl):
    out = _comment_block(
        _provenance(
            "font_8x16.h - printable ASCII (U+0020..U+007E, 95 glyphs) of the\n"
            "text console's regular face, for the kernel's panic screen.\n"
            "Index: font_8x16[ch - 0x20][row].",
            copyright_,
            ofl,
        )
    )
    out += [
        "#ifndef FONT_8X16_H",
        "#define FONT_8X16_H",
        "",
        "#include <stdint.h>",
        "",
        "/* clang-format off */",
        "static const uint8_t font_8x16[95][16] = {",
    ]
    index = {cp: i for i, cp in enumerate(cps)}
    for cp in range(0x20, 0x7F):
        if cp not in index:
            raise GenError(f"U+{cp:04X} missing from the regular face")
        out.append(_glyph_line(faces["regular"][index[cp]], cp))
    out += ["};", "/* clang-format on */", "", "#endif", ""]
    return "\n".join(out)


def emit_licence(copyright_, ofl):
    lines = [
        "The text console's bitmap font: the faces of the framebuffer text",
        "renderer (system/drivers/framebuf.wap, framebuf_pci.wap, fbramfb.wap)",
        "and the kernel's panic-screen font (kernel.elf).",
        "",
        *_derivation(),
        "",
        f"{copyright_}, licensed under the SIL Open Font",
        "License 1.1, whose text (the release's OFL.TXT) follows.",
        "",
        "------------------------------------------------------------------------",
        "",
    ]
    return "\n".join(lines) + "\n" + ofl.rstrip("\n") + "\n"


def generate(sources, out_dir):
    """Write the headers and the licence file into out_dir; returns their
    names."""
    cps, faces, copyright_ = build_faces(sources)
    if not copyright_:
        raise GenError("the faces carry no COPYRIGHT")
    ofl = sources["OFL.TXT"]
    files = {
        "font_console16.h": emit_console(cps, faces, copyright_, ofl),
        "font_8x16.h": emit_ascii(cps, faces, copyright_, ofl),
        "OFL-console-font.txt": emit_licence(copyright_, ofl),
    }
    os.makedirs(out_dir, exist_ok=True)
    for name, text in files.items():
        with open(
            os.path.join(out_dir, name), "w", encoding="utf-8", newline="\n"
        ) as f:
            f.write(text)
    return list(files)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument(
        "--check", action="store_true", help="fail if a checked-in file is stale"
    )
    ap.add_argument("--cache-dir", default=CACHE_DIR)
    ap.add_argument("--out-dir", default=OUT_DIR)
    args = ap.parse_args(argv)
    try:
        sources = read_sources(fetch(args.cache_dir))
        if not args.check:
            for name in generate(sources, args.out_dir):
                print(f"gen_console_font: wrote {os.path.join(args.out_dir, name)}")
            return 0
        with tempfile.TemporaryDirectory() as tmp:
            stale = []
            for name in generate(sources, tmp):
                with open(os.path.join(tmp, name), "rb") as a:
                    want = a.read()
                try:
                    with open(os.path.join(args.out_dir, name), "rb") as b:
                        have = b.read()
                except OSError:
                    have = None
                if want != have:
                    stale.append(name)
            for name in stale:
                print(
                    f"gen_console_font: {name} is stale; run scripts/gen_console_font.py",
                    file=sys.stderr,
                )
            return 2 if stale else 0
    except GenError as e:
        print(f"gen_console_font: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

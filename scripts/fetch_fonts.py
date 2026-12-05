#!/usr/bin/env python3
"""Fetch the pinned upstream fonts and generate the faces the system installs.

Every source is pinned by URL and SHA-256 in scripts/buildgen/font_sources.py.
Each is downloaded once into a cache directory outside the build tree (default
<repo>/.cache/fonts, gitignored), so deleting a build directory does not cost a
download, and a cached file whose checksum matches is never fetched again.
Without network access and without a valid cached copy the script fails and
says so; it never generates a face from unverified data.

What it writes into --out-dir:
- roboto.ttf, roboto_mono.ttf, roboto_serif.ttf: static Regular instances of
  the Roboto, Roboto Mono and Roboto Serif variable fonts (every axis at its
  default except the weight);
- icons.ttf: the Lucide icon font subset to the codepoints --icons-header
  defines (src/libui/include/wasmos/libui_icons.h), each checked against the
  release's codepoints.json;
- licenses/: the licence of every font installed;
- with --all-weights, roboto/<Family>-<Style>.ttf for every weight and italic of
  the three families.

Every generated face has its hinting removed (stb_truetype does not run TrueType
hinting) and keeps only kerning among the layout features, which is also what
keeps each face under the font service's per-file read limit. Glyph outlines,
metrics and the character map are untouched.

Requires fontTools (pip install fonttools).

Usage: fetch_fonts.py --cache-dir DIR --out-dir DIR --icons-header PATH
                      [--all-weights]
"""

import argparse
import hashlib
import io
import json
import os
import re
import sys
import tempfile
import urllib.request
import zipfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "buildgen"))

import font_sources  # noqa: E402

try:
    from fontTools import subset
    from fontTools.ttLib import TTFont
    from fontTools.varLib import instancer
except ImportError:
    sys.exit("fetch_fonts: fontTools is required (python3 -m pip install fonttools)")

# One UI_ICON_* definition with its Lucide name:
#   #define UI_ICON_FOLDER 0xE0D7u /* lucide: folder */
ICON_DEFINE = re.compile(
    r"^#define\s+(UI_ICON_\w+)\s+0x([0-9A-Fa-f]+)u?\s*/\*\s*lucide:\s*([a-z0-9-]+)\s*\*/",
    re.MULTILINE,
)


def fail(msg: str) -> None:
    sys.exit(f"fetch_fonts: {msg}")


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def fetch(cache_dir: str, name: str) -> bytes:
    """The verified bytes of DOWNLOADS[name], from the cache or downloaded into
    it. A cached copy with the wrong checksum is replaced."""
    url, want = font_sources.DOWNLOADS[name]
    path = os.path.join(cache_dir, name)
    if os.path.isfile(path):
        with open(path, "rb") as f:
            data = f.read()
        if sha256(data) == want:
            return data
    try:
        with urllib.request.urlopen(url, timeout=120) as resp:
            data = resp.read()
    except OSError as err:
        fail(f"cannot download {url}: {err}")
    got = sha256(data)
    if got != want:
        fail(f"{url}: SHA-256 {got}, pinned {want}")
    os.makedirs(cache_dir, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=cache_dir, prefix=".part-")
    with os.fdopen(fd, "wb") as f:
        f.write(data)
    os.replace(tmp, path)
    return data


def strip_for_stb(font: TTFont, unicodes) -> None:
    """Remove the TrueType hinting programs and every layout feature except
    kerning, keeping every glyph `unicodes` maps."""
    opts = subset.Options()
    opts.hinting = False
    opts.layout_features = ["kern"]
    opts.name_IDs = ["*"]
    opts.name_languages = ["*"]
    opts.notdef_outline = True
    opts.glyph_names = False
    subsetter = subset.Subsetter(opts)
    subsetter.populate(unicodes=unicodes)
    subsetter.subset(font)


def save(font: TTFont, path: str) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    buf = io.BytesIO()
    font.save(buf)
    with open(path, "wb") as f:
        f.write(buf.getvalue())


def make_face(variable: bytes, style: str, out: str) -> None:
    """Write the static instance of `variable` at `style`'s weight to `out`."""
    font = TTFont(io.BytesIO(variable))
    limits = {axis.axisTag: axis.defaultValue for axis in font["fvar"].axes}
    limits["wght"] = font_sources.WEIGHTS[style]
    face = instancer.instantiateVariableFont(font, limits, updateFontNames=True)
    strip_for_stb(face, face.getBestCmap().keys())
    save(face, out)


def make_icons(cache_dir: str, header: str, out: str) -> None:
    """Write the Lucide font subset to the icons `header` defines."""
    with open(header, encoding="utf-8") as f:
        icons = ICON_DEFINE.findall(f.read())
    if not icons:
        fail(f"{header} defines no UI_ICON_* with a lucide name")
    archive = f"lucide-font-{font_sources.LUCIDE_VERSION}.zip"
    with zipfile.ZipFile(io.BytesIO(fetch(cache_dir, archive))) as z:
        codepoints = json.loads(z.read("lucide-font/codepoints.json"))
        font = TTFont(io.BytesIO(z.read("lucide-font/lucide.ttf")))
    unicodes = []
    for symbol, hexcode, lucide_name in icons:
        cp = int(hexcode, 16)
        if lucide_name not in codepoints:
            fail(
                f"{symbol}: Lucide {font_sources.LUCIDE_VERSION} has no icon '{lucide_name}'"
            )
        if codepoints[lucide_name] != cp:
            fail(
                f"{symbol}: '{lucide_name}' is U+{codepoints[lucide_name]:04X} in Lucide "
                f"{font_sources.LUCIDE_VERSION}, the header says U+{cp:04X}"
            )
        unicodes.append(cp)
    # The release's ligature tables name icons by word, which nothing here uses;
    # they are dropped unread (fontTools cannot parse this release's GSUB).
    for tag in ("GSUB", "GPOS", "GDEF"):
        if tag in font:
            del font[tag]
    strip_for_stb(font, unicodes)
    save(font, out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--cache-dir", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--icons-header", required=True)
    ap.add_argument("--all-weights", action="store_true")
    args = ap.parse_args()

    variables = {}

    def variable(family: str, italic: bool) -> bytes:
        upright, slanted, _, _ = font_sources.FAMILIES[family]
        name = slanted if italic else upright
        if name not in variables:
            variables[name] = fetch(args.cache_dir, name)
        return variables[name]

    for out, (family, style, italic) in font_sources.SERVICE_FACES.items():
        make_face(variable(family, italic), style, os.path.join(args.out_dir, out))
    make_icons(
        args.cache_dir,
        args.icons_header,
        os.path.join(args.out_dir, font_sources.ICON_FONT),
    )
    for out, cached in font_sources.LICENCES.items():
        path = os.path.join(args.out_dir, "licenses", out)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(fetch(args.cache_dir, cached))
    if args.all_weights:
        for name, family, style, italic in font_sources.all_weight_faces():
            make_face(
                variable(family, italic),
                style,
                os.path.join(args.out_dir, "roboto", name),
            )
    return 0


if __name__ == "__main__":
    sys.exit(main())

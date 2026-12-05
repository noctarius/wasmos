"""The fonts the build installs and where each one comes from.

scripts/fetch_fonts.py downloads every entry of DOWNLOADS once into a cache
outside the build tree (<repo>/.cache/fonts) and refuses a file whose SHA-256
differs from its pin; scripts/system/BUILD.py declares the files it generates
from them. Both import this module, so the list of outputs cannot drift from
what the fetcher writes.

Sources:
- Roboto, Roboto Mono and Roboto Serif are the variable fonts in the
  google/fonts repository at GOOGLE_FONTS_COMMIT (SIL Open Font License 1.1,
  OFL.txt beside each). The installed faces are static instances of them,
  generated at build time: every axis at its default except the weight.
- The icon font is Lucide (https://lucide.dev, ISC licence) from its release
  archive at LUCIDE_VERSION, subset at build time to the icons
  src/libui/include/wasmos/libui_icons.h names.

Bumping a pin: point GOOGLE_FONTS_COMMIT or LUCIDE_VERSION at the new revision
and replace the affected SHA-256 values with those of the new files. A Lucide
bump must keep every codepoint libui_icons.h names; the fetcher checks them
against the release's codepoints.json and fails on a mismatch.
"""

GOOGLE_FONTS_COMMIT = "4662aa00aa3cbe69de11428b65ead922c2ab9683"
LUCIDE_VERSION = "1.88.0"

_GF = f"https://raw.githubusercontent.com/google/fonts/{GOOGLE_FONTS_COMMIT}/ofl"
_LUCIDE = "https://github.com/lucide-icons/lucide"

# Cache file name -> (URL, SHA-256).
DOWNLOADS = {
    "Roboto[wdth,wght].ttf": (
        f"{_GF}/roboto/Roboto%5Bwdth,wght%5D.ttf",
        "d7598e12c5dbef095ff8272cfc55da0250bd07fbdecbac8a530b9b277872a134",
    ),
    "Roboto-Italic[wdth,wght].ttf": (
        f"{_GF}/roboto/Roboto-Italic%5Bwdth,wght%5D.ttf",
        "9725a847af6b460ffca162ae66d20dad48b01876137947180b42d7dcd7887182",
    ),
    "RobotoMono[wght].ttf": (
        f"{_GF}/robotomono/RobotoMono%5Bwght%5D.ttf",
        "66a80e79d17e4c7cabd162e2916578a4cc08fd19eef6e2a643305eae9c567b2b",
    ),
    "RobotoMono-Italic[wght].ttf": (
        f"{_GF}/robotomono/RobotoMono-Italic%5Bwght%5D.ttf",
        "49ac343bb7b070071e53f0a8a501d68d140ed98ebd0a43b6b8fb96cf22f09ff7",
    ),
    "RobotoSerif[GRAD,opsz,wdth,wght].ttf": (
        f"{_GF}/robotoserif/RobotoSerif%5BGRAD,opsz,wdth,wght%5D.ttf",
        "351ced75f3851806aa6d846b669361521eb1925cfc530396df9c1a1b77061ddb",
    ),
    "RobotoSerif-Italic[GRAD,opsz,wdth,wght].ttf": (
        f"{_GF}/robotoserif/RobotoSerif-Italic%5BGRAD,opsz,wdth,wght%5D.ttf",
        "695ffbe6bfd0893a8de90b1ea13632e7e838bc7427b818584e1daf82b36b99de",
    ),
    "OFL-roboto.txt": (
        f"{_GF}/roboto/OFL.txt",
        "061402327a96aadb0bfb694a960ed289ecd38d383e396243831ab81feb109c41",
    ),
    "OFL-robotomono.txt": (
        f"{_GF}/robotomono/OFL.txt",
        "50ab8dd54680d3473f649c9db86fece88434d097c7834475c1c72d2f8c429215",
    ),
    "OFL-robotoserif.txt": (
        f"{_GF}/robotoserif/OFL.txt",
        "34dbfbb43e0b4fdeef445d77b9ac0b988e5ad7a9bbf16808c97b66c66d51f553",
    ),
    f"lucide-font-{LUCIDE_VERSION}.zip": (
        f"{_LUCIDE}/releases/download/{LUCIDE_VERSION}/lucide-font-{LUCIDE_VERSION}.zip",
        "3d6897f9d557af354602445dfd414c7d955d7eb4d4b7cb3859f5408c2f5c24f0",
    ),
    "LICENSE-lucide.txt": (
        f"https://raw.githubusercontent.com/lucide-icons/lucide/{LUCIDE_VERSION}/LICENSE",
        "b495047bd93a9b06913511076f504daba17d5bbeb3e0650f3bb53a4220329c57",
    ),
}

# The OpenType weight of each named style.
WEIGHTS = {
    "Thin": 100,
    "ExtraLight": 200,
    "Light": 300,
    "Regular": 400,
    "Medium": 500,
    "SemiBold": 600,
    "Bold": 700,
    "ExtraBold": 800,
    "Black": 900,
}

# Family -> (upright variable font, italic variable font, styles, licence).
FAMILIES = {
    "Roboto": (
        "Roboto[wdth,wght].ttf",
        "Roboto-Italic[wdth,wght].ttf",
        list(WEIGHTS),
        "OFL-roboto.txt",
    ),
    "RobotoMono": (
        "RobotoMono[wght].ttf",
        "RobotoMono-Italic[wght].ttf",
        ["Thin", "ExtraLight", "Light", "Regular", "Medium", "SemiBold", "Bold"],
        "OFL-robotomono.txt",
    ),
    "RobotoSerif": (
        "RobotoSerif[GRAD,opsz,wdth,wght].ttf",
        "RobotoSerif-Italic[GRAD,opsz,wdth,wght].ttf",
        list(WEIGHTS),
        "OFL-robotoserif.txt",
    ),
}

# The faces the font service loads (font_service.zig, load_builtin_fonts):
# installed name -> (family, style, italic).
SERVICE_FACES = {
    "roboto.ttf": ("Roboto", "Regular", False),
    "roboto_mono.ttf": ("RobotoMono", "Regular", False),
    "roboto_serif.ttf": ("RobotoSerif", "Regular", False),
}

# The icon font the font service loads as FONT_ID_ICONS.
ICON_FONT = "icons.ttf"

# Licence files installed beside the fonts: installed name -> cache file name.
LICENCES = {
    "OFL-Roboto.txt": "OFL-roboto.txt",
    "OFL-RobotoMono.txt": "OFL-robotomono.txt",
    "OFL-RobotoSerif.txt": "OFL-robotoserif.txt",
    "LICENSE-Lucide.txt": "LICENSE-lucide.txt",
}


def style_name(style: str, italic: bool) -> str:
    """The style part of a static face's file name: "Bold", "BoldItalic", and
    "Italic" (not "RegularItalic") for the upright weight's italic."""
    if not italic:
        return style
    return "Italic" if style == "Regular" else f"{style}Italic"


def all_weight_faces():
    """Every static face of every family, for WASMOS_FONTS_ALL_WEIGHTS:
    (file name, family, style, italic) per face."""
    faces = []
    for family, (_, _, styles, _) in FAMILIES.items():
        for italic in (False, True):
            for style in styles:
                name = f"{family}-{style_name(style, italic)}.ttf"
                faces.append((name, family, style, italic))
    return faces


def outputs(all_weights: bool) -> list[str]:
    """The files fetch_fonts.py writes into its output directory, relative to
    it: the service faces, the icon font, the licences, and with all_weights
    every face under roboto/."""
    files = [*SERVICE_FACES, ICON_FONT, *(f"licenses/{n}" for n in LICENCES)]
    if all_weights:
        files += [f"roboto/{name}" for name, _, _, _ in all_weight_faces()]
    return files

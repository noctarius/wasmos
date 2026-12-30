"""The keyboard layouts the system ships and the XKB data they come from.

scripts/gen_keymaps.py generates scripts/system/keymaps/<name>.kmap for every
entry of LAYOUTS from the pinned upstream releases below, and
src/services/vt/BUILD.py maps the Kconfig "Keyboard layout" choice onto the
same list, so the layouts the vt can be configured for cannot drift from the
files the generator writes.

A layout is an XKB layout and optional variant (xkeyboard-config symbols/<layout>,
section "<variant>" or the file's default section). Its file name is
"<layout>[-<variant>]" and its Kconfig symbol WASMOS_KEYMAP_<LAYOUT>[_<VARIANT>]
(upper case, '-' as '_'). Adding a layout is an entry here, a config in the
Kconfig choice, and a run of the generator (doc 19, "Keymap files").

Bumping a pin: point the version at the new release and replace its SHA-256
with that of the new archive, then regenerate and review the diff of the
.kmap files.
"""

XKEYBOARD_CONFIG_VERSION = "2.48"
XORGPROTO_VERSION = "2026.1"

# Release tarballs as X.Org publishes them, with the SHA-256 its release
# announcement gives (xorg-announce). Never a forge's generated archive of a
# tag: those are produced on demand and their bytes are not stable.
# xkeyboard-config 2.49 was tagged without a release tarball, so 2.48 is the
# newest release that has one.
_XORG = "https://www.x.org/releases/individual"

# Cache file name -> (URL, SHA-256, the archive's top directory).
DOWNLOADS = {
    "xkeyboard-config": (
        f"{_XORG}/data/xkeyboard-config/xkeyboard-config-{XKEYBOARD_CONFIG_VERSION}.tar.xz",
        "b77041324f0109f77161ee43743fe04baa485866af8460d31e476ad3f7648fd5",
        f"xkeyboard-config-{XKEYBOARD_CONFIG_VERSION}",
    ),
    "xorgproto": (
        f"{_XORG}/proto/xorgproto-{XORGPROTO_VERSION}.tar.xz",
        "f9bfe4a9ed8c8ab9d2a3b0d49797f046052dadd06b7a8b45dbffaffb137e8290",
        f"xorgproto-{XORGPROTO_VERSION}",
    ),
}

# (layout, variant or None, the Kconfig prompt).
LAYOUTS = [
    ("us", None, "US (QWERTY)"),
    ("de", "nodeadkeys", "German (QWERTZ, no dead keys)"),
]

# The layout a build without a choice (or with an unknown one) uses.
DEFAULT_LAYOUT = "us"


def layout_name(layout, variant):
    """The layout's file name, without .kmap."""
    return f"{layout}-{variant}" if variant else layout


def kconfig_symbol(layout, variant):
    """The layout's Kconfig symbol in the "Keyboard layout" choice."""
    return "WASMOS_KEYMAP_" + layout_name(layout, variant).upper().replace("-", "_")

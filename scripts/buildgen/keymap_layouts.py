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

XKEYBOARD_CONFIG_VERSION = "2.49"
XORGPROTO_VERSION = "2026.1"

_XKBCFG = "https://gitlab.freedesktop.org/xkeyboard-config/xkeyboard-config/-/archive"

# Cache file name -> (URL, SHA-256, the archive's top directory).
DOWNLOADS = {
    "xkeyboard-config": (
        f"{_XKBCFG}/xkeyboard-config-{XKEYBOARD_CONFIG_VERSION}/"
        f"xkeyboard-config-xkeyboard-config-{XKEYBOARD_CONFIG_VERSION}.tar.gz",
        "dea89e6bd28e227a69a73bc950f8104ffc4257bbb86709b176973d7acc4a263d",
        f"xkeyboard-config-xkeyboard-config-{XKEYBOARD_CONFIG_VERSION}",
    ),
    "xorgproto": (
        f"https://www.x.org/releases/individual/proto/xorgproto-{XORGPROTO_VERSION}.tar.xz",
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

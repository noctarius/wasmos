"""The keyboard layouts the system ships and the XKB data they come from.

scripts/gen_keymaps.py generates scripts/system/keymaps/<name>.kmap for every
layout and variant xkeyboard-config's evdev rules list (rules/base.xml, which
the release installs as evdev.xml), and scripts/system/keymaps/Kconfig, the
"Keyboard layouts" menu: one switch per layout file and the "Default keyboard
layout" choice. src/services/vt/BUILD.py installs the files whose switch is on
and names the chosen default to the vt, so the layouts the vt can be configured
for cannot drift from the files the generator writes.

A layout is an XKB layout and optional variant (xkeyboard-config symbols/<layout>,
section "<variant>" or the file's default section). Its file name is
"<layout>[-<variant>]", its switch WASMOS_KEYMAP_<LAYOUT>[_<VARIANT>] and its
option in the default choice WASMOS_KEYMAP_DEFAULT_<LAYOUT>[_<VARIANT>] (upper
case, '-' as '_'). A name holds only A-Z a-z 0-9 '_' '-' (the vt refuses any
other, src/services/vt/vt_keymap.h).

Bumping a pin: point the version at the new release and replace its SHA-256
with that of the new archive, then regenerate and review the diff of the
.kmap files and of the Kconfig.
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

# The layout switched on by default, and the default choice's default.
DEFAULT_LAYOUT = "us"


def layout_name(layout, variant):
    """The layout's file name, without .kmap."""
    return f"{layout}-{variant}" if variant else layout


def kconfig_symbol(name):
    """The switch that installs the layout file `name` (without .kmap)."""
    return "WASMOS_KEYMAP_" + name.upper().replace("-", "_")


def kconfig_default_symbol(name):
    """The layout's option in the "Default keyboard layout" choice."""
    return "WASMOS_KEYMAP_DEFAULT_" + name.upper().replace("-", "_")

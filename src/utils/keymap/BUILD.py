"""keymap: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_KEYMAP"


def build(b):
    wap = guest(b, "keymap", [b.src("keymap.c")])
    install(b, "system/utils/keymap.wap", wap)

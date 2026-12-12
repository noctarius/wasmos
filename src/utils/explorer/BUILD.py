"""explorer: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_EXPLORER"


def build(b):
    wap = guest(b, "explorer", [b.src("explorer.c")])
    install(b, "system/utils/explorer.wap", wap)

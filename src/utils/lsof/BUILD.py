"""lsof: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_LSOF"


def build(b):
    wap = guest(b, "lsof", [b.src("lsof.c")])
    install(b, "system/utils/lsof.wap", wap)

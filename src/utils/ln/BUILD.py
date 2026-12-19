"""ln: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_LN"


def build(b):
    wap = guest(b, "ln", [b.src("ln.c")])
    install(b, "system/utils/ln.wap", wap)

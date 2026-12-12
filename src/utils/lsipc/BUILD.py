"""lsipc: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_LSIPC"


def build(b):
    wap = guest(b, "lsipc", [b.src("lsipc.c")])
    install(b, "system/utils/lsipc.wap", wap)

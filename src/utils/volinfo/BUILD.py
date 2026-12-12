"""volinfo: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_VOLINFO"


def build(b):
    wap = guest(b, "volinfo", [b.src("volinfo.c")])
    install(b, "system/utils/volinfo.wap", wap)

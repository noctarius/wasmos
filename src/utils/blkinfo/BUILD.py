"""blkinfo: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_BLKINFO"


def build(b):
    wap = guest(b, "blkinfo", [b.src("blkinfo.c")])
    install(b, "system/utils/blkinfo.wap", wap)

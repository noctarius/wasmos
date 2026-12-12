"""partprobe: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_PARTPROBE"


def build(b):
    wap = guest(b, "partprobe", [b.src("partprobe.c")])
    install(b, "system/utils/partprobe.wap", wap)

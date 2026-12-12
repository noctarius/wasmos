"""dmesg: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_DMESG"


def build(b):
    wap = guest(b, "dmesg", [b.src("dmesg.c")])
    install(b, "system/utils/dmesg.wap", wap)

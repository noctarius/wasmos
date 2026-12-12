"""umount: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_UMOUNT"


def build(b):
    wap = guest(b, "umount", [b.src("umount.c")])
    install(b, "system/utils/umount.wap", wap)

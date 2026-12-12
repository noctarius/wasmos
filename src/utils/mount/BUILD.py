"""mount: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_MOUNT"


def build(b):
    wap = guest(b, "mount", [b.src("mount.c")])
    install(b, "system/utils/mount.wap", wap)

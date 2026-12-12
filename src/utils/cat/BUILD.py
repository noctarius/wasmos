"""cat: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_CAT"


def build(b):
    wap = guest(b, "cat", [b.src("cat.zig")], lang="zig")
    install(b, "system/utils/cat.wap", wap)

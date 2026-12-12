"""ps: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_PS"


def build(b):
    wap = guest(b, "ps", [b.src("ps.zig"), b.src("human.zig")], lang="zig")
    install(b, "system/utils/ps.wap", wap)

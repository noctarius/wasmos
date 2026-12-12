"""sysinfo: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_SYSINFO"


def build(b):
    wap = guest(b, "sysinfo", [b.src("sysinfo.zig")], lang="zig")
    install(b, "system/utils/sysinfo.wap", wap)

"""curl: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_CURL"


def build(b):
    wap = guest(b, "curl", [b.src("curl.c")])
    install(b, "system/utils/curl.wap", wap)

"""host: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_HOST"


def build(b):
    wap = guest(b, "host", [b.src("host.c")])
    install(b, "system/utils/host.wap", wap)

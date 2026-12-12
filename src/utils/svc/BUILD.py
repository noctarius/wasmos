"""svc: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_SVC"


def build(b):
    wap = guest(b, "svc", [b.src("svc.c")])
    install(b, "system/utils/svc.wap", wap)

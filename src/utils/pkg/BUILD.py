"""pkg: the installed applications as the app registry lists them."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_PKG"


def build(b):
    wap = guest(b, "pkg", [b.src("pkg.c")])
    install(b, "system/utils/pkg.wap", wap)

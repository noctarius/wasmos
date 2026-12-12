"""apps: list and start the workbench's installed applications."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_APPS"


def build(b):
    wap = guest(b, "apps", [b.src("apps.c")])
    install(b, "system/utils/apps.wap", wap)

"""fs_init: driver guest module."""

from wasmos_rules import guest

# The Kconfig switch that builds this driver (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_DRV_FS_INIT"


def build(b):
    guest(b, "fs_init", [b.src("fs_init.c")])

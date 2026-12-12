"""ata: driver guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_DRV_ATA"


def build(b):
    wap = guest(b, "ata", [b.src("ata.c")])
    install(b, "system/drivers/ata.wap", wap)

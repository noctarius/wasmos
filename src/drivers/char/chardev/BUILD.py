"""chardev: driver guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_DRV_CHARDEV"


def build(b):
    wap = guest(b, "chardev_server", [b.src("chardev_server.c")])
    install(b, "system/drivers/chardev_server.wap", wap)

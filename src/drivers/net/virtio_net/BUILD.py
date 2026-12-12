"""virtio_net: driver guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside this file).
CONFIG = "WASMOS_DRV_VIRTIO_NET"


def build(b):
    wap = guest(b, "virtio_net", [b.src("virtio_net.c")])
    install(b, "system/drivers/virtio_net.wap", wap)

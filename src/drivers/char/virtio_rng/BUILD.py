"""virtio_rng: driver guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside this file).
CONFIG = "WASMOS_DRV_VIRTIO_RNG"


def build(b):
    wap = guest(b, "virtio_rng", [b.src("virtio_rng.c")])
    install(b, "system/drivers/virtio_rng.wap", wap)

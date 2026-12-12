"""virtio_input: driver guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside this file).
CONFIG = "WASMOS_DRV_VIRTIO_INPUT"


def build(b):
    # device-manager spawns one instance per virtio-input function
    # (scripts/system/devmgr/rules/default.aarch64.rules).
    wap = guest(
        b, "virtio_input", [b.src("virtio_input.c"), b.src("virtio_input_events.c")]
    )
    install(b, "system/drivers/virtio_input.wap", wap)

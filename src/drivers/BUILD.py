"""Device drivers, grouped by the device class they provide (as Linux groups
drivers/): a virtio device driver sits with its class, not under a virtio
directory, since virtio is a transport (libsys virtio_modern.h / vring.h).
Installed package names (system/drivers/*.wap) are independent of this layout."""

# Drivers with a Kconfig switch (menu "Drivers"); a driver switched off is not
# built. scripts/system/BUILD.py DRIVER_RULES drops its rule lines to match.
OPTIONAL = {
    "gpu/virtio_gpu": "WASMOS_DRV_VIRTIO_GPU",
    "gpu/ramfb": "WASMOS_DRV_RAMFB",
    "input/virtio_input": "WASMOS_DRV_VIRTIO_INPUT",
    "input/keyboard": "WASMOS_DRV_PS2",
    "input/mouse": "WASMOS_DRV_PS2",
    "net/virtio_net": "WASMOS_DRV_VIRTIO_NET",
    "char/virtio_rng": "WASMOS_DRV_VIRTIO_RNG",
    "block/virtio_blk": "WASMOS_DRV_VIRTIO_BLK",
    "sound/virtio_snd": "WASMOS_DRV_VIRTIO_SND",
    "sound/ac97": "WASMOS_DRV_AC97",
}


def build(b):
    _subdirs(
        b,
        "char/chardev",
        "block/ata",
        "fs/fat",
        "fs/wfs",
        "fs/init",
        "fs/tmpfs",
        "tty/uart16550",
        "tty/pl011",
        "input/keyboard",
        "input/mouse",
        "rtc/cmos",
        "rtc/pl031",
        "rtc/efi",
        "net/virtio_net",
        "char/virtio_serial",
        "char/virtio_rng",
        "input/virtio_input",
        "gpu/virtio_gpu",
        "block/virtio_blk",
        "sound/virtio_snd",
        "sound/ac97",
        "block/partition",
        "gpu/framebuffer",
        "gpu/bochs",
        "gpu/ramfb",
    )


def _subdirs(b, *dirs):
    b.subdir(*[d for d in dirs if d not in OPTIONAL or b.cfg.get(OPTIONAL[d], False)])

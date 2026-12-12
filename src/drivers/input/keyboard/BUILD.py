"""keyboard: driver guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in src/drivers/Kconfig).
CONFIG = "WASMOS_DRV_PS2"


def build(b):
    wap = guest(b, "keyboard", [b.src("keyboard.ts")], lang="as")
    install(b, "system/drivers/keyboard.wap", wap)

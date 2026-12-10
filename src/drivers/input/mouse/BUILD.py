"""mouse: driver guest module."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "mouse", [b.src("mouse.ts"), b.src("ps2_packet.ts")], lang="as")
    install(b, "system/drivers/mouse.wap", wap)

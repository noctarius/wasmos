"""lsipc: system utility guest module."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "lsipc", [b.src("lsipc.c")])
    install(b, "system/utils/lsipc.wap", wap)

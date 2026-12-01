"""lsof: system utility guest module."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "lsof", [b.src("lsof.c")])
    install(b, "system/utils/lsof.wap", wap)

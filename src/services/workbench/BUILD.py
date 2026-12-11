"""workbench: the desktop shell (menu bar), a supervised GUI app."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "workbench", [b.src("workbench.c")])
    install(b, "system/services/workbench.wap", wap)

"""apps: list and start the workbench's installed applications."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "apps", [b.src("apps.c")])
    install(b, "system/utils/apps.wap", wap)

"""filechooser: the system file chooser, a supervised libui app."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "filechooser", [b.src("filechooser.c")])
    install(b, "system/services/filechooser.wap", wap)

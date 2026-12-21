"""filechooser: the system file chooser, a supervised libui app."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this service (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_SVC_FILECHOOSER"


def build(b):
    wap = guest(b, "filechooser", [b.src("filechooser.c")], libs=["-lui"])
    install(b, "system/services/filechooser.wap", wap)

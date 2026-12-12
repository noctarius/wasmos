"""workbench: the desktop shell (menu bar), a supervised GUI app."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this service (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_SVC_WORKBENCH"


def build(b):
    wap = guest(
        b,
        "workbench",
        [
            b.src("workbench.c"),
            b.src("app_catalog.c"),
            b.src("app_scan.c"),
            b.src("desktop.c"),
            b.src("icon_cache.c"),
            b.src("pkg_probe.c"),
        ],
        # Package manifests are CBOR (libsys wap_meta over TinyCBOR); app icons
        # are SVG, drawn through wasmos/libui_svg.h.
        libs=["-ltinycbor", "-lnanosvg"],
    )
    install(b, "system/services/workbench.wap", wap)

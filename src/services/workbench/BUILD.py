"""workbench: the desktop shell (menu bar), a supervised GUI app."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(
        b,
        "workbench",
        [
            b.src("workbench.c"),
            b.src("app_catalog.c"),
            b.src("app_scan.c"),
            b.src("pkg_probe.c"),
        ],
        # Package manifests are CBOR (libsys wap_meta over TinyCBOR); app icons
        # are SVG, drawn through wasmos/libui_svg.h.
        libs=["-ltinycbor", "-lnanosvg"],
    )
    install(b, "system/services/workbench.wap", wap)

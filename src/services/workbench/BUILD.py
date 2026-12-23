"""workbench: the desktop shell (menu bar), a supervised GUI app."""

from wasmos_rules import guest, install, svg_to_tvg

# The Kconfig switch that builds this service (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_SVC_WORKBENCH"


def build(b):
    # The desktop's own icons, kept as SVG in desktop_icons/ and compiled in as
    # TinyVG (desktop.c #embeds them from the build directory).
    icons = [
        svg_to_tvg(
            b, b.src(f"desktop_icons/{name}.svg"), f"workbench/desktop_icons/{name}.tvg"
        )
        for name in ("computer", "user_files", "folder")
    ]
    wap = guest(
        b,
        "workbench",
        [
            b.src("workbench.c"),
            b.src("app_catalog.c"),
            b.src("app_scan.c"),
            b.src("appreg_client.c"),
            b.src("desktop.c"),
            b.src("icon_cache.c"),
            b.src("pkg_probe.c"),
        ],
        # #embed searches --embed-dir, never -I; clang compiling with -MD embeds
        # a file it cannot find as an empty array instead of failing.
        flags=[f"--embed-dir={b.out / 'workbench'}"],
        # Package manifests are CBOR (libsys wap_meta over libcbor's TinyCBOR);
        # app icons are TinyVG or SVG, drawn through wasmos/libui_svg.h over
        # libvg.
        libs=["-lui", "-lcbor", "-lvg"],
        embeds=icons,
    )
    install(b, "system/services/workbench.wap", wap)

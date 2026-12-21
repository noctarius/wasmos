"""explorer: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_EXPLORER"


def build(b):
    # Package manifests are CBOR (libsys wap_meta over TinyCBOR); package icons
    # are TinyVG or SVG, drawn through wasmos/libui_svg.h.
    wap = guest(
        b,
        "explorer",
        [b.src("explorer.c")],
        libs=["-lui", "-ltinycbor", "-ltinyvg", "-lnanosvg"],
    )
    install(b, "system/utils/explorer.wap", wap)

"""explorer: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_EXPLORER"


def build(b):
    # Package manifests are CBOR (libsys wap_meta over TinyCBOR); package icons
    # are TinyVG or SVG, drawn through wasmos/libui_svg.h. Under WARP the
    # module is position-independent and takes libc, libsys and libui from
    # their shared libraries (docs/architecture/41-dynamic-libraries.md), and
    # the archives from lib/pic; wasm3 runs no link set, so there it is linked
    # statically.
    wap = guest(
        b,
        "explorer",
        [b.src("explorer.c")],
        libs=["-lui", "-ltinycbor", "-ltinyvg", "-lnanosvg"],
        pie=bool(b.cfg.WASMOS_WASM_RUNTIME_WARP),
    )
    install(b, "system/utils/explorer.wap", wap)

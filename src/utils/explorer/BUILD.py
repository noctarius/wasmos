"""explorer: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_EXPLORER"


def build(b):
    # Package manifests are CBOR (wasmos/wap_meta.h, in libcbor, over its
    # TinyCBOR); package icons are TinyVG or SVG, drawn through
    # wasmos/libui_svg.h over libvg. Under WARP the module is
    # position-independent and takes libc (with the service runtime), libui,
    # libcbor and libvg from their shared libraries
    # (docs/architecture/41-dynamic-libraries.md); wasm3 runs no link set, so
    # there it is linked statically, from the archives of the same names.
    wap = guest(
        b,
        "explorer",
        [b.src("explorer.c")],
        libs=["-lui", "-lcbor", "-lvg"],
        pie=bool(b.cfg.WASMOS_WASM_RUNTIME_WARP),
    )
    install(b, "system/utils/explorer.wap", wap)

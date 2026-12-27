"""wasm32 libz: zlib-ng (libs/zlib-ng) in zlib-compat mode with the flat API
of wasmos/libz.h, as libz.a in the staged sysroot (-lz) and as the shared
library libz.wlp. The configuration and source list are
scripts/buildgen/zlib_sources.py."""

import zlib_sources
from wasmos_rules import install

CONFIG = "WASMOS_LIB_ZLIB"

# Linked as every system library is (src/libcbor/BUILD.py).
SHARED = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
]

# zlib-ng is a vendored subtree, compiled as it is.
VENDOR_WARN = ["-Wno-error"]


def build(b):
    if not b.cfg.WASMOS_LIB_ZLIB:
        # Switched off this runs against a scratch graph (CONFIG); the
        # package scripts/sdk/BUILD.py would have installed is reported off,
        # so the ESP drops it and tests that need it skip.
        install(b, "system/lib/libz.wlp", None)
        return
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    include = [*zlib_sources.headers(b), f"-I{b.src('include')}"]
    # The headers a consumer compiles against: the generated zlib.h, zconf.h
    # and zlib_name_mangling.h, and wasmos/libz.h (scripts/sdk_stage.py).
    b.exports["zlib"] = {"include": include}
    b.exports.setdefault("sdk.include_dirs", []).extend(
        [b.out / zlib_sources.GEN_DIR, b.src("include")]
    )
    sources = [*zlib_sources.sources(b.root), b.src("libz.c")]
    flags = [*zlib_sources.DEFINES, *include, *VENDOR_WARN]

    # libz.a carries zlib-ng itself, so a statically linked module takes the
    # whole of it from -lz.
    b.exports["sdk.archives"].append(
        wasm32.archive(
            f"{libdir}/libz.a",
            wasm32.compile(sources, flags=flags, subdir="obj/wasm32/libz"),
        )
    )

    # libz.wlp: position-independent objects with default visibility (zlib-ng
    # hides its internals itself), NEEDING libc.wlp. scripts/sdk/BUILD.py
    # packs it (sdk.libraries).
    pic_objs = wasm32.compile(
        sources,
        flags=[*flags, "-fPIC", "-fvisibility=default"],
        subdir="obj/wasm32-pic/libz",
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    libz_wlp = wasm32.link(
        f"{libdir}/libz.wlp",
        pic_objs,
        flags=SHARED,
        implicit=[libc_wlp],
        libs=[libc_wlp],
    )
    b.exports["sdk.archives"].append(libz_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libz", libz_wlp, b.src("lib.metadata"))
    )

"""wasm32 libzstd: zstd (libs/zstd) with the flat API of wasmos/libzstd.h, as
libzstd.a in the staged sysroot (-lzstd) and as the shared library
libzstd.wlp. The configuration and source list are
scripts/buildgen/zstd_sources.py."""

import zstd_sources
from wasmos_rules import install

CONFIG = "WASMOS_LIB_ZSTD"

# Linked as every system library is (src/libcbor/BUILD.py).
SHARED = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
]

# zstd is a vendored subtree, compiled as it is.
VENDOR_WARN = ["-Wno-error"]


def build(b):
    if not b.cfg.WASMOS_LIB_ZSTD:
        # Switched off this runs against a scratch graph (CONFIG); the
        # package scripts/sdk/BUILD.py would have installed is reported off,
        # so the ESP drops it and tests that need it skip.
        install(b, "system/lib/libzstd.wlp", None)
        return
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    include = [*zstd_sources.include(b.root), f"-I{b.src('include')}"]
    # The headers a consumer compiles against: zstd.h and zstd_errors.h of
    # zstd's lib/ -- not zdict.h, whose dictionary builder is not built --
    # and wasmos/libzstd.h (scripts/sdk_stage.py).
    b.exports["zstd"] = {"include": include}
    b.exports.setdefault("sdk.include_dirs", []).append(b.src("include"))
    b.exports.setdefault("sdk.include_files", []).extend(
        zstd_sources.public_headers(b.root)
    )
    sources = [*zstd_sources.sources(b.root), b.src("libzstd.c")]
    flags = [*zstd_sources.DEFINES, *include, *VENDOR_WARN]

    # libzstd.a carries zstd itself, so a statically linked module takes the
    # whole of it from -lzstd.
    b.exports["sdk.archives"].append(
        wasm32.archive(
            f"{libdir}/libzstd.a",
            wasm32.compile(sources, flags=flags, subdir="obj/wasm32/libzstd"),
        )
    )

    # libzstd.wlp: position-independent objects with hidden visibility, so
    # the library exports zstd's API (ZSTDLIB_API, default visibility in
    # zstd.h) and wasmos/libzstd.h (libzstd.c sets its own), NEEDING
    # libc.wlp. scripts/sdk/BUILD.py packs it (sdk.libraries).
    pic_objs = wasm32.compile(
        sources,
        flags=[*flags, "-fPIC", "-fvisibility=hidden"],
        subdir="obj/wasm32-pic/libzstd",
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    libzstd_wlp = wasm32.link(
        f"{libdir}/libzstd.wlp",
        pic_objs,
        flags=SHARED,
        implicit=[libc_wlp],
        libs=[libc_wlp],
    )
    b.exports["sdk.archives"].append(libzstd_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libzstd", libzstd_wlp, b.src("lib.metadata"))
    )

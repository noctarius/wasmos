"""wasm32 liblzma: xz-utils' liblzma (libs/xz) with the flat API of
wasmos/liblzma.h, as liblzma.a in the staged sysroot (-llzma) and as the
shared library liblzma.wlp. The configuration and source list are
scripts/buildgen/xz_sources.py."""

import xz_sources
from wasmos_rules import install

CONFIG = "WASMOS_LIB_LZMA"

# Linked as every system library is (src/libcbor/BUILD.py). liblzma marks its
# API with default visibility (LZMA_API, HAVE_VISIBILITY), so the library
# exports lzma.h's functions and its internals stay hidden.
SHARED = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
]

# xz is a vendored subtree, compiled as it is.
VENDOR_WARN = ["-Wno-error"]


def build(b):
    if not b.cfg.WASMOS_LIB_LZMA:
        # Switched off this runs against a scratch graph (CONFIG); the
        # package scripts/sdk/BUILD.py would have installed is reported off,
        # so the ESP drops it and tests that need it skip.
        install(b, "system/lib/liblzma.wlp", None)
        return
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    include = [*xz_sources.include(b.root), f"-I{b.src('include')}"]
    # The headers a consumer compiles against: lzma.h with its lzma/
    # subheaders -- not liblzma's internal headers -- and wasmos/liblzma.h
    # (scripts/sdk_stage.py).
    api = xz_sources.api_dir(b.root)
    b.exports["lzma"] = {"include": include}
    b.exports.setdefault("sdk.include_dirs", []).append(b.src("include"))
    b.exports.setdefault("sdk.include_files", []).append(api / "lzma.h")
    b.exports.setdefault("sdk.include_subdirs", []).append(api / "lzma")
    sources = [*xz_sources.sources(b.root), b.src("liblzma.c")]
    flags = [
        *xz_sources.DEFINES,
        *xz_sources.internal_include(b.root),
        f"-I{b.src('include')}",
        *VENDOR_WARN,
    ]

    # liblzma.a carries liblzma itself, so a statically linked module takes
    # the whole of it from -llzma.
    b.exports["sdk.archives"].append(
        wasm32.archive(
            f"{libdir}/liblzma.a",
            wasm32.compile(sources, flags=flags, subdir="obj/wasm32/liblzma"),
        )
    )

    # liblzma.wlp: position-independent objects with hidden visibility; the
    # library exports lzma.h's API and wasmos/liblzma.h (liblzma.c sets its
    # own), NEEDING libc.wlp. scripts/sdk/BUILD.py packs it (sdk.libraries).
    pic_objs = wasm32.compile(
        sources,
        flags=[*flags, "-fPIC", "-fvisibility=hidden"],
        subdir="obj/wasm32-pic/liblzma",
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    liblzma_wlp = wasm32.link(
        f"{libdir}/liblzma.wlp",
        pic_objs,
        flags=SHARED,
        implicit=[libc_wlp],
        libs=[libc_wlp],
    )
    b.exports["sdk.archives"].append(liblzma_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("liblzma", liblzma_wlp, b.src("lib.metadata"))
    )

"""wasm32 libbz2: libbzip2 (libs/bzip2) with the flat API of wasmos/libbz2.h,
as libbz2.a in the staged sysroot (-lbz2) and as the shared library
libbz2.wlp. The configuration and source list are
scripts/buildgen/bzip2_sources.py."""

import bzip2_sources
from wasmos_rules import install

CONFIG = "WASMOS_LIB_BZIP2"

# Linked as every system library is (src/libcbor/BUILD.py), exporting
# bzlib.h's API by name: libbzip2 marks no symbol's visibility, and its
# internals (BZ2_blockSort, BZ2_decompress, ...) stay hidden.
SHARED = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
    *(f"--export={name}" for name in bzip2_sources.EXPORTS),
]

# bzip2 is a vendored subtree, compiled as it is.
VENDOR_WARN = ["-Wno-error"]


def build(b):
    if not b.cfg.WASMOS_LIB_BZIP2:
        # Switched off this runs against a scratch graph (CONFIG); the
        # package scripts/sdk/BUILD.py would have installed is reported off,
        # so the ESP drops it and tests that need it skip.
        install(b, "system/lib/libbz2.wlp", None)
        return
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    include = [*bzip2_sources.include(b.root), f"-I{b.src('include')}"]
    # The headers a consumer compiles against: bzlib.h -- not
    # bzlib_private.h or the programs' headers beside it -- and
    # wasmos/libbz2.h (scripts/sdk_stage.py).
    b.exports["bzip2"] = {"include": include}
    b.exports.setdefault("sdk.include_dirs", []).append(b.src("include"))
    b.exports.setdefault("sdk.include_files", []).extend(
        bzip2_sources.public_headers(b.root)
    )
    sources = [*bzip2_sources.sources(b.root), b.src("libbz2.c")]
    flags = [*bzip2_sources.DEFINES, *include, *VENDOR_WARN]

    # libbz2.a carries libbzip2 itself, so a statically linked module takes
    # the whole of it from -lbz2.
    b.exports["sdk.archives"].append(
        wasm32.archive(
            f"{libdir}/libbz2.a",
            wasm32.compile(sources, flags=flags, subdir="obj/wasm32/libbz2"),
        )
    )

    # libbz2.wlp: position-independent objects with hidden visibility; the
    # library exports bzlib.h's API (SHARED) and wasmos/libbz2.h (libbz2.c
    # sets its own), NEEDING libc.wlp. scripts/sdk/BUILD.py packs it
    # (sdk.libraries).
    pic_objs = wasm32.compile(
        sources,
        flags=[*flags, "-fPIC", "-fvisibility=hidden"],
        subdir="obj/wasm32-pic/libbz2",
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    libbz2_wlp = wasm32.link(
        f"{libdir}/libbz2.wlp",
        pic_objs,
        flags=SHARED,
        implicit=[libc_wlp],
        libs=[libc_wlp],
    )
    b.exports["sdk.archives"].append(libbz2_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libbz2", libbz2_wlp, b.src("lib.metadata"))
    )

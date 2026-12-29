"""wasm32 libcompress: one method-agnostic API over the compression libraries
(wasmos/libcompress.h) -- streams and one-shot calls for deflate, zlib, gzip,
zstd, bzip2, .xz and .lzma, format detection, and zip archives over
minizip-ng (libs/minizip-ng) -- as libcompress.a in the staged sysroot
(-lcompress) and as the shared library libcompress.wlp. minizip-ng's
configuration and source list are scripts/buildgen/minizip_sources.py.

The methods follow the codec libraries' switches: each of WASMOS_LIB_ZSTD,
WASMOS_LIB_BZIP2 and WASMOS_LIB_LZMA on adds its method and its library to
libcompress.wlp's NEEDED; libz.wlp is always needed."""

import minizip_sources
from wasmos_rules import install

CONFIG = "WASMOS_LIB_COMPRESS"

# Linked as every system library is (src/libcbor/BUILD.py).
SHARED = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
]

# minizip-ng is a vendored subtree, compiled as it is.
VENDOR_WARN = ["-Wno-error"]

SOURCES = ["codec.c", "zip_codec.c", "zip.c"]

# The codec libraries libcompress builds on, beside libz: the switch, the
# manifest export with its include flags, and the .wlp in sdk.libdir.
CODECS = [
    ("WASMOS_LIB_ZSTD", "zstd", "libzstd.wlp"),
    ("WASMOS_LIB_BZIP2", "bzip2", "libbz2.wlp"),
    ("WASMOS_LIB_LZMA", "lzma", "liblzma.wlp"),
]


def build(b):
    if not b.cfg.WASMOS_LIB_COMPRESS:
        # Switched off this runs against a scratch graph (CONFIG); the
        # package scripts/sdk/BUILD.py would have installed is reported off,
        # so the ESP drops it and tests that need it skip.
        install(b, "system/lib/libcompress.wlp", None)
        return
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    b.exports.setdefault("sdk.include_dirs", []).append(b.src("include"))
    codec_include = list(b.exports["zlib"]["include"])
    codec_wlps = [f"{libdir}/libz.wlp"]
    for symbol, export, wlp in CODECS:
        if b.cfg.get(symbol, False):
            codec_include += b.exports[export]["include"]
            codec_wlps.append(f"{libdir}/{wlp}")
    sources = [*minizip_sources.sources(b.root), *(b.src(s) for s in SOURCES)]
    flags = [
        *minizip_sources.defines(b.cfg),
        *minizip_sources.include(b.root),
        *codec_include,
        f"-I{b.src('include')}",
        *VENDOR_WARN,
    ]

    # libcompress.a carries libcompress and minizip-ng; a statically linked
    # module also links the codec archives (-lz, -lzstd, -lbz2, -llzma).
    b.exports["sdk.archives"].append(
        wasm32.archive(
            f"{libdir}/libcompress.a",
            wasm32.compile(sources, flags=flags, subdir="obj/wasm32/libcompress"),
        )
    )

    # libcompress.wlp: position-independent objects with hidden visibility;
    # the library exports wasmos/libcompress.h (libcompress_internal.h sets
    # its visibility) and NEEDS libc.wlp, libz.wlp and the codec libraries
    # of its methods. scripts/sdk/BUILD.py packs it (sdk.libraries).
    pic_objs = wasm32.compile(
        sources,
        flags=[*flags, "-fPIC", "-fvisibility=hidden"],
        subdir="obj/wasm32-pic/libcompress",
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    libcompress_wlp = wasm32.link(
        f"{libdir}/libcompress.wlp",
        pic_objs,
        flags=SHARED,
        implicit=[libc_wlp, *codec_wlps],
        libs=[libc_wlp, *codec_wlps],
    )
    b.exports["sdk.archives"].append(libcompress_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libcompress", libcompress_wlp, b.src("lib.metadata"))
    )

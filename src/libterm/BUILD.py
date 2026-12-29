"""wasm32 libterm: libtsm (libs/libtsm) with the API of wasmos/libterm.h, as
the shared library libterm.wlp and nothing else. The source list is
scripts/buildgen/libtsm_sources.py.

There is no libterm.a: libtsm's hash table (src/shared/shl-htable.c) is
LGPL-2.1-or-later, so libtsm is linked only into the shared library and a C
module links -lterm as a -pie module (#834). The vt needs it, so no Kconfig
switch leaves it out."""

import libtsm_sources

# Linked as every system library is (src/libcbor/BUILD.py).
SHARED = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
]

# libtsm is a vendored subtree, compiled as it is.
VENDOR_WARN = ["-Wno-error"]


def build(b):
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    # wasmos/libterm.h is what a consumer compiles against; libtsm.h stays
    # internal to the library.
    b.exports.setdefault("sdk.include_dirs", []).append(b.src("include"))
    include = [
        f"-I{b.src('include')}",
        # errno for libtsm, which WASMOS's libc does not have
        # (compat/errno.h); ahead of libc's include directory.
        f"-I{b.src('compat')}",
        *libtsm_sources.include(b.root),
    ]
    vendor = libtsm_sources.sources(b.root)
    glue = [b.src("libterm.c")]

    # libterm.wlp: position-independent objects with hidden visibility, so
    # the library exports libtsm's API (SHL_EXPORT, default visibility) and
    # wasmos/libterm.h (libterm.c sets its own), NEEDING libc.wlp.
    # scripts/sdk/BUILD.py packs it (sdk.libraries).
    pic = ["-fPIC", "-fvisibility=hidden"]
    pic_objs = wasm32.compile(
        vendor,
        flags=[*include, *libtsm_sources.defines(), *VENDOR_WARN, *pic],
        subdir="obj/wasm32-pic/libterm",
    ) + wasm32.compile(
        glue,
        flags=[*include, *pic],
        subdir="obj/wasm32-pic/libterm",
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    libterm_wlp = wasm32.link(
        f"{libdir}/libterm.wlp",
        pic_objs,
        flags=SHARED,
        implicit=[libc_wlp],
        libs=[libc_wlp],
    )
    b.exports["sdk.archives"].append(libterm_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libterm", libterm_wlp, b.src("lib.metadata"))
    )

"""wasm32 libcbor: TinyCBOR (libs/tinycbor) with the reader and writer of
wasmos/libcbor.h and the .wap header, asset and app-manifest reader of
wasmos/wap_meta.h (src/libsys/wasm/wap_meta.c), as libcbor.a in the staged
sysroot (-lcbor) and as the shared library libcbor.wlp."""

# The linker flags of every system library (docs/architecture/
# 41-dynamic-libraries.md): position-independent, no entry, constructors
# exported for the loader, imports left to the link set.
SHARED = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
]


def build(b):
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    cbor = b.exports["tinycbor"]
    sources = [
        *cbor["sources"],
        b.src("libcbor.c"),
        b.root / "src/libsys/wasm/wap_meta.c",
    ]
    flags = [*cbor["include"], f"-I{b.src('include')}"]

    # libcbor.a carries TinyCBOR itself, so a statically linked module takes
    # the whole of it, and the app-manifest reader built on it, from -lcbor.
    b.exports["sdk.archives"].append(
        wasm32.archive(
            f"{libdir}/libcbor.a",
            wasm32.compile(sources, flags=flags, subdir="obj/wasm32/libcbor"),
        )
    )

    # libcbor.wlp: position-independent objects with default visibility,
    # NEEDING libc.wlp (its link stub is a link input, so wasm-ld records the
    # soname). scripts/sdk/BUILD.py packs it (sdk.libraries).
    pic_objs = wasm32.compile(
        sources,
        flags=[*flags, "-fPIC", "-fvisibility=default"],
        subdir="obj/wasm32-pic/libcbor",
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    libcbor_wlp = wasm32.link(
        f"{libdir}/libcbor.wlp",
        pic_objs,
        flags=SHARED,
        implicit=[libc_wlp],
        libs=[libc_wlp],
    )
    b.exports["sdk.archives"].append(libcbor_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libcbor", libcbor_wlp, b.src("lib.metadata"))
    )

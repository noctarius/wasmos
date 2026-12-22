"""wasm32 libvg: nanosvg (libs/nanosvg) and the TinyVG decoder
(src/shared/tinyvg) behind wasmos/libvg.h, as libvg.a in the staged sysroot
(-lvg) and as the shared library libvg.wlp."""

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
    svg = b.exports["nanosvg"]
    sources = [
        *svg["sources"],
        b.root / "src/shared/tinyvg/tinyvg_decode.c",
        b.src("libvg.c"),
    ]
    flags = [*svg["include"], *b.exports["tinyvg"]["include"], f"-I{b.src('include')}"]

    # libvg.a carries nanosvg and the decoder itself, so a statically linked
    # module takes the whole of it from -lvg.
    b.exports["sdk.archives"].append(
        wasm32.archive(
            f"{libdir}/libvg.a",
            wasm32.compile(sources, flags=flags, subdir="obj/wasm32/libvg"),
        )
    )

    # libvg.wlp: position-independent objects with default visibility,
    # NEEDING libc.wlp. libc.wlp defines no math function, so the ones nanosvg
    # calls (sinf, sqrtf, ...) are linked in from the position-independent
    # libm.a, as libc.wlp links its own. scripts/sdk/BUILD.py packs it
    # (sdk.libraries).
    pic_objs = wasm32.compile(
        sources,
        flags=[*flags, "-fPIC", "-fvisibility=default"],
        subdir="obj/wasm32-pic/libvg",
    )
    inputs = [b.exports["sdk.libm_pic"], b.exports["sdk.libc_wlp"]]
    libvg_wlp = wasm32.link(
        f"{libdir}/libvg.wlp", pic_objs, flags=SHARED, implicit=inputs, libs=inputs
    )
    b.exports["sdk.archives"].append(libvg_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libvg", libvg_wlp, b.src("lib.metadata"))
    )

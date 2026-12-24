"""wasm32 libui: the widget toolkit as libui.a in the staged sysroot (-lui),
and as the shared library libui.wlp."""


def build(b):
    wasm32 = b.toolchain("wasm32")
    libdir = b.exports["sdk.libdir"]
    sources = sorted(b.glob("src/*.c"))
    # The Zig binding compiles the toolkit alongside libui_shim.c, which
    # supplies its allocator and string functions (src/libui/zig).
    b.exports["libui.sources"] = sources
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{libdir}/libui.a", wasm32.compile(sources))
    )

    # libui.wlp (docs/architecture/41-dynamic-libraries.md): position-independent
    # objects with default visibility, NEEDING libc.wlp, which carries the C
    # library and the service runtime (its link stub is a link input, so
    # wasm-ld records the soname). A -pie main module that links -lui loads it
    # (wasmos-clang). scripts/sdk/BUILD.py packs it (sdk.libraries).
    pic_objs = wasm32.compile(
        sources, flags=["-fPIC", "-fvisibility=default"], subdir="obj/wasm32-pic/libui"
    )
    needed = [b.exports["sdk.libc_wlp"]]
    libui_wlp = wasm32.link(
        f"{libdir}/libui.wlp",
        pic_objs,
        flags=[
            "-shared",
            "--experimental-pic",
            "--no-entry",
            "--export-if-defined=__wasm_call_ctors",
            "--unresolved-symbols=import-dynamic",
            "--strip-debug",
        ],
        implicit=needed,
        libs=needed,
    )
    b.exports["sdk.archives"].append(libui_wlp)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libui", libui_wlp, b.src("lib.metadata"))
    )

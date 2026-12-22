"""wasm32 libsys: the guest service runtime (coroutines, IPC futures, async
entries) as libsys.a in the staged sysroot, and as the shared library
libsys.wlp."""

SOURCES = [
    "coroutine_wasm.c",
    "ipc_future_wasm.c",
    "service_runtime_wasm.c",
    "svc_watch_wasm.c",
    "sysfs_owner_wasm.c",
    "wap_meta.c",
]


def build(b):
    wasm32 = b.toolchain("wasm32")
    # Entry shims and Go glue are compiled per module by the drivers, not
    # archived; index them so tools see them with the archive's flags.
    for src in b.glob("wasm/*.c"):
        if src.name not in SOURCES:
            b.index(src, [wasm32.tc.cc, *wasm32.tc.cflags])
    objs = wasm32.compile(
        [b.src("wasm/" + s) for s in SOURCES], flags=b.exports["tinycbor"]["include"]
    )
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{b.exports['sdk.libdir']}/libsys.a", objs)
    )
    # libsys.wlp, the service runtime as a shared library (docs/architecture/
    # 41-dynamic-libraries.md), for a -pie main module: position-independent
    # objects with default visibility, NEEDING libcbor.wlp, whose TinyCBOR the
    # app-manifest reader calls, and libc.wlp (their link stubs are link
    # inputs, so wasm-ld records the sonames). The position-independent
    # libtinycbor.a stays in lib/pic for a -pie main module that links
    # -ltinycbor. scripts/sdk/BUILD.py packs it (sdk.libraries).
    libdir = b.exports["sdk.libdir"]
    cbor = b.exports["tinycbor"]
    pic = ["-fPIC", "-fvisibility=default"]
    pic_objs = wasm32.compile(
        [b.src("wasm/" + s) for s in SOURCES],
        flags=[*cbor["include"], *pic],
        subdir="obj/wasm32-pic/libsys",
    )
    cbor_pic = wasm32.archive(
        f"{libdir}/pic/libtinycbor.a",
        wasm32.compile(
            cbor["sources"],
            flags=[*cbor["include"], *pic],
            subdir="obj/wasm32-pic/tinycbor",
        ),
    )
    libc_wlp = b.exports["sdk.libc_wlp"]
    libsys_wlp = wasm32.link(
        f"{libdir}/libsys.wlp",
        pic_objs,
        flags=[
            "-shared",
            "--experimental-pic",
            "--no-entry",
            "--export-if-defined=__wasm_call_ctors",
            "--unresolved-symbols=import-dynamic",
            "--strip-debug",
        ],
        implicit=[b.exports["sdk.libcbor_wlp"], libc_wlp],
        libs=[b.exports["sdk.libcbor_wlp"], libc_wlp],
    )
    b.exports["sdk.archives"] += [cbor_pic, libsys_wlp]
    b.exports["sdk.libsys_wlp"] = libsys_wlp
    b.exports.setdefault("sdk.libraries", []).append(
        ("libsys", libsys_wlp, b.src("lib.metadata"))
    )

    # TinyCBOR (libs/tinycbor) for guests, as libtinycbor.a: the app-manifest
    # reader in libsys (wasmos/wap_meta.h) is built on it, and an app may use
    # cbor.h directly. A statically linked module calling wasmos_wap_* /
    # wasmos_cbor_* links -lcbor (libcbor.a, which carries TinyCBOR) or
    # -ltinycbor.
    cbor = b.exports["tinycbor"]
    cbor_objs = wasm32.compile(cbor["sources"], flags=cbor["include"])
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{b.exports['sdk.libdir']}/libtinycbor.a", cbor_objs)
    )

    # nanosvg (libs/nanosvg) for guests, as libnanosvg.a, for a module that
    # calls nanosvg itself (-lnanosvg). libui's vector icons
    # (wasmos/libui_svg.h) draw through libvg (src/libvg), which carries its
    # own copy.
    svg = b.exports["nanosvg"]
    svg_objs = wasm32.compile(svg["sources"], flags=svg["include"])
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{b.exports['sdk.libdir']}/libnanosvg.a", svg_objs)
    )

    # TinyVG (src/shared/tinyvg) for guests, as libtinyvg.a, for a module that
    # encodes or decodes TinyVG itself (-ltinyvg -lnanosvg); libvg carries the
    # decoder for libui's TinyVG icons.
    tvg = b.exports["tinyvg"]
    tvg_objs = wasm32.compile(tvg["sources"], flags=tvg["include"])
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{b.exports['sdk.libdir']}/libtinyvg.a", tvg_objs)
    )

    # Monocypher (libs/monocypher) for guests: Ed25519, X25519, BLAKE2b,
    # ChaCha20-Poly1305, Argon2 and SHA-512 as libmonocypher.a, which an app
    # links with -lmonocypher. The kernel compiles the same sources for package
    # signatures; nothing here crosses into it.
    mono = b.exports["monocypher"]
    mono_objs = wasm32.compile(mono["sources"], flags=mono["include"])
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{b.exports['sdk.libdir']}/libmonocypher.a", mono_objs)
    )

    # The same three, position-independent, in lib/pic: a -pie main module
    # links -lnanosvg, -ltinyvg and -lmonocypher from there
    # (docs/architecture/41-dynamic-libraries.md, scripts/sdk/wasmos-clang).
    pic = ["-fPIC", "-fvisibility=default"]
    for name, lib in (("nanosvg", svg), ("tinyvg", tvg), ("monocypher", mono)):
        objs = wasm32.compile(
            lib["sources"],
            flags=[*lib["include"], *pic],
            subdir=f"obj/wasm32-pic/{name}",
        )
        b.exports["sdk.archives"].append(
            wasm32.archive(f"{b.exports['sdk.libdir']}/pic/lib{name}.a", objs)
        )

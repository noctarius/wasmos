"""wasm32 libsys: the guest service runtime (coroutines, IPC futures, async
entries) as libsys.a in the staged sysroot."""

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
    # Position-independent, for a -pie main module that loads libc.wlp
    # (docs/architecture/41-dynamic-libraries.md).
    pic_objs = wasm32.compile(
        [b.src("wasm/" + s) for s in SOURCES],
        flags=[*b.exports["tinycbor"]["include"], "-fPIC", "-fvisibility=default"],
        subdir="obj/wasm32-pic/libsys",
    )
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{b.exports['sdk.libdir']}/pic/libsys.a", pic_objs)
    )

    # TinyCBOR (libs/tinycbor) for guests, as libtinycbor.a: the app-manifest
    # reader in libsys (wasmos/wap_meta.h) is built on it, and an app may use
    # cbor.h directly. A module calling wasmos_wap_* / wasmos_cbor_* links
    # -ltinycbor.
    cbor = b.exports["tinycbor"]
    cbor_objs = wasm32.compile(cbor["sources"], flags=cbor["include"])
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{b.exports['sdk.libdir']}/libtinycbor.a", cbor_objs)
    )

    # nanosvg (libs/nanosvg) for guests, as libnanosvg.a: libui's SVG icon
    # backend (wasmos/libui_svg.h) draws with it. A module that registers SVG
    # icons links -lnanosvg.
    svg = b.exports["nanosvg"]
    svg_objs = wasm32.compile(svg["sources"], flags=svg["include"])
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{b.exports['sdk.libdir']}/libnanosvg.a", svg_objs)
    )

    # TinyVG (src/shared/tinyvg) for guests, as libtinyvg.a: libui's TinyVG
    # icons (ui_icon_register_tvg in wasmos/libui_svg.h) decode with it into
    # nanosvg images. A module that registers TinyVG icons links -ltinyvg
    # -lnanosvg.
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

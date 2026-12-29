"""wasm32 libsys: the guest service runtime of src/libsys/wasm is part of the C
library and builds into libc.a and libc.wlp (src/libc/BUILD.py); the
app-manifest reader (wap_meta.c) builds into libcbor.a and libcbor.wlp
(src/libcbor/BUILD.py). This manifest indexes the per-module entry shims and Go
glue and the native libsys sources, and builds the third-party guest archives:
TinyCBOR, nanosvg, TinyVG and Monocypher, static and position-independent."""

import coroutines_sources
import libsys_sources
from wasmos_rules import NATIVE_RING3_CFLAGS

# The service runtime and the manifest reader, built by src/libc/BUILD.py and
# src/libcbor/BUILD.py.
ARCHIVED = [
    "chan_loop_wasm.c",
    "chan_wasm.c",
    "fs_wasm.c",
    "ipc_future_wasm.c",
    "service_runtime_wasm.c",
    "wap_meta.c",
]


def build(b):
    wasm32 = b.toolchain("wasm32")
    # Entry shims and Go glue are compiled per module by the drivers, not
    # archived; index them so tools see them with the archive's flags.
    for src in b.glob("wasm/*.c"):
        if src.name not in ARCHIVED:
            b.index(src, [wasm32.tc.cc, *wasm32.tc.cflags])
    # Native libsys (src/libsys/native) is compiled into each native module
    # that uses a part of it, by that module's manifest, and a source no module
    # of this configuration uses has no compile edge. Index every source once
    # with the flags of a native ring-3 module, so each is indexed and linted.
    native = b.toolchain("native")
    native_flags = [
        "-ffreestanding",
        "-fno-stack-protector",
        *NATIVE_RING3_CFLAGS,
        "-fno-builtin",
        "-nostdlib",
        f"-I{b.root / 'src/drivers/include'}",
        f"-I{b.root / 'abi/generated/c'}",
        f"-I{b.root / 'src/libc/include'}",
        f"-I{b.root / 'src/libsys/native/include'}",
    ]
    native_sources = [*b.glob("native/*.c"), *b.glob("native/zig/*.c")]
    for src in native_sources:
        b.index(src, [native.tc.cc, *native.tc.cflags, *native_flags])
    # The native builds of the shared coroutine and libsys sources, with the
    # define that selects the runtime; their WASM builds are libc's.
    shared = [
        *coroutines_sources.native(b.root),
        *libsys_sources.event_loop(b.root),
        *libsys_sources.svc_watch(b.root),
        *libsys_sources.sysfs_owner(b.root),
    ]
    for src in shared:
        b.index(
            src,
            [
                native.tc.cc,
                *native.tc.cflags,
                *native_flags,
                coroutines_sources.NATIVE_DEFINE,
            ],
        )
    libdir = b.exports["sdk.libdir"]
    pic = ["-fPIC", "-fvisibility=default"]

    # TinyCBOR (libs/tinycbor) for guests, as libtinycbor.a and, position-
    # independent, lib/pic/libtinycbor.a, for a module that calls cbor.h
    # directly (-ltinycbor). libcbor.a and libcbor.wlp carry their own copy,
    # which the app-manifest reader (wasmos/wap_meta.h) is built on.
    cbor = b.exports["tinycbor"]
    cbor_objs = wasm32.compile(cbor["sources"], flags=cbor["include"])
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{libdir}/libtinycbor.a", cbor_objs)
    )
    b.exports["sdk.archives"].append(
        wasm32.archive(
            f"{libdir}/pic/libtinycbor.a",
            wasm32.compile(
                cbor["sources"],
                flags=[*cbor["include"], *pic],
                subdir="obj/wasm32-pic/tinycbor",
            ),
        )
    )

    # nanosvg (libs/nanosvg) for guests, as libnanosvg.a, for a module that
    # calls nanosvg itself (-lnanosvg). libui's vector icons
    # (wasmos/libui_svg.h) draw through libvg (src/libvg), which carries its
    # own copy.
    svg = b.exports["nanosvg"]
    svg_objs = wasm32.compile(svg["sources"], flags=svg["include"])
    b.exports["sdk.archives"].append(wasm32.archive(f"{libdir}/libnanosvg.a", svg_objs))

    # TinyVG (src/shared/tinyvg) for guests, as libtinyvg.a, for a module that
    # encodes or decodes TinyVG itself (-ltinyvg -lnanosvg); libvg carries the
    # decoder for libui's TinyVG icons.
    tvg = b.exports["tinyvg"]
    tvg_objs = wasm32.compile(tvg["sources"], flags=tvg["include"])
    b.exports["sdk.archives"].append(wasm32.archive(f"{libdir}/libtinyvg.a", tvg_objs))

    # Monocypher (libs/monocypher) for guests: Ed25519, X25519, BLAKE2b,
    # ChaCha20-Poly1305, Argon2 and SHA-512 as libmonocypher.a, which an app
    # links with -lmonocypher. The kernel compiles the same sources for package
    # signatures; nothing here crosses into it.
    mono = b.exports["monocypher"]
    mono_objs = wasm32.compile(mono["sources"], flags=mono["include"])
    b.exports["sdk.archives"].append(
        wasm32.archive(f"{libdir}/libmonocypher.a", mono_objs)
    )

    # The same three, position-independent, in lib/pic: a -pie main module
    # links -lnanosvg, -ltinyvg and -lmonocypher from there
    # (docs/architecture/41-dynamic-libraries.md, scripts/sdk/wasmos-clang).
    for name, lib in (("nanosvg", svg), ("tinyvg", tvg), ("monocypher", mono)):
        objs = wasm32.compile(
            lib["sources"],
            flags=[*lib["include"], *pic],
            subdir=f"obj/wasm32-pic/{name}",
        )
        b.exports["sdk.archives"].append(
            wasm32.archive(f"{libdir}/pic/lib{name}.a", objs)
        )

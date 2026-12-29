"""font_service: native ring-3 Zig TTF service (static ELF for the target architecture)."""

import coroutines_sources
import libsys_sources
import openlibm_sources
from toolchains import arch
from wasmos_rules import (
    NATIVE_RING3_CFLAGS,
    install,
    native,
    native_libsys_modules,
    translate_c,
    zig_object,
)

# The Kconfig switch that builds this service (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_SVC_FONTSVC"

# The image runs in ring 3 (native(ring3=True)), so every object is
# position-independent: NATIVE_RING3_CFLAGS here, pie=True for the Zig object.
CFLAGS = [
    "-ffreestanding",
    "-fno-stack-protector",
    *NATIVE_RING3_CFLAGS,
    "-fno-builtin",
    "-nostdlib",
    "-O2",
]


def build(b):
    root = b.root
    drivers_inc, libc_inc = root / "src/drivers/include", root / "src/libc/include"
    libsys = root / "src/libsys/native"
    stb = root / "libs/stb"
    target = arch(b.cfg).zig_target
    font_c = translate_c(
        b,
        "font_service_c.zig",
        b.src("font_service_imports.h"),
        [root, stb, b.dir, drivers_inc, libc_inc, libsys / "include"],
        target,
        implicit=[
            *b.glob("*.h"),
            *b.glob("*.h", root=drivers_inc),
            *b.glob("wasmos/*.h", root=libc_inc),
            libc_inc / "fcntl.h",
            # Reached through wasmos_driver_abi.h.
            *b.glob("*.h", root=root / "abi/generated/c"),
            stb / "stb_truetype.h",
        ],
    )
    zig = zig_object(
        b,
        "font_service_zig.o",
        b.src("font_service.zig"),
        includes=[],
        modules={
            **native_libsys_modules(b, "font_service", target),
            "font_c": (font_c, []),
        },
        root_deps=["libsys", "font_c"],
        implicit=[*b.glob("*.zig"), *b.glob("zig/*.zig", root=libsys)],
        pie=True,
    )
    tc = b.toolchain("native")
    objs = [zig]
    objs += tc.compile(
        [libsys / "zig/libsys_native.c", libsys / "heap_native.c"],
        flags=CFLAGS + [f"-I{drivers_inc}", f"-I{libc_inc}", f"-I{libsys / 'include'}"],
        subdir="obj/font_service",
    )
    # The event loop and the channel library the font loader reads through,
    # with the native coroutine runtime whose futures the library's loop form
    # settles, built for the native runtime: the define selects it, and no
    # other source of this module reads it.
    objs += tc.compile(
        [
            *libsys_sources.event_loop(root),
            *libsys_sources.native_chan(root),
            *coroutines_sources.native(root),
        ],
        flags=CFLAGS
        + [f"-I{drivers_inc}", f"-I{libc_inc}", f"-I{libsys / 'include'}"]
        + [libsys_sources.NATIVE_DEFINE],
        subdir="obj/font_service",
    )
    objs += tc.compile(
        [root / coroutines_sources.DIR / arch(b.cfg).coroutine_asm],
        flags=[],
        subdir="obj/font_service",
    )
    objs += tc.compile(
        [b.src("stb_truetype_impl.c")],
        flags=CFLAGS
        + [f"-I{root}", f"-I{stb}", f"-I{b.dir}", f"-I{drivers_inc}", f"-I{libc_inc}"],
        subdir="obj/font_service",
    )
    objs += tc.compile(
        [
            root / "src/libc/src/ctype.c",
            root / "src/libc/src/string.c",
            root / "src/libc/src/mem.c",
        ],
        flags=CFLAGS + [f"-I{libc_inc}"],
        subdir="obj/font_service",
    )
    # stb_truetype's math: libc's libm (openlibm, openlibm_sources.ALL --
    # including the functions wasm32 takes from instructions) built for this
    # native target, as an archive so only the functions it calls link.
    libm = tc.archive(
        "obj/font_service/libm.a",
        tc.compile(
            [
                *openlibm_sources.sources(root, openlibm_sources.ALL),
                root / "src/libc/src/powf.c",
            ],
            flags=CFLAGS + [f"-I{libc_inc}", *openlibm_sources.flags(root)],
            subdir="obj/font_service/libm",
        ),
    )
    objs.append(libm)
    wap = native(b, "font_service", objs, entry="initialize", ring3=True)
    install(b, "system/services/fontsvc.wap", wap)

"""gfx_compositor: native ring-3 Zig service (static ELF for the target architecture)."""

import coroutines_sources
import libsys_sources
from toolchains import arch
from wasmos_rules import (
    NATIVE_RING3_CFLAGS,
    install,
    native,
    native_libsys_modules,
    translate_c,
    zig_object,
)

# The image runs in ring 3 (native(ring3=True)), so every object is
# position-independent: NATIVE_RING3_CFLAGS for the C objects linked beside
# the Zig object, pie=True for the Zig object.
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
    options = b.write_file(
        "gfx_compositor_build_options.zig",
        f"pub const gfx_trace: bool = {'true' if b.cfg.WASMOS_TRACE else 'false'};\n",
    )
    target = arch(b.cfg).zig_target
    headers = [
        *b.glob("*.h"),
        *b.glob("*.h", root=drivers_inc),
        *b.glob("wasmos/*.h", root=libc_inc),
        # Reached through wasmos_driver_abi.h.
        *b.glob("*.h", root=root / "abi/generated/c"),
    ]
    gfx_c = translate_c(
        b,
        "gfx_compositor_c.zig",
        b.src("gfx_compositor_imports.h"),
        [root, b.dir, drivers_inc, libc_inc, libsys / "include"],
        target,
        implicit=headers,
    )
    zig = zig_object(
        b,
        "gfx_compositor_zig.o",
        b.src("gfx_compositor.zig"),
        includes=[],
        modules={
            **native_libsys_modules(b, "gfx_compositor", target),
            "gfx_c": (gfx_c, []),
            "build_options": (options, []),
        },
        root_deps=["libsys", "gfx_c", "build_options"],
        implicit=[*b.glob("*.zig"), *b.glob("zig/*.zig", root=libsys)],
        pie=True,
    )
    tc = b.toolchain("native")
    sys_inc = [f"-I{drivers_inc}", f"-I{libc_inc}", f"-I{libsys / 'include'}"]
    objs = [zig]
    objs += tc.compile(
        [libsys / "zig/libsys_native.c"],
        flags=CFLAGS + sys_inc,
        subdir="obj/gfx_compositor",
    )
    objs += tc.compile(
        [
            root / "src/libc/src/ctype.c",
            root / "src/libc/src/string.c",
            root / "src/libc/src/mem.c",
        ],
        flags=CFLAGS + [f"-I{libc_inc}"],
        subdir="obj/gfx_compositor",
    )
    objs += tc.compile(
        [
            *libsys_sources.event_loop(root),
            *libsys_sources.svc_watch(root),
            *libsys_sources.sysfs_owner(root),
            *coroutines_sources.native(root),
        ],
        flags=CFLAGS + sys_inc + [coroutines_sources.NATIVE_DEFINE],
        subdir="obj/gfx_compositor",
    )
    objs += tc.compile(
        [root / coroutines_sources.DIR / arch(b.cfg).coroutine_asm],
        flags=NATIVE_RING3_CFLAGS,
        subdir="obj/gfx_compositor",
    )
    wap = native(b, "gfx_compositor", objs, entry="initialize", ring3=True)
    install(b, "system/services/gfxcomp.wap", wap)

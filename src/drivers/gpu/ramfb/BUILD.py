"""framebuffer_ramfb: native ring-3 driver (static ELF for the target architecture)."""

from wasmos_rules import NATIVE_RING3_CFLAGS, install, native

# The Kconfig switch that builds this driver (defined in the Kconfig beside this file).
CONFIG = "WASMOS_DRV_RAMFB"

# The image runs in ring 3 (native(ring3=True)), so every object is
# position-independent (NATIVE_RING3_CFLAGS).
CFLAGS = [
    "-ffreestanding",
    "-fno-builtin",
    "-fno-stack-protector",
    *NATIVE_RING3_CFLAGS,
    "-Oz",
    "-Wall",
    "-Wextra",
]


def build(b):
    fb = b.root / "src/drivers/gpu/framebuffer"
    flags = CFLAGS + [
        f"-I{b.root / 'src/drivers/include'}",
        f"-I{fb}",
        "-include",
        str(b.root / "src/libc/include/wasmos_cast.h"),
    ]
    objs = b.toolchain("native").compile(
        [
            b.src("framebuffer_ramfb_native.c"),
            b.root / "src/drivers/gpu/framebuffer/fbtext_server.c",
            b.root / "src/drivers/gpu/framebuffer/render.c",
        ],
        flags=flags,
        subdir="obj/framebuffer_ramfb",
    )
    wap = native(
        b,
        "framebuffer_ramfb",
        objs,
        entry="initialize",
        elf="framebuffer_ramfb_native.elf",
        ring3=True,
    )
    install(b, "system/drivers/fbramfb.wap", wap)

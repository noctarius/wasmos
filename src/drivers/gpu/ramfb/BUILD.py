"""framebuffer_ramfb: native ring-3 driver (static ELF for the target architecture)."""

from wasmos_rules import install, native

# The Kconfig switch that builds this driver (defined in the Kconfig beside this file).
CONFIG = "WASMOS_DRV_RAMFB"

CFLAGS = [
    "-ffreestanding",
    "-fno-builtin",
    "-fno-stack-protector",
    "-fno-pic",
    "-fno-pie",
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
        image_base="0x10000000",
        elf="framebuffer_ramfb_native.elf",
    )
    install(b, "system/drivers/fbramfb.wap", wap)

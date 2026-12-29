"""terminal: graphical terminal, a libui window hosting a shell on a vt pseudo slot.

A fixed-layout main module (docs/architecture/41-dynamic-libraries.md): its
link set loads libc.wlp, which carries the C library and the service runtime,
and libterm.wlp, the terminal emulator (linker.metadata [libraries]). libui
and its shim are compiled in, the shim without its own allocator and string
functions (WASMOS_LIBUI_SHIM_LIBC_WLP)."""

import coroutines_sources
from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_TERMINAL"


def build(b):
    wap = guest(
        b,
        "terminal",
        [
            b.src("terminal.zig"),
            b.src("grid.zig"),
            b.src("keys.zig"),
            b.root / "src/libc/zig/ringbuf.zig",
            b.root / "src/libc/zig/ringbuf_shim.c",
            b.root / "src/libui/zig/libui.zig",
            b.root / "src/libui/zig/libui_shim.c",
            *b.exports["libui.sources"],
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
        ],
        flags=[coroutines_sources.WASM_DEFINE, "-DWASMOS_LIBUI_SHIM_LIBC_WLP"],
        lang="zig",
    )
    install(b, "system/utils/terminal.wap", wap)

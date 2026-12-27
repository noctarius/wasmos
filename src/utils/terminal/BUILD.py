"""terminal: graphical terminal, a libui window hosting a shell on a vt pseudo slot."""

import coroutines_sources
import libsys_sources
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
            *coroutines_sources.wasm(b.root),
            b.root / "src/libsys/wasm/ipc_future_wasm.c",
            *libsys_sources.svc_watch(b.root),
            b.root / "src/libui/zig/libui.zig",
            b.root / "src/libui/zig/libui_shim.c",
            *b.exports["libui.sources"],
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
        ],
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
    )
    install(b, "system/utils/terminal.wap", wap)

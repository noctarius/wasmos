"""ac97: driver guest module."""

import coroutines_sources
from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside this file).
CONFIG = "WASMOS_DRV_AC97"


def build(b):
    wap = guest(
        b,
        "ac97",
        [
            b.src("ac97.zig"),
            b.src("../pcm_server.zig"),
            b.root / "src/libc/zig/driver.zig",
            b.root / "src/libc/zig/ringbuf.zig",
            b.root / "src/libc/zig/ringbuf_shim.c",
            *coroutines_sources.wasm(b.root),
            b.root / "src/libsys/wasm/ipc_future_wasm.c",
            b.root / "src/libsys/wasm/service_runtime_wasm.c",
            b.root / "src/libsys/wasm/service_async_entry_wasm.c",
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
        ],
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
    )
    install(b, "system/drivers/ac97.wap", wap)

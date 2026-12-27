"""audio: the system audio service (docs/architecture/39-audio.md)."""

import coroutines_sources
from wasmos_rules import guest, install

# The Kconfig switch that builds this service (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_SVC_AUDIO"


def build(b):
    wap = guest(
        b,
        "audio",
        [
            b.src("audio_service.zig"),
            b.src("mix.zig"),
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
    install(b, "system/services/audio.wap", wap)

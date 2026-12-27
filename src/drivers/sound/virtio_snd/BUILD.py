"""virtio_snd: driver guest module."""

import coroutines_sources
import libsys_sources
from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside this file).
CONFIG = "WASMOS_DRV_VIRTIO_SND"


def build(b):
    wap = guest(
        b,
        "virtio_snd",
        [
            b.src("virtio_snd.zig"),
            b.src("../pcm_server.zig"),
            b.root / "src/libc/zig/driver.zig",
            b.root / "src/libc/zig/vring.zig",
            b.root / "src/libc/zig/vring_shim.c",
            b.root / "src/libc/zig/virtio_modern.zig",
            b.root / "src/libc/zig/virtio_modern_shim.c",
            b.root / "src/libc/zig/ringbuf.zig",
            b.root / "src/libc/zig/ringbuf_shim.c",
            *libsys_sources.wasm_runtime(b.root),
            b.root / "src/libsys/wasm/service_async_entry_wasm.c",
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
        ],
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
    )
    install(b, "system/drivers/virtio_snd.wap", wap)

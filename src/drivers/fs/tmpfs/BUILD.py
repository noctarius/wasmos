"""fs_tmpfs: driver guest module."""

import coroutines_sources
import libsys_sources
from wasmos_rules import guest

# The Kconfig switch that builds this driver (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_DRV_FS_TMPFS"


def build(b):
    guest(
        b,
        "fs_tmpfs",
        [
            b.src("fs_tmpfs.zig"),
            b.src("fs_tmpfs_store.zig"),
            b.root / "src/libc/zig/driver.zig",
            b.root / "src/libc/zig/chan.zig",
            # The C cores this backend serves channels with (doc 33), and the
            # C heap they allocate from (malloc over the Zig allocator).
            b.root / "src/libc/zig/c_alloc_shim.c",
            b.root / "src/libsys/common/chan.c",
            b.root / "src/libsys/wasm/chan_wasm.c",
            b.root / "src/libsys/wasm/chan_loop_wasm.c",
            b.root / "src/drivers/fs/common/fs_backend_trust.c",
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

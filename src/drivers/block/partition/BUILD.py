"""partition_manager: driver guest module."""

import coroutines_sources
from wasmos_rules import guest

# The Kconfig switch that builds this driver (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_DRV_PARTITION"


def build(b):
    guest(
        b,
        "partition_manager",
        [
            b.src("partition_manager.zig"),
            b.root / "src/libc/zig/driver.zig",
            b.src("partition_table.zig"),
            b.src("reconcile.zig"),
            b.src("mounts.zig"),
            b.src("inflight.zig"),
            b.src("backends.zig"),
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

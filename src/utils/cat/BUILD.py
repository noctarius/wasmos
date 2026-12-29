"""cat: system utility guest module."""

import coroutines_sources
import libsys_sources
from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_CAT"


def build(b):
    wap = guest(
        b,
        "cat",
        [
            b.src("cat.zig"),
            *libsys_sources.wasm_runtime(b.root),
            # The fs layer its file calls are requests of (wasmos.fs), and the
            # C heap that layer allocates from: c_alloc_shim.c serves it from
            # the Zig allocator driver.zig exports.
            *libsys_sources.wasm_fs(b.root),
            b.root / "src/libc/zig/c_alloc_shim.c",
            b.root / "src/libc/zig/driver.zig",
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
        ],
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
    )
    install(b, "system/utils/cat.wap", wap)

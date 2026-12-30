"""midi: the system MIDI service (docs/architecture/39-audio.md, "Music")."""

import coroutines_sources
import libsys_sources
from wasmos_rules import guest, install

# The Kconfig switch that builds this service (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_SVC_MIDI"


def build(b):
    wap = guest(
        b,
        "midi",
        [
            b.src("midi_service.zig"),
            b.src("cmem.zig"),
            b.src("midi_synth.c"),
            b.root / "src/libc/zig/audio.zig",
            b.root / "src/libc/zig/driver.zig",
            b.root / "src/libc/zig/ringbuf.zig",
            b.root / "src/libc/zig/ringbuf_shim.c",
            *libsys_sources.wasm_runtime(b.root),
            b.root / "src/libsys/wasm/service_async_entry_wasm.c",
            # The fs layer the SoundFont is read through, and the allocator
            # its C calls take from the Zig heap (driver.zig exports it).
            *libsys_sources.wasm_fs(b.root),
            b.root / "src/libc/zig/c_alloc_shim.c",
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
        ],
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
        # tinysoundfont's math is libc's (openlibm, one object per function).
        libs=["-lc"],
    )
    install(b, "system/services/midi.wap", wap)

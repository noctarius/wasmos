"""player: the media player, a libui window over the audio and midi services."""

import coroutines_sources
import libsys_sources
from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_PLAYER"


def build(b):
    wap = guest(
        b,
        "player",
        [
            b.src("player.zig"),
            b.root / "src/libui/zig/libui.zig",
            b.root / "src/libui/zig/libui_shim.c",
            *b.exports["libui.sources"],
            b.root / "src/libc/zig/audio.zig",
            b.root / "src/libc/zig/driver.zig",
            b.root / "src/libc/zig/ringbuf.zig",
            b.root / "src/libc/zig/ringbuf_shim.c",
            b.root / "src/libc/zig/filechooser.zig",
            b.root / "src/libaudiocodec/zig/audiocodec.zig",
            b.root / "src/libc/zig/wav.zig",
            b.root / "src/libaudiocodec/audiocodec.c",
            *libsys_sources.wasm_runtime(b.root),
            # The fs layer the player reads its files through; its malloc and
            # free are libui_shim.c's.
            *libsys_sources.wasm_fs(b.root),
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
        ],
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
        # libaudiocodec's decoders call libc's math and qsort (one object
        # each in libc.a; nothing else of libc is linked).
        libs=["-lc"],
    )
    install(b, "system/utils/player.wap", wap)
    # A tone long enough to pause, seek and stop by key while it plays
    # (tests/test_player.py): 440 Hz for 8 s, FLAC mono at 32000 Hz.
    flac = b.root / "src/utils/play/make_tone_flac.py"
    b.command(
        ["long440.flac"],
        [b.tools["python"], flac, "long440.flac", "440", "8000", "32000", "1"],
        inputs=[flac],
        description="FLAC long440.flac",
    )
    install(b, "system/sounds/long440.flac", "long440.flac")

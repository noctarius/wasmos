"""play: play a WAV file or a test tone through the audio service."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(
        b,
        "play",
        [
            b.src("play.zig"),
            b.root / "src/libc/zig/audio.zig",
            b.root / "src/libc/zig/driver.zig",
            b.root / "src/libc/zig/ringbuf.zig",
            b.root / "src/libc/zig/ringbuf_shim.c",
            b.root / "src/libsys/wasm/coroutine_wasm.c",
            b.root / "src/libsys/wasm/ipc_future_wasm.c",
            b.root / "src/libsys/wasm/service_runtime_wasm.c",
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
        ],
        lang="zig",
    )
    install(b, "system/utils/play.wap", wap)
    # The sample sound: 880 Hz for 500 ms, 16-bit mono at 22050 Hz, so playing
    # it exercises the service's channel duplication and resampling.
    gen = b.src("make_tone_wav.py")
    b.command(
        ["tone880.wav"],
        [b.tools["python"], gen, "tone880.wav", "880", "500", "22050", "1", "16"],
        inputs=[gen],
        description="WAV tone880.wav",
    )
    install(b, "system/sounds/tone880.wav", "tone880.wav")

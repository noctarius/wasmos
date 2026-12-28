"""play: play a sound file (WAV, MIDI, Ogg Vorbis, MP3, FLAC) or a test tone
through the audio service."""

import coroutines_sources
import libsys_sources
from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_PLAY"


def build(b):
    wap = guest(
        b,
        "play",
        [
            b.src("play.zig"),
            b.root / "src/libc/zig/audio.zig",
            b.root / "src/libc/zig/midi.zig",
            b.root / "src/libaudiocodec/zig/audiocodec.zig",
            b.root / "src/libc/zig/wav.zig",
            b.root / "src/libaudiocodec/audiocodec.c",
            b.root / "src/libc/zig/driver.zig",
            b.root / "src/libc/zig/ringbuf.zig",
            b.root / "src/libc/zig/ringbuf_shim.c",
            *libsys_sources.wasm_runtime(b.root),
            # The fs layer play reads its file through, and the allocator its
            # C calls take from the Zig heap (driver.zig exports it).
            *libsys_sources.wasm_fs(b.root),
            b.root / "src/libc/zig/c_alloc_shim.c",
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
    # 660 Hz for 500 ms, 16-bit stereo at 44100 Hz with the 18-byte "fmt "
    # chunk: its data starts at byte 46, so `play`'s first 4096-byte read ends
    # inside a frame.
    b.command(
        ["tone660.wav"],
        [b.tools["python"], gen, "tone660.wav", "660", "500", "44100", "2", "16", "18"],
        inputs=[gen],
        description="WAV tone660.wav",
    )
    install(b, "system/sounds/tone660.wav", "tone660.wav")
    # Two adjoining flute notes, A4 then A5, half a second each: the midi
    # service's recording test.
    mid = b.src("make_notes_mid.py")
    b.command(
        ["notes.mid"],
        [b.tools["python"], mid, "notes.mid"],
        inputs=[mid],
        description="MIDI notes.mid",
    )
    install(b, "system/sounds/notes.mid", "notes.mid")
    # A song with nothing to play, which must still end.
    b.command(
        ["empty.mid"],
        [b.tools["python"], mid, "empty.mid", "empty"],
        inputs=[mid],
        description="MIDI empty.mid",
    )
    install(b, "system/sounds/empty.mid", "empty.mid")
    # The decoders' test tones (libaudiocodec): one second each, a sine at half
    # scale. FLAC is written here (698 Hz, mono at 32000 Hz, so the service
    # duplicates and resamples it). No Ogg Vorbis or MP3 encoder can be
    # assumed on a build host, so those two are committed: 523 Hz and 587 Hz,
    # stereo at 44100 Hz, made by make_tone_lossy.py with libvorbis and LAME;
    # generated tones, no third-party content (CC0).
    flac = b.src("make_tone_flac.py")
    b.command(
        ["tone698.flac"],
        [b.tools["python"], flac, "tone698.flac", "698", "1000", "32000", "1"],
        inputs=[flac],
        description="FLAC tone698.flac",
    )
    install(b, "system/sounds/tone698.flac", "tone698.flac")
    install(b, "system/sounds/tone523.ogg", b.src("tone523.ogg"))
    install(b, "system/sounds/tone587.mp3", b.src("tone587.mp3"))

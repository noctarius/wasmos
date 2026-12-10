"""Write the MIDI file `play` ships with for the midi service's test.

usage: make_notes_mid.py <out.mid> [empty]

A Standard MIDI File, format 0, 480 ticks a quarter at the default 120 bpm
(a tick is 1/960 s): General MIDI flute (program 74, numbered from 1), A4
(440 Hz) for 500 ms, then A5 (880 Hz) for 500 ms starting the moment A4 ends.
The notes adjoin so the song holds no silence of its own: the integration test
(tests/test_audio_playback.py) cuts exact-zero runs as underruns, then finds
where 880 Hz takes over from 440 Hz.

`empty` writes a song with a program change and nothing to play: it must
still end.
"""

import struct
import sys

FLUTE = 73  # zero-based program number
A4, A5 = 69, 81
HALF_SECOND = 480  # ticks


def varlen(v):
    out = [v & 0x7F]
    v >>= 7
    while v:
        out.insert(0, 0x80 | (v & 0x7F))
        v >>= 7
    return bytes(out)


def main(argv):
    if len(argv) > 2 and argv[2] == "empty":
        events = [
            varlen(0) + bytes([0xC0, FLUTE]),
            varlen(0) + bytes([0xFF, 0x2F, 0x00]),
        ]
    else:
        events = [
            varlen(0) + bytes([0xC0, FLUTE]),
            varlen(0) + bytes([0x90, A4, 100]),
            varlen(HALF_SECOND) + bytes([0x80, A4, 0]),
            varlen(0) + bytes([0x90, A5, 100]),
            varlen(HALF_SECOND) + bytes([0x80, A5, 0]),
            varlen(0) + bytes([0xFF, 0x2F, 0x00]),
        ]
    track = b"".join(events)
    data = (
        b"MThd"
        + struct.pack(">IHHH", 6, 0, 1, 480)
        + b"MTrk"
        + struct.pack(">I", len(track))
        + track
    )
    with open(argv[1], "wb") as f:
        f.write(data)


if __name__ == "__main__":
    main(sys.argv)

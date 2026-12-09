"""Write a sine tone as a PCM WAV file: the sample sound `play` ships with.

usage: make_tone_wav.py <out.wav> <hz> <ms> <rate> <channels> <bits> [fmt_bytes]

`fmt_bytes` 18 writes the WAVEFORMATEX form of the "fmt " chunk (a trailing
cbSize of 0), which many encoders emit; the default is the 16-byte form.

The tone is at half scale. The integration test (tests/test_audio_playback.py)
plays the installed file and measures it, so the parameters it is built with
are the ones that test expects.
"""

import math
import struct
import sys


def main(argv):
    out, hz, ms, rate, channels, bits = argv[1], *map(int, argv[2:7])
    fmt_bytes = int(argv[7]) if len(argv) > 7 else 16
    frames = rate * ms // 1000
    data = bytearray()
    for i in range(frames):
        v = math.sin(2.0 * math.pi * hz * i / rate) * 0.5
        sample = (
            struct.pack("<h", int(v * 32767))
            if bits == 16
            else struct.pack("<B", 128 + int(v * 127))
        )
        data += sample * channels
    block = channels * bits // 8
    fmt = struct.pack("<HHIIHH", 1, channels, rate, rate * block, block, bits)
    if fmt_bytes == 18:
        fmt += struct.pack("<H", 0)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt
    body += b"data" + struct.pack("<I", len(data)) + bytes(data)
    with open(out, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", len(body)) + body)


if __name__ == "__main__":
    main(sys.argv)

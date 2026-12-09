"""Write a sine tone as a PCM WAV file: the sample sound `play` ships with.

usage: make_tone_wav.py <out.wav> <hz> <ms> <rate> <channels> <bits>

The tone is at half scale. The integration test (tests/test_audio_playback.py)
plays the installed file and measures it, so the parameters it is built with
are the ones that test expects.
"""

import math
import struct
import sys
import wave


def main(argv):
    out, hz, ms, rate, channels, bits = argv[1], *map(int, argv[2:7])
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
    with wave.open(out, "wb") as w:
        w.setnchannels(channels)
        w.setsampwidth(bits // 8)
        w.setframerate(rate)
        w.writeframes(bytes(data))


if __name__ == "__main__":
    main(sys.argv)

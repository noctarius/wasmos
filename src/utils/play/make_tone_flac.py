#!/usr/bin/env python3
"""Write a FLAC file holding a sine tone at half scale, 16-bit.

    make_tone_flac.py <out.flac> <hz> <ms> <rate> <channels>

The encoder is the smallest one the format allows: one STREAMINFO block and
fixed-size frames of VERBATIM subframes (the samples stored as they are, no
prediction), each frame with its CRC-8 header check and CRC-16 footer
(https://xiph.org/flac/format.html). The file is as large as a WAV of the
same tone; what it exercises is the decoder's framing, not its compression.
"""

import math
import struct
import sys

BLOCK = 4096
AMPLITUDE = 16384


def crc8(data):
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def crc16(data):
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = (
                ((crc << 1) ^ 0x8005) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
            )
    return crc


def utf8_number(n):
    """FLAC's frame number coding: UTF-8's scheme extended to 31 bits."""
    if n < 0x80:
        return bytes([n])
    for length in range(2, 7):
        if n < 1 << (5 * length + 1):
            break
    out = []
    for _ in range(length - 1):
        out.append(0x80 | (n & 0x3F))
        n >>= 6
    lead = (0xFF << (8 - length)) & 0xFF
    return bytes([lead | n] + out[::-1])


def streaminfo(rate, channels, total):
    bits = (rate << 44) | ((channels - 1) << 41) | (15 << 36) | total
    body = (
        struct.pack(">HH", BLOCK, BLOCK)
        + b"\0" * 6
        + bits.to_bytes(8, "big")
        + b"\0" * 16
    )
    # Last metadata block, type 0 (STREAMINFO), 34 bytes.
    return bytes([0x80]) + len(body).to_bytes(3, "big") + body


def frame(number, channels, samples):
    """One frame of `samples` (a list per channel, equal lengths)."""
    count = len(samples[0])
    header = bytearray(b"\xff\xf8")  # sync, fixed block size
    # Block size: 16-bit (count - 1) at the header's end; sample rate from
    # STREAMINFO.
    header.append(0x70)
    # Independent channels, 16 bits per sample.
    header.append(((channels - 1) << 4) | 0x08)
    header += utf8_number(number)
    header += struct.pack(">H", count - 1)
    header.append(crc8(header))
    body = bytearray(header)
    for channel in samples:
        body.append(0x02)  # VERBATIM, no wasted bits
        body += struct.pack(f">{count}h", *channel)
    body += struct.pack(">H", crc16(body))
    return bytes(body)


def main():
    if len(sys.argv) != 6:
        sys.exit(__doc__)
    out, hz, ms, rate, channels = sys.argv[1], *(int(a) for a in sys.argv[2:])
    total = rate * ms // 1000
    tone = [
        round(AMPLITUDE * math.sin(2 * math.pi * hz * i / rate)) for i in range(total)
    ]
    data = bytearray(b"fLaC") + streaminfo(rate, channels, total)
    for number, start in enumerate(range(0, total, BLOCK)):
        block = tone[start : start + BLOCK]
        data += frame(number, channels, [block] * channels)
    with open(out, "wb") as f:
        f.write(data)


if __name__ == "__main__":
    main()

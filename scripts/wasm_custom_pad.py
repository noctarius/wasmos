#!/usr/bin/env python3
"""Append a custom section of `size` pseudo-random bytes to a wasm module.

A custom section (id 0) is ignored by every runtime, so the module still loads
and runs unchanged; only its size grows. The bytes are deterministic (a fixed
xorshift seed), so the output is reproducible. Used to build packages larger
than one transfer buffer for the loader tests.

    wasm_custom_pad.py IN.wasm OUT.wasm SIZE
"""

import sys

SECTION_NAME = b"wasmos.pad"


def uleb128(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def pad_bytes(size: int) -> bytes:
    state = 0x9E3779B97F4A7C15
    out = bytearray(size)
    for i in range(0, size, 8):
        state ^= (state << 13) & 0xFFFFFFFFFFFFFFFF
        state ^= state >> 7
        state ^= (state << 17) & 0xFFFFFFFFFFFFFFFF
        chunk = state.to_bytes(8, "little")
        out[i : i + 8] = chunk[: min(8, size - i)]
    return bytes(out)


def main() -> int:
    if len(sys.argv) != 4:
        sys.stderr.write(__doc__)
        return 2
    src, dst, size = sys.argv[1], sys.argv[2], int(sys.argv[3])
    module = open(src, "rb").read()
    if module[:4] != b"\0asm":
        sys.stderr.write(f"{src}: not a wasm module\n")
        return 1
    payload = uleb128(len(SECTION_NAME)) + SECTION_NAME + pad_bytes(size)
    with open(dst, "wb") as f:
        f.write(module + b"\x00" + uleb128(len(payload)) + payload)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

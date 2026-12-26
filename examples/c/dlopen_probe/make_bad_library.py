#!/usr/bin/env python3
"""Writes a dylink.0 library module whose one data segment lies outside the
data block dl_load gives it (docs/architecture/41-dynamic-libraries.md,
"dlopen"): a test fixture for tests/test_library_ro_window.py, which no
toolchain emits.

  --kind abs    the segment's offset is `i32.const PLACEHOLDER` (an absolute
                address, five bytes, padded) instead of `global.get
                __memory_base`; dlopen_probe overwrites PLACEHOLDER with the
                offset of a read-only window, and the memory import's minimum
                PAGES_PLACEHOLDER with its memory size, before it hands the
                package over;
  --kind long   the segment is at `global.get __memory_base`, as wasm-ld writes
                it, but LONG_BYTES long while MEM_INFO declares MEM_SIZE bytes.

The module is otherwise what wasm-ld writes for a library with one data symbol
and no code: MEM_INFO, the `env.__memory_base` and `env.memory` imports (the
memory's minimum a placeholder in --kind abs), and the data section.
"""

import argparse

# dlopen_probe.c's WIN_PLACEHOLDER, as a five-byte padded signed LEB128.
PLACEHOLDER = 0x0FED1054
MEM_SIZE = 16
LONG_BYTES = 8192
FILL = 0xA5
# dlopen_probe.c's WIN_PAGES_PLACEHOLDER, the memory import's minimum in
# --kind abs, as a five-byte padded unsigned LEB128: the runtime validates an
# absolute segment against that minimum and refuses a minimum above the link
# set's current size, so dlopen_probe sets it to that size.
PAGES_PLACEHOLDER = 0x0FED1055


def uleb(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def sleb5(value):
    """`value` (0 <= value < 2^31) as a signed LEB128 padded to five bytes."""
    out = bytearray()
    for i in range(5):
        byte = (value >> (7 * i)) & 0x7F
        out.append(byte | 0x80 if i < 4 else byte)
    return bytes(out)


def name(text):
    raw = text.encode()
    return uleb(len(raw)) + raw


def section(sid, body):
    return bytes([sid]) + uleb(len(body)) + body


def module(kind):
    mem_info = uleb(MEM_SIZE) + uleb(2) + uleb(0) + uleb(0)
    dylink = name("dylink.0") + bytes([1]) + uleb(len(mem_info)) + mem_info
    imports = (
        uleb(2)
        + name("env")
        + name("__memory_base")
        + bytes([0x03, 0x7F, 0x00])
        + name("env")
        + name("memory")
        + bytes([0x02, 0x00])
        + (sleb5(PAGES_PLACEHOLDER) if kind == "abs" else uleb(1))
    )
    if kind == "abs":
        offset = bytes([0x41]) + sleb5(PLACEHOLDER) + bytes([0x0B])
        length = MEM_SIZE
    else:
        offset = bytes([0x23, 0x00, 0x0B])
        length = LONG_BYTES
    data = uleb(1) + uleb(0) + offset + uleb(length) + bytes([FILL]) * length
    return (
        b"\0asm\x01\0\0\0"
        + section(0, dylink)
        + section(2, imports)
        + section(12, uleb(1))
        + section(11, data)
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kind", choices=("abs", "long"), required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()
    with open(args.output, "wb") as out:
        out.write(module(args.kind))


if __name__ == "__main__":
    main()

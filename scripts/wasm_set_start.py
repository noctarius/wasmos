#!/usr/bin/env python3
"""Make an exported function a wasm module's start function.

Writes OUT.wasm: IN.wasm with a start section (id 8) naming the function
exported as EXPORT, in place of any start section IN.wasm has. The function
must take and return nothing (WebAssembly 1.0, 2.5.9). No toolchain emits a
start function of the producer's choosing, so the tests of a start function's
behaviour build theirs this way (examples/c/startfn_probe).

    wasm_set_start.py IN.wasm OUT.wasm EXPORT
"""

import sys

SECTION_TYPE = 1
SECTION_IMPORT = 2
SECTION_FUNCTION = 3
SECTION_EXPORT = 7
SECTION_START = 8
EXTERNAL_FUNC = 0x00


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


def read_uleb(data: bytes, off: int) -> tuple[int, int]:
    value = 0
    shift = 0
    while True:
        byte = data[off]
        off += 1
        value |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return value, off
        shift += 7


def read_name(data: bytes, off: int) -> tuple[bytes, int]:
    size, off = read_uleb(data, off)
    return data[off : off + size], off + size


def skip_limits(data: bytes, off: int) -> int:
    flags, off = read_uleb(data, off)
    _, off = read_uleb(data, off)
    if flags & 1:
        _, off = read_uleb(data, off)
    return off


def sections(module: bytes) -> list[tuple[int, bytes]]:
    out = []
    off = 8
    while off < len(module):
        sid = module[off]
        size, body = read_uleb(module, off + 1)
        out.append((sid, module[body : body + size]))
        off = body + size
    return out


def imported_functions(payload: bytes) -> int:
    count, off = read_uleb(payload, 0)
    funcs = 0
    for _ in range(count):
        _, off = read_name(payload, off)
        _, off = read_name(payload, off)
        kind = payload[off]
        off += 1
        if kind == EXTERNAL_FUNC:
            _, off = read_uleb(payload, off)
            funcs += 1
        elif kind == 0x01:  # table: reftype, limits
            off = skip_limits(payload, off + 1)
        elif kind == 0x02:  # memory: limits
            off = skip_limits(payload, off)
        elif kind == 0x03:  # global: valtype, mutability
            off += 2
        elif kind == 0x04:  # tag: attribute, type index
            _, off = read_uleb(payload, off + 1)
        else:
            raise ValueError(f"unknown import kind {kind:#x}")
    return funcs


def type_is_nullary(types: bytes, index: int) -> bool:
    count, off = read_uleb(types, 0)
    for i in range(count):
        if types[off] != 0x60:
            raise ValueError("type section entry is not a function type")
        params, off = read_uleb(types, off + 1)
        off += params
        results, off = read_uleb(types, off)
        off += results
        if i == index:
            return params == 0 and results == 0
    raise ValueError(f"type {index} out of range")


def main() -> int:
    if len(sys.argv) != 4:
        sys.stderr.write(__doc__)
        return 2
    src, dst, export = sys.argv[1], sys.argv[2], sys.argv[3].encode()
    module = open(src, "rb").read()
    if module[:4] != b"\0asm":
        sys.stderr.write(f"{src}: not a wasm module\n")
        return 1
    parts = sections(module)
    payload = {sid: body for sid, body in parts if sid != 0}

    func_index = None
    count, off = read_uleb(payload.get(SECTION_EXPORT, b"\0"), 0)
    for _ in range(count):
        name, off = read_name(payload[SECTION_EXPORT], off)
        kind = payload[SECTION_EXPORT][off]
        index, off = read_uleb(payload[SECTION_EXPORT], off + 1)
        if kind == EXTERNAL_FUNC and name == export:
            func_index = index
    if func_index is None:
        sys.stderr.write(f"{src}: exports no function {export.decode()}\n")
        return 1
    imported = (
        imported_functions(payload[SECTION_IMPORT]) if SECTION_IMPORT in payload else 0
    )
    if func_index < imported:
        sys.stderr.write(f"{src}: {export.decode()} is an import\n")
        return 1
    count, off = read_uleb(payload[SECTION_FUNCTION], 0)
    for _ in range(func_index - imported + 1):
        type_index, off = read_uleb(payload[SECTION_FUNCTION], off)
    if not type_is_nullary(payload[SECTION_TYPE], type_index):
        sys.stderr.write(f"{src}: {export.decode()} takes or returns a value\n")
        return 1

    start = uleb128(func_index)
    out = bytearray(module[:8])
    for sid, body in parts:
        if sid == SECTION_START:
            continue
        out += bytes([sid]) + uleb128(len(body)) + body
        if sid == SECTION_EXPORT:
            out += bytes([SECTION_START]) + uleb128(len(start)) + start
    with open(dst, "wb") as f:
        f.write(out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

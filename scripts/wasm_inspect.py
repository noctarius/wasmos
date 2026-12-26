#!/usr/bin/env python3
import argparse
import struct

WASM_MAGIC = b"\0asm"
WASM_VERSION = 1
WASMOS_MAGIC = b"WASMOSAP"
WASMOS_APP_VERSION = 17
# Versions 14 and 15 have the same header, which ends at asset_size; versions 16
# and 17 append native_abi. Version 14's compiled records have no kind; a
# compiled record before version 17 has no cpu_features.
WASMOS_APP_VERSION_MIN = 14
# ELF e_machine values that tag a package's WARP AOT binaries.
AOT_MACHINES = {62: "x86_64", 183: "aarch64"}
# The optional CPU features an AOT record may require, per machine
# (WASMOS_APP_CPU_* in wasmos_wap_format.h).
CPU_FEATURES = {183: {1 << 0: "lse"}}
# Signature algorithms of the record that ends a signed package.
SIG_ALGS = {1: "Ed25519", 2: "RSA-PSS-SHA512"}
SUBSYSTEM_TAG_LEN = 8
# Fixed-size record with no trailing name: wasmos_app_region_t in
# src/drivers/include/wasmos_wap_format.h, which owns the whole layout.
REGION_RECORD_LEN = 6
# Asset formats (WASMOS_APP_ASSET_FORMAT_*).
ASSET_FORMATS = {1: "cbor", 2: "svg", 3: "tvg"}
# Package flags (WASMOS_APP_FLAG_* in wasmos_wap_format.h), in bit order.
APP_FLAGS = [
    (1 << 0, "driver"),
    (1 << 1, "service"),
    (1 << 2, "app"),
    (1 << 3, "needs-priv"),
    (1 << 4, "native"),
    (1 << 5, "storage-bootstrap"),
    (1 << 6, "wants-tty"),
    (1 << 7, "wants-gui"),
    (1 << 8, "library"),
]
APP_FLAG_NATIVE = 1 << 4
APP_FLAG_LIBRARY = 1 << 8
# dylink.0 subsections (tool-conventions DynamicLinking.md).
DYLINK_MEM_INFO = 1
DYLINK_NEEDED = 2


class ReadError(Exception):
    pass


def read_bytes(data, off, size):
    if off + size > len(data):
        raise ReadError("unexpected end of file")
    return data[off : off + size], off + size


def cpu_feature_names(machine, features):
    """The names of the CPU features an AOT record of `machine` requires; a bit
    this tool does not know is named by its value."""
    names = []
    known = CPU_FEATURES.get(machine, {})
    for bit in range(32):
        if features & (1 << bit):
            names.append(known.get(1 << bit, f"0x{1 << bit:x}"))
    return names


def read_u32_le(data, off):
    raw, off = read_bytes(data, off, 4)
    return struct.unpack("<I", raw)[0], off


def read_u16_le(data, off):
    raw, off = read_bytes(data, off, 2)
    return struct.unpack("<H", raw)[0], off


def read_varuint32(data, off):
    result = 0
    shift = 0
    while True:
        if off >= len(data):
            raise ReadError("unexpected end of file")
        b = data[off]
        off += 1
        result |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            break
        shift += 7
        if shift > 35:
            raise ReadError("varuint32 too large")
    return result, off


def read_name(data, off):
    length, off = read_varuint32(data, off)
    raw, off = read_bytes(data, off, length)
    try:
        return raw.decode("utf-8"), off
    except UnicodeDecodeError:
        return raw.decode("latin1", errors="replace"), off


def package_kind(flags):
    """The package's kind, as its flags make it: library, driver, service or
    app (the kernel's precedence when more than one role bit is set), prefixed
    "native " for a native image, or "unknown" with no role bit."""
    if flags & APP_FLAG_LIBRARY:
        kind = "library"
    elif flags & (1 << 0):
        kind = "driver"
    elif flags & (1 << 1):
        kind = "service"
    elif flags & (1 << 2):
        kind = "app"
    else:
        kind = "unknown"
    return ("native " + kind) if flags & APP_FLAG_NATIVE else kind


def flag_names(flags):
    """The names of the set flags, in bit order; an unknown bit as its hex value."""
    names = [name for bit, name in APP_FLAGS if flags & bit]
    known = 0
    for bit, _ in APP_FLAGS:
        known |= bit
    rest = flags & ~known
    for i in range(32):
        if rest & (1 << i):
            names.append(f"0x{1 << i:X}")
    return names


def parse_dylink(payload, p):
    """Read a dylink.0 custom section's subsections from `p` on: the memory and
    table sizes (MEM_INFO) and the libraries the module needs (NEEDED)."""
    info = {"mem_info": None, "needed": []}
    while p < len(payload):
        kind = payload[p]
        p += 1
        size, p = read_varuint32(payload, p)
        body, p = read_bytes(payload, p, size)
        q = 0
        if kind == DYLINK_MEM_INFO:
            values = []
            for _ in range(4):
                v, q = read_varuint32(body, q)
                values.append(v)
            info["mem_info"] = tuple(values)
        elif kind == DYLINK_NEEDED:
            count, q = read_varuint32(body, q)
            for _ in range(count):
                name, q = read_name(body, q)
                info["needed"].append(name)
    return info


def parse_wasmos_app(data):
    if len(data) < 8:
        raise ReadError("file too small for WASMOS header")
    if data[:8] != WASMOS_MAGIC:
        return None
    off = 8
    version, off = read_u16_le(data, off)
    header_size, off = read_u16_le(data, off)
    flags, off = read_u32_le(data, off)
    name_len, off = read_u32_le(data, off)
    entry_len, off = read_u32_le(data, off)
    wasm_size, off = read_u32_le(data, off)
    dep_count, off = read_u32_le(data, off)
    cap_count, off = read_u32_le(data, off)
    mem_hint_count, off = read_u32_le(data, off)
    compiled_count, off = read_u32_le(data, off)
    off += SUBSYSTEM_TAG_LEN
    region_count, off = read_u32_le(data, off)
    signature_size, off = read_u32_le(data, off)
    asset_count, off = read_u32_le(data, off)
    asset_offset, off = read_u32_le(data, off)
    asset_size, off = read_u32_le(data, off)
    native_abi = 0
    if version >= 16:
        native_abi, off = read_u32_le(data, off)
    if (
        not WASMOS_APP_VERSION_MIN <= version <= WASMOS_APP_VERSION
        or header_size != off
    ):
        raise ReadError(
            f"unsupported WASMOS-APP version {version} (header_size {header_size}); "
            f"this tool reads versions {WASMOS_APP_VERSION_MIN} to {WASMOS_APP_VERSION}"
        )
    # Sections begin immediately after the fixed header and are walked in exactly
    # the order the packer writes them. Every count has to be stepped over, even
    # one nothing here reports, or the payload offset lands mid-section.
    off = header_size
    name_raw, off = read_bytes(data, off, name_len)
    entry_raw, off = read_bytes(data, off, entry_len)
    for _ in range(dep_count):
        # strength (u8), kind (u8), name_len (u16), then the name bytes
        _, off = read_bytes(data, off, 2)
        _name_len, off = read_u16_le(data, off)
        _, off = read_bytes(data, off, _name_len)
    for _ in range(cap_count):
        _name_len, off = read_u32_le(data, off)
        _flags, off = read_u32_le(data, off)
        _, off = read_bytes(data, off, _name_len)
    off += region_count * REGION_RECORD_LEN
    for _ in range(mem_hint_count):
        _, off = read_u32_le(data, off)
        _, off = read_u32_le(data, off)
        _, off = read_u32_le(data, off)
    # The asset table: u16 format, u16 name_len, u32 size, name, data.
    assets = []
    if asset_count:
        if asset_offset != off:
            raise ReadError("asset table is not where the mem hints end")
        end = off + asset_size
        for _ in range(asset_count):
            fmt, off = read_u16_le(data, off)
            nlen, off = read_u16_le(data, off)
            size, off = read_u32_le(data, off)
            name, off = read_bytes(data, off, nlen)
            _, off = read_bytes(data, off, size)
            assets.append(
                (
                    name.decode("utf-8", errors="replace"),
                    ASSET_FORMATS.get(fmt, f"format {fmt}"),
                    size,
                )
            )
        if off != end:
            raise ReadError("asset records do not fill the asset table")
    wasm_off = off
    if wasm_off + wasm_size > len(data):
        raise ReadError("wasm payload exceeds file size")
    off += wasm_size
    # Each record: u16 machine, u16 kind (0 = WARP AOT binary, 1 = native
    # payload of a native-backed library; not read in version 14), u32 size,
    # u32 ABI tag, and from version 17 u32 required CPU features.
    aot = []
    native = []
    compiled_bytes = 0
    for _ in range(compiled_count):
        machine, off = read_u16_le(data, off)
        kind, off = read_u16_le(data, off)
        size, off = read_u32_le(data, off)
        _abi, off = read_u32_le(data, off)
        features = 0
        if version >= 17:
            features, off = read_u32_le(data, off)
        arch = AOT_MACHINES.get(machine, f"e_machine {machine}")
        if version >= 15 and kind == 1:
            native.append((arch, size))
        else:
            aot.append((arch, size, cpu_feature_names(machine, features)))
        compiled_bytes += size
    # The binaries follow the table back to back; a table that claims more than
    # the file holds is refused, as the kernel's parser refuses it.
    if off + compiled_bytes > len(data):
        raise ReadError("compiled binaries exceed file size")
    off += compiled_bytes
    signature = None
    if signature_size:
        # The record that ends a signed package: u16 algorithm, u16 length, the
        # 16-byte key id, then the signature (WASMOS_APP_SIG_* in wasmos_app.h).
        alg, off = read_u16_le(data, off)
        sig_len, off = read_u16_le(data, off)
        key_id, off = read_bytes(data, off, 16)
        if off + sig_len != len(data) or 20 + sig_len != signature_size:
            raise ReadError("signature record does not end the package")
        signature = (SIG_ALGS.get(alg, f"algorithm {alg}"), key_id.hex())
    return {
        "version": version,
        "flags": flags,
        "name": name_raw.decode("utf-8", errors="replace"),
        "entry": entry_raw.decode("utf-8", errors="replace"),
        "wasm_offset": wasm_off,
        "wasm_size": wasm_size,
        "signed": signature_size != 0,
        "signature": signature,
        "aot": aot,
        "native": native,
        "native_abi": native_abi,
        "assets": assets,
    }


def skip_limits(data: bytes, off: int) -> int:
    """Skip a `limits` (core spec 5.3.5): flags, the minimum, and the maximum
    when flag bit 0 is set. Returns the offset after it."""
    flags, off = read_varuint32(data, off)
    _, off = read_varuint32(data, off)
    if flags & 1:
        _, off = read_varuint32(data, off)
    return off


def parse_wasm(data):
    if len(data) < 8:
        raise ReadError("file too small for wasm header")
    if data[:4] != WASM_MAGIC:
        raise ReadError("missing wasm magic")
    version = struct.unpack("<I", data[4:8])[0]
    if version != WASM_VERSION:
        raise ReadError(f"unexpected wasm version {version}")

    off = 8
    imports = []
    func_imports = []
    exports = []
    type_count = None
    func_count = None
    code_count = None
    code_bodies = []
    data_count = None
    data_total = 0
    table_count = None
    elem_count = None
    elem_segments = []
    dylink = None

    while off < len(data):
        section_id = data[off]
        off += 1
        size, off = read_varuint32(data, off)
        payload, off = read_bytes(data, off, size)
        p = 0
        if section_id == 0:
            name, p = read_name(payload, p)
            if name == "dylink.0":
                dylink = parse_dylink(payload, p)
        elif section_id == 1:
            count, p = read_varuint32(payload, p)
            type_count = count
        elif section_id == 2:
            count, p = read_varuint32(payload, p)
            for _ in range(count):
                mod, p = read_name(payload, p)
                name, p = read_name(payload, p)
                kind = payload[p]
                p += 1
                if kind == 0:
                    _, p = read_varuint32(payload, p)
                    kind_name = "func"
                    func_imports.append((mod, name))
                elif kind == 1:
                    # tabletype = reftype limits (core spec 5.3.6).
                    p += 1
                    p = skip_limits(payload, p)
                    kind_name = "table"
                elif kind == 2:
                    # memtype = limits (core spec 5.3.7).
                    p = skip_limits(payload, p)
                    kind_name = "memory"
                elif kind == 3:
                    _, p = read_varuint32(payload, p)
                    _, p = read_varuint32(payload, p)
                    kind_name = "global"
                else:
                    kind_name = f"unknown({kind})"
                imports.append((mod, name, kind_name))
        elif section_id == 3:
            count, p = read_varuint32(payload, p)
            func_count = count
        elif section_id == 7:
            count, p = read_varuint32(payload, p)
            for _ in range(count):
                name, p = read_name(payload, p)
                kind = payload[p]
                p += 1
                index, p = read_varuint32(payload, p)
                if kind == 0:
                    kind_name = "func"
                elif kind == 1:
                    kind_name = "table"
                elif kind == 2:
                    kind_name = "memory"
                elif kind == 3:
                    kind_name = "global"
                else:
                    kind_name = f"unknown({kind})"
                exports.append((name, kind_name, index))
        elif section_id == 10:
            count, p = read_varuint32(payload, p)
            code_count = count
            code_bodies = []
            for _ in range(count):
                body_size, p = read_varuint32(payload, p)
                body, p = read_bytes(payload, p, body_size)
                code_bodies.append(body)
        elif section_id == 4:
            count, p = read_varuint32(payload, p)
            table_count = count
            for _ in range(count):
                _, p = read_bytes(payload, p, 1)
                flags, p = read_varuint32(payload, p)
                _, p = read_varuint32(payload, p)
                if flags & 1:
                    _, p = read_varuint32(payload, p)
        elif section_id == 9:
            count, p = read_varuint32(payload, p)
            elem_count = count
            for _ in range(count):
                flags, p = read_varuint32(payload, p)
                if flags in (0, 2):
                    if flags == 2:
                        _, p = read_varuint32(payload, p)
                    while p < len(payload) and payload[p] != 0x0B:
                        p += 1
                    if p < len(payload):
                        p += 1
                    elem_count_entries, p = read_varuint32(payload, p)
                    indices = []
                    for _ in range(elem_count_entries):
                        idx, p = read_varuint32(payload, p)
                        indices.append(idx)
                    elem_segments.append(indices)
                else:
                    elem_count_entries, p = read_varuint32(payload, p)
                    for _ in range(elem_count_entries):
                        _, p = read_varuint32(payload, p)
        elif section_id == 11:
            count, p = read_varuint32(payload, p)
            data_count = count
            total = 0
            for _ in range(count):
                flags, p = read_varuint32(payload, p)
                if flags == 0:
                    while p < len(payload) and payload[p] != 0x0B:
                        p += 1
                    if p < len(payload):
                        p += 1
                elif flags == 1:
                    pass
                elif flags == 2:
                    _, p = read_varuint32(payload, p)
                    while p < len(payload) and payload[p] != 0x0B:
                        p += 1
                    if p < len(payload):
                        p += 1
                elif flags == 3:
                    _, p = read_varuint32(payload, p)
                data_size, p = read_varuint32(payload, p)
                total += data_size
                _, p = read_bytes(payload, p, data_size)
            data_total = total

    return {
        "type_count": type_count,
        "func_count": func_count,
        "code_count": code_count,
        "imports": imports,
        "func_imports": func_imports,
        "exports": exports,
        "code_bodies": code_bodies,
        "data_count": data_count,
        "data_total": data_total,
        "table_count": table_count,
        "elem_count": elem_count,
        "elem_segments": elem_segments,
        "dylink": dylink,
    }


def parse_locals(body, off):
    count, off = read_varuint32(body, off)
    for _ in range(count):
        _, off = read_varuint32(body, off)
        _, off = read_bytes(body, off, 1)
    return off


def skip_memarg(body, off):
    _, off = read_varuint32(body, off)
    _, off = read_varuint32(body, off)
    return off


def scan_calls_in_body(body):
    calls = []
    off = parse_locals(body, 0)
    while off < len(body):
        op = body[off]
        off += 1
        if op == 0x0B:
            break
        if op in (0x02, 0x03, 0x04):
            if off >= len(body):
                break
            if body[off] == 0x40:
                off += 1
            else:
                _, off = read_varuint32(body, off)
        elif op == 0x05:
            continue
        elif op in (0x0C, 0x0D):
            _, off = read_varuint32(body, off)
        elif op == 0x0E:
            cnt, off = read_varuint32(body, off)
            for _ in range(cnt):
                _, off = read_varuint32(body, off)
            _, off = read_varuint32(body, off)
        elif op == 0x0F:
            continue
        elif op == 0x10:
            idx, off = read_varuint32(body, off)
            calls.append(idx)
        elif op == 0x11:
            _, off = read_varuint32(body, off)
            if off < len(body):
                off += 1
            calls.append(("indirect", None))
        elif op in (0x1A, 0x1B):
            continue
        elif op in (0x20, 0x21, 0x22, 0x23, 0x24):
            _, off = read_varuint32(body, off)
        elif op in (
            0x28,
            0x29,
            0x2A,
            0x2B,
            0x2C,
            0x2D,
            0x2E,
            0x2F,
            0x30,
            0x31,
            0x32,
            0x33,
            0x34,
            0x35,
            0x36,
            0x37,
            0x38,
            0x39,
            0x3A,
            0x3B,
            0x3C,
            0x3D,
            0x3E,
        ):
            off = skip_memarg(body, off)
        elif op in (0x3F, 0x40):
            if off < len(body):
                off += 1
        elif op == 0x41:
            _, off = read_varuint32(body, off)
        elif op == 0x42:
            _, off = read_varuint32(body, off)
        elif op == 0x43:
            off += 4
        elif op == 0x44:
            off += 8
        elif op == 0xFC or op == 0xFD:
            _, off = read_varuint32(body, off)
        else:
            continue
    return calls


def main():
    parser = argparse.ArgumentParser(description="Inspect wasm or .wap files.")
    parser.add_argument("path", help="Path to .wasm or .wap")
    parser.add_argument(
        "--raw",
        action="store_true",
        help="Print raw import/export lists without headers",
    )
    parser.add_argument(
        "--calls", action="store_true", help="Scan function bodies for call opcodes"
    )
    args = parser.parse_args()

    with open(args.path, "rb") as f:
        data = f.read()

    app_info = None
    if data.startswith(WASMOS_MAGIC):
        app_info = parse_wasmos_app(data)
        wasm_data = data[
            app_info["wasm_offset"] : app_info["wasm_offset"] + app_info["wasm_size"]
        ]
    else:
        wasm_data = data

    # A native package carries an ELF image where a wasm module would be.
    native = bool(app_info and app_info["flags"] & APP_FLAG_NATIVE)
    info = None if native else parse_wasm(wasm_data)

    if not args.raw:
        if app_info:
            flags = app_info["flags"]
            print("WASMOS-LIB" if flags & APP_FLAG_LIBRARY else "WASMOS-APP")
            print(f"name: {app_info['name']}")
            print(f"kind: {package_kind(flags)}")
            print(f"entry: {app_info['entry'] or '(none)'}")
            print(f"flags: 0x{flags:08X} ({', '.join(flag_names(flags)) or 'none'})")
            image = "native_size" if native else "wasm_size"
            print(f"{image}: {app_info['wasm_size']}")
            if app_info["signature"]:
                alg, key_id = app_info["signature"]
                print(f"signed: {alg}, key {key_id}")
            else:
                print("signed: no")
            aot = ", ".join(
                f"{arch} ({size} bytes{', requires ' + '+'.join(req) if req else ''})"
                for arch, size, req in app_info["aot"]
            )
            print(f"aot: {aot or 'none'}")
            payloads = ", ".join(
                f"{arch} ({size} bytes)" for arch, size in app_info["native"]
            )
            print(f"native: {payloads or 'none'}")
            if app_info["native_abi"]:
                print(f"system-call table: 0x{app_info['native_abi']:08X} (ring 3)")
            assets = ", ".join(
                f"{name} ({fmt}, {size} bytes)"
                for name, fmt, size in app_info["assets"]
            )
            print(f"assets: {assets or 'none'}")
            print("")
        if native:
            print("native image: not a wasm module, nothing further to inspect")
            return 0
        print("WASM")
        dylink = info["dylink"]
        if dylink is None:
            print("linking: static")
        else:
            print("linking: dynamic (dylink.0)")
            print(f"needed: {', '.join(dylink['needed']) or 'none'}")
            if dylink["mem_info"]:
                mem, mem_align, table, table_align = dylink["mem_info"]
                print(
                    f"mem_info: memory {mem} bytes (align 2^{mem_align}), "
                    f"table {table} (align 2^{table_align})"
                )
        if info["type_count"] is not None:
            print(f"types: {info['type_count']}")
        if info["func_count"] is not None:
            print(f"functions: {info['func_count']}")
        if info["code_count"] is not None:
            print(f"code: {info['code_count']}")
        if info["data_count"] is not None:
            print(f"data segments: {info['data_count']} bytes={info['data_total']}")
        if info["table_count"] is not None:
            print(f"tables: {info['table_count']}")
        if info["elem_count"] is not None:
            print(f"elements: {info['elem_count']}")
        if info.get("elem_segments"):
            for i, seg in enumerate(info["elem_segments"]):
                preview = ", ".join(str(x) for x in seg[:8])
                if len(seg) > 8:
                    preview += ", ..."
                print(f"elem[{i}] indices: {preview}")
        print("")
        print("imports:")
    if info is None:
        return 0
    for mod, name, kind in info["imports"]:
        print(f"{mod}.{name} ({kind})")
    if not args.raw:
        print("")
        print("exports:")
    for name, kind, index in info["exports"]:
        print(f"{name} ({kind}) idx={index}")

    if args.calls and info["code_bodies"]:
        print("")
        print("calls:")
        import_count = len(info["func_imports"])
        for i, body in enumerate(info["code_bodies"]):
            calls = scan_calls_in_body(body)
            if not calls:
                print(f"func[{i}] calls: (none)")
                continue
            parts = []
            for idx in calls:
                if isinstance(idx, tuple) and idx[0] == "indirect":
                    parts.append("call_indirect")
                    continue
                if idx < import_count:
                    mod, name = info["func_imports"][idx]
                    parts.append(f"{idx}:{mod}.{name}")
                else:
                    parts.append(f"{idx}:func")
            print(f"func[{i}] calls: " + ", ".join(parts))

    return 0


if __name__ == "__main__":
    raise SystemExit(main())

// libz_as - an AssemblyScript main module that compresses with libz.wlp
// through the SDK's binding (wasmos/libz.h;
// docs/architecture/41-dynamic-libraries.md, "Consumers in Other Languages").
// It is a fixed-layout main module: the libraries are placed in its library
// region.
//
// It prints "libz_as: crc32 <v> adler32 <v> round <rc> <rc> <n> <same> hello
// <rc> <n> corrupt <rc> truncated <rc> stream <rc> <n>": the CRC-32 of
// "123456789" and the Adler-32 of "Wikipedia" (their published check values),
// 448 bytes of "wasmos " compressed as gzip at level 9 and decompressed as
// WASMOS_Z_AUTO (both 0, the length, and 1 when the bytes came back), CPython's
// zlib.compress(b"hello") decompressed (0, 5), that stream with its Adler-32's
// last byte flipped (DATA) and without its last byte (TRUNCATED), and
// CPython's gzip.compress(b"hello", mtime=0) decompressed through a stream one
// byte at a time (WASMOS_Z_END, 5).

import {std} from "./wasmos";
import {
    Z_AUTO,
    Z_FINISH,
    Z_GZIP,
    Z_RUN,
    Z_ZLIB,
    zAdler32,
    zCompress,
    zCrc32,
    zDecompress,
    zFree,
    zInflateNew,
    zStep,
} from "./libz";

// Static buffers in this module's data, so their addresses are fixed.
const digits = memory.data<u8>([0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39]);
const wikipedia = memory.data<u8>([0x57, 0x69, 0x6b, 0x69, 0x70, 0x65, 0x64, 0x69, 0x61]);
const zlibHello = memory.data<u8>([
    0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x06, 0x2c, 0x02, 0x15,
]);
const gzipHello = memory.data<u8>([
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07,
    0x00, 0x86, 0xa6, 0x10, 0x36, 0x05, 0x00, 0x00, 0x00,
]);
const bad = memory.data(13);
const data = memory.data(448);
const packed = memory.data(640);
const back = memory.data(448);
const out = memory.data(16);
const streamed = memory.data(16);
// u32 results and the stream handle.
const zlen = memory.data(4);
const n = memory.data(4);
const hn = memory.data(4);
const ignored = memory.data(4);
const used = memory.data(4);
const produced = memory.data(4);
const stream = memory.data(4);

export function main(args: Array<string>): i32 {
    const crc = zCrc32(0, digits, 9);
    const adler = zAdler32(1, wikipedia, 9);

    const word = "wasmos ";
    for (let i: u32 = 0; i < 448; i++) {
        store<u8>(data + i, <u8>word.charCodeAt(i % 7));
    }
    const compressRc = zCompress(Z_GZIP, 9, data, 448, packed, 640, zlen);
    const decompressRc = zDecompress(Z_AUTO, packed, load<u32>(zlen), back, 448, n);
    const same = memory.compare(back, data, 448) == 0 ? 1 : 0;

    memory.copy(bad, zlibHello, 13);
    store<u8>(bad + 12, load<u8>(bad + 12) ^ 1);
    const helloRc = zDecompress(Z_ZLIB, zlibHello, 13, out, 16, hn);
    const corruptRc = zDecompress(Z_ZLIB, bad, 13, out, 16, ignored);
    const truncatedRc = zDecompress(Z_ZLIB, zlibHello, 12, out, 16, ignored);

    let stepRc = zInflateNew(Z_GZIP, stream);
    let fed: u32 = 0;
    let made: u32 = 0;
    while (stepRc == 0 && fed < 25) {
        const flush = fed + 1 == 25 ? Z_FINISH : Z_RUN;
        stepRc = zStep(
            load<usize>(stream),
            gzipHello + fed,
            1,
            used,
            streamed + made,
            16 - made,
            produced,
            flush,
        );
        fed += load<u32>(used);
        made += load<u32>(produced);
    }
    zFree(load<usize>(stream));

    std.println(
        "libz_as: crc32 " +
            crc.toString() +
            " adler32 " +
            adler.toString() +
            " round " +
            compressRc.toString() +
            " " +
            decompressRc.toString() +
            " " +
            load<u32>(n).toString() +
            " " +
            same.toString() +
            " hello " +
            helloRc.toString() +
            " " +
            load<u32>(hn).toString() +
            " corrupt " +
            corruptRc.toString() +
            " truncated " +
            truncatedRc.toString() +
            " stream " +
            stepRc.toString() +
            " " +
            made.toString(),
    );
    return 0;
}

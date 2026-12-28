// libcompress_as - an AssemblyScript main module that compresses and writes
// and reads a zip archive with libcompress.wlp through the SDK's binding
// (wasmos/libcompress.h; docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). It is a fixed-layout main module: the
// libraries -- libcompress.wlp and the codec libraries it needs -- are placed
// in its library region.
//
// It prints "libcompress_as: methods <mask> gzip <rc> <rc> <n> <same> detect
// <method> stream <rc> <n> zip <rc> <count> <rc> <n> <same> unknown <rc>":
// the methods the build carries (wasmos_compress_methods, in decimal), 448
// bytes of "wasmos " gzip-compressed and decompressed (both 0, the length,
// and 1 when the bytes came back), the method detected in the gzip bytes
// (3), the gzip bytes decompressed by an AUTO stream one byte at a time
// (WASMOS_COMPRESS_END, 448), a zip archive of the 448 bytes deflated written
// and read back (0, 1 entry, 0, 448, 1), and the detection of "hello"
// (UNKNOWN_FORMAT).

import {std} from "./wasmos";
import {
    COMPRESS_AUTO,
    COMPRESS_DECODE,
    COMPRESS_FINISH,
    COMPRESS_GZIP,
    COMPRESS_LEVEL_DEFAULT,
    COMPRESS_RUN,
    COMPRESS_ZIP_DEFLATE,
    compressCompress,
    compressDecompress,
    compressDetect,
    compressFree,
    compressMethods,
    compressNew,
    compressStep,
    compressZipAdd,
    compressZipCount,
    compressZipCreate,
    compressZipData,
    compressZipFinish,
    compressZipFree,
    compressZipOpen,
    compressZipRead,
} from "./libcompress";

// Static buffers in this module's data, so their addresses are fixed.
const data = memory.data(448);
const packed = memory.data(1100);
const back = memory.data(448);
const streamed = memory.data(448);
const zipped = memory.data(448);
const name = memory.data<u8>([0x61, 0x2e, 0x74, 0x78, 0x74]); // "a.txt"
const hello = memory.data<u8>([0x68, 0x65, 0x6c, 0x6c, 0x6f]); // "hello"
// The u32 results and the handles.
const zlen = memory.data(4);
const n = memory.data(4);
const used = memory.data(4);
const produced = memory.data(4);
const count = memory.data(4);
const zn = memory.data(4);
const zipLen = memory.data(4);
const zipBytes = memory.data(4);
const stream = memory.data(4);
const writer = memory.data(4);
const reader = memory.data(4);

export function main(args: Array<string>): i32 {
    const methods = compressMethods();
    const word = "wasmos ";
    for (let i: u32 = 0; i < 448; i++) {
        store<u8>(data + i, <u8>word.charCodeAt(i % 7));
    }
    const compressRc = compressCompress(
        COMPRESS_GZIP,
        COMPRESS_LEVEL_DEFAULT,
        data,
        448,
        packed,
        1100,
        zlen,
    );
    const decompressRc = compressDecompress(COMPRESS_GZIP, packed, load<u32>(zlen), back, 448, n);
    const same = memory.compare(back, data, 448) == 0 ? 1 : 0;
    const detected = compressDetect(packed, load<u32>(zlen));

    let stepRc = compressNew(COMPRESS_AUTO, COMPRESS_DECODE, 0, stream);
    let fed: u32 = 0;
    let made: u32 = 0;
    const total = load<u32>(zlen);
    while (stepRc == 0 && fed < total) {
        const mode = fed + 1 == total ? COMPRESS_FINISH : COMPRESS_RUN;
        stepRc = compressStep(
            load<usize>(stream),
            packed + fed,
            1,
            used,
            streamed + made,
            448 - made,
            produced,
            mode,
        );
        fed += load<u32>(used);
        made += load<u32>(produced);
    }
    compressFree(load<usize>(stream));

    let readRc: i32 = -1;
    let zipRc = compressZipCreate(writer);
    if (zipRc == 0) {
        zipRc = compressZipAdd(
            load<usize>(writer),
            name,
            5,
            data,
            448,
            COMPRESS_ZIP_DEFLATE,
            COMPRESS_LEVEL_DEFAULT,
            0,
        );
    }
    if (zipRc == 0) {
        zipRc = compressZipFinish(load<usize>(writer));
    }
    if (zipRc == 0) {
        zipRc = compressZipData(load<usize>(writer), zipBytes, zipLen);
    }
    if (zipRc == 0) {
        zipRc = compressZipOpen(load<usize>(zipBytes), load<u32>(zipLen), reader);
    }
    if (zipRc == 0) {
        zipRc = compressZipCount(load<usize>(reader), count);
    }
    if (zipRc == 0) {
        readRc = compressZipRead(load<usize>(reader), 0, zipped, 448, zn);
    }
    compressZipFree(load<usize>(reader));
    compressZipFree(load<usize>(writer));
    const zipSame = memory.compare(zipped, data, 448) == 0 ? 1 : 0;
    const unknown = compressDetect(hello, 5);

    std.println(
        "libcompress_as: methods " +
            methods.toString() +
            " gzip " +
            compressRc.toString() +
            " " +
            decompressRc.toString() +
            " " +
            load<u32>(n).toString() +
            " " +
            same.toString() +
            " detect " +
            detected.toString() +
            " stream " +
            stepRc.toString() +
            " " +
            made.toString() +
            " zip " +
            zipRc.toString() +
            " " +
            load<u32>(count).toString() +
            " " +
            readRc.toString() +
            " " +
            load<u32>(zn).toString() +
            " " +
            zipSame.toString() +
            " unknown " +
            unknown.toString(),
    );
    return 0;
}

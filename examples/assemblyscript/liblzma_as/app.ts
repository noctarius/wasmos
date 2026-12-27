// liblzma_as - an AssemblyScript main module that compresses with
// liblzma.wlp through the SDK's binding (wasmos/liblzma.h;
// docs/architecture/41-dynamic-libraries.md, "Consumers in Other
// Languages"). It is a fixed-layout main module: the libraries are placed in
// its library region.
//
// It prints "liblzma_as: hello <rc> <n> two <rc> <n> round <rc> <rc> <n>
// <same> corrupt <rc> truncated <rc> stream <rc> <n> max <rc>": the xz CLI's
// preset-0 stream of "hello hello hello hello hello" decompressed (0, 29),
// two copies of it with four bytes of stream padding between them (0, 58),
// 448 bytes of "wasmos " compressed at preset 0 and decompressed (both 0, the
// length, and 1 when the bytes came back), the stream with a byte of its
// CRC64 flipped (DATA) and without its last byte (TRUNCATED), the stream
// decompressed by a stream one byte at a time (WASMOS_LZMA_END, 29), and a
// stream limited to 64 KiB refusing the stream's 256 KiB dictionary
// (TOO_LARGE).

import {std} from "./wasmos";
import {
    LZMA_CHECK_CRC32,
    LZMA_FINISH,
    LZMA_MEMLIMIT_DEFAULT,
    LZMA_PRESET_MIN,
    LZMA_RUN,
    lzmaCompress,
    lzmaDecompress,
    lzmaDecompressNew,
    lzmaFree,
    lzmaSetMemlimit,
    lzmaStep,
} from "./liblzma";

// Static buffers in this module's data, so their addresses are fixed.
const refHello = memory.data<u8>([
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46, 0x02, 0x00, 0x21, 0x01,
    0x0c, 0x00, 0x00, 0x00, 0x8f, 0x98, 0x41, 0x9c, 0xe0, 0x00, 0x1c, 0x00, 0x0c, 0x5d, 0x00, 0x34,
    0x19, 0x49, 0xdb, 0x85, 0x5c, 0x67, 0xf2, 0x19, 0x1b, 0x08, 0x00, 0x00, 0x64, 0x78, 0x33, 0x6b,
    0x7c, 0xde, 0x9b, 0x6d, 0x00, 0x01, 0x28, 0x1d, 0x58, 0x77, 0xdd, 0x1e, 0x1f, 0xb6, 0xf3, 0x7d,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a,
]);
const two = memory.data(148);
const bad = memory.data(72);
const data = memory.data(448);
const packed = memory.data(1100);
const back = memory.data(448);
const out = memory.data(64);
const streamed = memory.data(64);
// The u32 results and the stream handles.
const zlen = memory.data(4);
const n = memory.data(4);
const hn = memory.data(4);
const tn = memory.data(4);
const ignored = memory.data(4);
const used = memory.data(4);
const produced = memory.data(4);
const stream = memory.data(4);
const limited = memory.data(4);

export function main(args: Array<string>): i32 {
    const helloRc = lzmaDecompress(refHello, 72, out, 64, LZMA_MEMLIMIT_DEFAULT, hn);
    memory.copy(two, refHello, 72);
    memory.fill(two + 72, 0, 4);
    memory.copy(two + 76, refHello, 72);
    const twoRc = lzmaDecompress(two, 148, out, 64, LZMA_MEMLIMIT_DEFAULT, tn);

    const word = "wasmos ";
    for (let i: u32 = 0; i < 448; i++) {
        store<u8>(data + i, <u8>word.charCodeAt(i % 7));
    }
    const compressRc = lzmaCompress(
        LZMA_PRESET_MIN,
        LZMA_CHECK_CRC32,
        data,
        448,
        packed,
        1100,
        zlen,
    );
    const decompressRc = lzmaDecompress(
        packed,
        load<u32>(zlen),
        back,
        448,
        LZMA_MEMLIMIT_DEFAULT,
        n,
    );
    const same = memory.compare(back, data, 448) == 0 ? 1 : 0;

    memory.copy(bad, refHello, 72);
    store<u8>(bad + 44, load<u8>(bad + 44) ^ 1);
    const corruptRc = lzmaDecompress(bad, 72, out, 64, LZMA_MEMLIMIT_DEFAULT, ignored);
    const truncatedRc = lzmaDecompress(refHello, 71, out, 64, LZMA_MEMLIMIT_DEFAULT, ignored);

    let stepRc = lzmaDecompressNew(stream);
    let fed: u32 = 0;
    let made: u32 = 0;
    while (stepRc == 0 && fed < 72) {
        const mode = fed + 1 == 72 ? LZMA_FINISH : LZMA_RUN;
        stepRc = lzmaStep(
            load<usize>(stream),
            refHello + fed,
            1,
            used,
            streamed + made,
            64 - made,
            produced,
            mode,
        );
        fed += load<u32>(used);
        made += load<u32>(produced);
    }
    lzmaFree(load<usize>(stream));

    let maxRc = lzmaDecompressNew(limited);
    if (maxRc == 0) {
        maxRc = lzmaSetMemlimit(load<usize>(limited), 65536);
    }
    if (maxRc == 0) {
        maxRc = lzmaStep(load<usize>(limited), refHello, 72, used, out, 64, produced, LZMA_FINISH);
    }
    lzmaFree(load<usize>(limited));

    std.println(
        "liblzma_as: hello " +
            helloRc.toString() +
            " " +
            load<u32>(hn).toString() +
            " two " +
            twoRc.toString() +
            " " +
            load<u32>(tn).toString() +
            " round " +
            compressRc.toString() +
            " " +
            decompressRc.toString() +
            " " +
            load<u32>(n).toString() +
            " " +
            same.toString() +
            " corrupt " +
            corruptRc.toString() +
            " truncated " +
            truncatedRc.toString() +
            " stream " +
            stepRc.toString() +
            " " +
            made.toString() +
            " max " +
            maxRc.toString(),
    );
    return 0;
}

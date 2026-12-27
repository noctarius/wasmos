// libbz2_as - an AssemblyScript main module that compresses with libbz2.wlp
// through the SDK's binding (wasmos/libbz2.h;
// docs/architecture/41-dynamic-libraries.md, "Consumers in Other
// Languages"). It is a fixed-layout main module: the libraries are placed in
// its library region.
//
// It prints "libbz2_as: hello <rc> <n> two <rc> <n> round <rc> <rc> <n>
// <same> corrupt <rc> truncated <rc> stream <rc> <n> max <rc>": the bzip2
// CLI's stream of "hello hello hello hello hello" decompressed (0, 29), two
// copies of it back to back (0, 58), 448 bytes of "wasmos " compressed at
// level 1 and decompressed (both 0, the length, and 1 when the bytes came
// back), the stream with a byte of its CRC flipped (DATA) and without its
// last byte (TRUNCATED), the stream decompressed by a small-memory stream one
// byte at a time (WASMOS_BZ2_END, 29), and a stream capped at level-1 blocks
// refusing its level-9 header (TOO_LARGE).

import {std} from "./wasmos";
import {
    BZ2_FINISH,
    BZ2_LEVEL_MIN,
    BZ2_RUN,
    BZ2_SMALL,
    bz2Compress,
    bz2Decompress,
    bz2DecompressNew,
    bz2Free,
    bz2SetBlockMax,
    bz2Step,
} from "./libbz2";

// Static buffers in this module's data, so their addresses are fixed.
const refHello = memory.data<u8>([
    0x42, 0x5a, 0x68, 0x39, 0x31, 0x41, 0x59, 0x26, 0x53, 0x59, 0x89, 0xe4, 0xcb, 0x41, 0x00, 0x00,
    0x04, 0x91, 0x00, 0x40, 0x00, 0x02, 0x44, 0xa0, 0x00, 0x30, 0xcd, 0x00, 0x54, 0x86, 0x94, 0xe8,
    0xcd, 0x3a, 0x2a, 0x3c, 0x5d, 0xc9, 0x14, 0xe1, 0x42, 0x42, 0x27, 0x93, 0x2d, 0x04,
]);
const two = memory.data(92);
const bad = memory.data(46);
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
const capped = memory.data(4);

export function main(args: Array<string>): i32 {
    const helloRc = bz2Decompress(refHello, 46, out, 64, hn);
    memory.copy(two, refHello, 46);
    memory.copy(two + 46, refHello, 46);
    const twoRc = bz2Decompress(two, 92, out, 64, tn);

    const word = "wasmos ";
    for (let i: u32 = 0; i < 448; i++) {
        store<u8>(data + i, <u8>word.charCodeAt(i % 7));
    }
    const compressRc = bz2Compress(BZ2_LEVEL_MIN, data, 448, packed, 1100, zlen);
    const decompressRc = bz2Decompress(packed, load<u32>(zlen), back, 448, n);
    const same = memory.compare(back, data, 448) == 0 ? 1 : 0;

    memory.copy(bad, refHello, 46);
    store<u8>(bad + 44, load<u8>(bad + 44) ^ 1);
    const corruptRc = bz2Decompress(bad, 46, out, 64, ignored);
    const truncatedRc = bz2Decompress(refHello, 45, out, 64, ignored);

    let stepRc = bz2DecompressNew(BZ2_SMALL, stream);
    let fed: u32 = 0;
    let made: u32 = 0;
    while (stepRc == 0 && fed < 46) {
        const mode = fed + 1 == 46 ? BZ2_FINISH : BZ2_RUN;
        stepRc = bz2Step(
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
    bz2Free(load<usize>(stream));

    let maxRc = bz2DecompressNew(0, capped);
    if (maxRc == 0) {
        maxRc = bz2SetBlockMax(load<usize>(capped), <u32>BZ2_LEVEL_MIN);
    }
    if (maxRc == 0) {
        maxRc = bz2Step(load<usize>(capped), refHello, 46, used, out, 64, produced, BZ2_FINISH);
    }
    bz2Free(load<usize>(capped));

    std.println(
        "libbz2_as: hello " +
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

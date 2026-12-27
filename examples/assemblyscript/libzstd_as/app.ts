// libzstd_as - an AssemblyScript main module that compresses with
// libzstd.wlp through the SDK's binding (wasmos/libzstd.h;
// docs/architecture/41-dynamic-libraries.md, "Consumers in Other
// Languages"). It is a fixed-layout main module: the libraries are placed in
// its library region.
//
// It prints "libzstd_as: size <n> hello <rc> <n> round <rc> <rc> <n> <same>
// corrupt <rc> truncated <rc> stream <rc> <n>": the content size CPython's
// compression.zstd recorded for "hello hello hello hello hello" (29), the
// zstd CLI's streamed frame of it decompressed (0, 29), 448 bytes of "wasmos "
// compressed at level 19 and decompressed (both 0, the length, and 1 when the
// bytes came back), the CLI frame with its checksum's last byte flipped
// (DATA) and without its last byte (TRUNCATED), and CPython's frame
// decompressed through a stream one byte at a time (WASMOS_ZSTD_END, 29),
// its window capped at 1 KiB, which that frame fits.

import {std} from "./wasmos";
import {
    ZSTD_FINISH,
    ZSTD_RUN,
    ZSTD_WINDOW_LOG_MIN,
    zstdCompress,
    zstdContentSize,
    zstdDecompress,
    zstdDecompressNew,
    zstdFree,
    zstdSetWindowMax,
    zstdStep,
} from "./libzstd";

// Static buffers in this module's data, so their addresses are fixed.
const refSized = memory.data<u8>([
    0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x1d, 0x65, 0x00, 0x00, 0x30, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20,
    0x01, 0x00, 0xa9, 0x4b, 0x11,
]);
const refStreamed = memory.data<u8>([
    0x28, 0xb5, 0x2f, 0xfd, 0x04, 0x58, 0x65, 0x00, 0x00, 0x30, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20,
    0x01, 0x00, 0xa9, 0x4b, 0x11, 0x87, 0x4e, 0x20, 0x0a,
]);
const bad = memory.data(25);
const data = memory.data(448);
const packed = memory.data(640);
const back = memory.data(448);
const out = memory.data(64);
const streamed = memory.data(64);
// The u64 content size, u32 results and the stream handle.
const size = memory.data(8, 8);
const zlen = memory.data(4);
const n = memory.data(4);
const hn = memory.data(4);
const ignored = memory.data(4);
const used = memory.data(4);
const produced = memory.data(4);
const stream = memory.data(4);

export function main(args: Array<string>): i32 {
    zstdContentSize(refSized, 21, size);
    const helloRc = zstdDecompress(refStreamed, 25, out, 64, hn);

    const word = "wasmos ";
    for (let i: u32 = 0; i < 448; i++) {
        store<u8>(data + i, <u8>word.charCodeAt(i % 7));
    }
    const compressRc = zstdCompress(19, data, 448, packed, 640, zlen);
    const decompressRc = zstdDecompress(packed, load<u32>(zlen), back, 448, n);
    const same = memory.compare(back, data, 448) == 0 ? 1 : 0;

    memory.copy(bad, refStreamed, 25);
    store<u8>(bad + 24, load<u8>(bad + 24) ^ 1);
    const corruptRc = zstdDecompress(bad, 25, out, 64, ignored);
    const truncatedRc = zstdDecompress(refStreamed, 24, out, 64, ignored);

    let stepRc = zstdDecompressNew(stream);
    if (stepRc == 0) {
        stepRc = zstdSetWindowMax(load<usize>(stream), ZSTD_WINDOW_LOG_MIN);
    }
    let fed: u32 = 0;
    let made: u32 = 0;
    while (stepRc == 0 && fed < 21) {
        const mode = fed + 1 == 21 ? ZSTD_FINISH : ZSTD_RUN;
        stepRc = zstdStep(
            load<usize>(stream),
            refSized + fed,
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
    zstdFree(load<usize>(stream));

    std.println(
        "libzstd_as: size " +
            load<u64>(size).toString() +
            " hello " +
            helloRc.toString() +
            " " +
            load<u32>(hn).toString() +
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
            made.toString(),
    );
    return 0;
}

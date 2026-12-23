// dylink_as - an AssemblyScript main module that takes the service runtime
// from libsys.wlp and the C library from libc.wlp (docs/architecture/
// 41-dynamic-libraries.md, "Consumers in Other Languages"). It is a
// fixed-layout main module: the libraries are placed in its library region,
// below its data.
//
// The runtime in libsys.wlp resumes a task and dispatches a continuation whose
// functions are in this module, through the link set's table. libc.wlp
// allocates through the AssemblyScript runtime's allocator, which this module
// exports: a string libc copies (strdup) lies below a block the runtime
// allocates after it, and survives that block's growing the memory.
//
// The runtime's heap also skips the pages the kernel commits for a
// transfer-buffer mapping (xfer_buffer_map): the blocks it allocates after the
// mapping, until one lies above it, never overlap it, and the mapped bytes stay
// as written ("map ok"). Regression: #686.
//
// It takes CBOR and vector images from libcbor.wlp and libvg.wlp as well,
// through the SDK's bindings: a map written with libcbor's writer reads back
// by key, and an 8x4 SVG rectangle measures 8 x 4 and rasterizes opaque red.

import {std} from "./wasmos";
import {
    cborReaderEnter,
    cborReaderFind,
    cborReaderFree,
    cborReaderGetText,
    cborReaderGetUint,
    cborReaderLeave,
    cborReaderNew,
    cborWriterBeginMap,
    cborWriterData,
    cborWriterEnd,
    cborWriterFree,
    cborWriterNew,
    cborWriterPutText,
    cborWriterPutUint,
} from "./libcbor";
import {vgFree, vgParseSvg, vgRasterize, vgSize} from "./libvg";

// libsys.wlp's coroutine runtime (src/libsys/wasm/include/wasmos/coroutine_wasm.h).
@external("env", "wasmos_wasm_runtime_init")
declare function runtimeInit(runtime: usize): void;


@external("env", "wasmos_async_start")
declare function asyncStart(runtime: usize, coroutine: usize, resume: u32, user: usize): usize;


@external("env", "wasmos_future_then")
declare function futureThen(
    runtime: usize,
    future: usize,
    continuation: usize,
    success: u32,
    failure: u32,
    user: usize,
): usize;


@external("env", "wasmos_wasm_coroutine_run")
declare function coroutineRun(runtime: usize): i32;


@external("env", "wasmos_future_poll")
declare function futurePoll(future: usize, outStatus: usize, outValue: usize): bool;

// libc.wlp.
@external("env", "strdup")
declare function strdup(s: usize): usize;


@external("wasmos", "xfer_buffer_acquire")
declare function xferBufferAcquire(minimumSize: i32): i32;


@external("wasmos", "xfer_buffer_map")
declare function xferBufferMap(bufferId: i32): i32;


@external("wasmos", "xfer_buffer_release")
declare function xferBufferRelease(bufferId: i32): i32;

// The C records, sized as coroutine_wasm.h lays them out for wasm32.
const runtime = memory.data(24, 8);
const task = memory.data(56, 8);
const then = memory.data(60, 8);
const steps = memory.data(4, 4);
const status = memory.data(4, 4);
const result = memory.data(4, 4);
const original = memory.data<u8>([0x77, 0x61, 0x73, 0x6d, 0x6f, 0x73, 0x21, 0]);

// More than the memory asc gives the module, so the runtime grows it.
const blockSize: usize = 1 << 20;

// wasmos_wasm_task_resume_fn: yields twice, then completes with 7.
function countToThree(user: usize, out: usize): i32 {
    const n = load<u32>(user) + 1;
    store<u32>(user, n);
    if (n < 3) {
        return 1;
    }
    store<u32>(out, 7);
    return 0;
}

// wasmos_future_success_fn_t.
function timesSix(user: usize, value: usize, out: usize): i32 {
    store<u32>(out, <u32>value * 6);
    return 0;
}

function libcAllocatesFromRuntime(): bool {
    const copied = strdup(original);
    if (copied == 0) {
        return false;
    }
    const block = heap.alloc(blockSize);
    memory.fill(block, 0xa5, blockSize);
    if (copied >= block) {
        return false;
    }
    for (let i: usize = 0; i < 8; i++) {
        if (load<u8>(copied + i) != load<u8>(original + i)) {
            return false;
        }
    }
    return true;
}

// The mapped buffer's size, and the size of the blocks allocated after it.
const mapSize: usize = 64 << 10;
const mapBlock: usize = 64 << 10;
const mapBlocks = 256;

function runtimeSkipsMapping(): bool {
    const buffer = xferBufferAcquire(<i32>mapSize);
    if (buffer < 0) {
        return false;
    }
    const offset = xferBufferMap(buffer);
    if (offset < 0) {
        xferBufferRelease(buffer);
        return false;
    }
    const start = <usize>offset;
    const end = start + mapSize;
    for (let i: usize = 0; i < mapSize; i++) {
        store<u8>(start + i, <u8>(i * 7));
    }
    let above = false;
    let clean = true;
    for (let n = 0; n < mapBlocks && !above && clean; n++) {
        const block = heap.alloc(mapBlock);
        if (block < end && block + mapBlock > start) {
            clean = false;
            break;
        }
        memory.fill(block, 0x5a, mapBlock);
        above = block >= end;
    }
    for (let i: usize = 0; i < mapSize && clean; i++) {
        if (load<u8>(start + i) != <u8>(i * 7)) {
            clean = false;
        }
    }
    xferBufferRelease(buffer);
    return clean && above;
}

// The C values the libraries read and write, laid out for wasm32.
const keyN = memory.data<u8>([0x6e]);
const keyS = memory.data<u8>([0x73]);
const valueHi = memory.data<u8>([0x68, 0x69]);
const handle = memory.data(4, 4);
const handle2 = memory.data(4, 4);
const dataPtr = memory.data(4, 4);
const length = memory.data(4, 4);
const number = memory.data(8, 8);
const text = memory.data(8, 4);
const size = memory.data(8, 4);
const rgba = memory.data(8 * 4 * 4, 4);

// Writes {"n": 42, "s": "hi"} and reads both values back by key into `number`
// and `text` (its length in `length`); returns the first failing call's code.
function cborRoundTrip(): i32 {
    let rc = cborWriterNew(handle);
    const writer = load<usize>(handle);
    if (rc == 0) rc = cborWriterBeginMap(writer, 2);
    if (rc == 0) rc = cborWriterPutText(writer, keyN, 1);
    if (rc == 0) rc = cborWriterPutUint(writer, 42);
    if (rc == 0) rc = cborWriterPutText(writer, keyS, 1);
    if (rc == 0) rc = cborWriterPutText(writer, valueHi, 2);
    if (rc == 0) rc = cborWriterEnd(writer);
    if (rc == 0) rc = cborWriterData(writer, dataPtr, length);
    if (rc == 0) rc = cborReaderNew(load<usize>(dataPtr), load<u32>(length), handle2);
    const reader = rc == 0 ? load<usize>(handle2) : 0;
    if (rc == 0) rc = cborReaderEnter(reader);
    if (rc == 0) rc = cborReaderFind(reader, keyS, 1);
    if (rc == 0) rc = cborReaderGetText(reader, text, 8, length);
    if (rc == 0) rc = cborReaderFind(reader, keyN, 1);
    if (rc == 0) rc = cborReaderGetUint(reader, number);
    if (rc == 0) rc = cborReaderLeave(reader);
    cborReaderFree(reader);
    cborWriterFree(writer);
    return rc;
}

// Parses an 8 x 4 opaque red SVG rectangle into `size` (two f32) and
// rasterizes it at 8 x 4 into `rgba`; returns the first failing call's code.
function vgRectangle(): i32 {
    const svg = String.UTF8.encode(
        "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='4'>" +
            "<rect width='8' height='4' fill='#ff0000'/></svg>",
    );
    let rc = vgParseSvg(changetype<usize>(svg), <u32>svg.byteLength, handle);
    const image = rc == 0 ? load<usize>(handle) : 0;
    if (rc == 0) rc = vgSize(image, size, size + 4);
    if (rc == 0) rc = vgRasterize(image, 8, 4, rgba, 8 * 4);
    vgFree(image);
    return rc;
}

export function main(args: Array<string>): i32 {
    runtimeInit(runtime);
    const done = asyncStart(runtime, task, countToThree.index, steps);
    if (done == 0) {
        return 1;
    }
    const product = futureThen(runtime, done, then, timesSix.index, 0, 0);
    if (product == 0) {
        return 1;
    }
    coroutineRun(runtime);
    if (!futurePoll(product, status, result)) {
        std.println("dylink_as: not settled");
        return 1;
    }
    const heapState = libcAllocatesFromRuntime() ? "ok" : "clobbered";
    std.println(
        "dylink_as: " +
            load<u32>(steps).toString() +
            " " +
            load<u32>(result).toString() +
            " heap " +
            heapState +
            " map " +
            (runtimeSkipsMapping() ? "ok" : "clobbered"),
    );
    const cborRc = cborRoundTrip();
    const textLen = cborRc == 0 ? <i32>load<u32>(length) : 0;
    const vgRc = vgRectangle();
    const px: usize = (8 + 2) * 4;
    std.println(
        "dylink_as: cbor " +
            cborRc.toString() +
            " " +
            load<u64>(number).toString() +
            " " +
            String.UTF8.decodeUnsafe(text, textLen) +
            " vg " +
            vgRc.toString() +
            " " +
            (<i32>load<f32>(size)).toString() +
            " " +
            (<i32>load<f32>(size + 4)).toString() +
            " " +
            load<u8>(rgba + px).toString() +
            " " +
            load<u8>(rgba + px + 3).toString(),
    );
    return 0;
}

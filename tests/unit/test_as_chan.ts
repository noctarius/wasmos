/* test_as_chan.ts - the AssemblyScript port of the completion-channel client
 * records (src/libc/assemblyscript/chan.ts) against wasmos/chan.h: each record
 * is the C size, and each field lies at the C offset, read back byte by byte
 * as the C side would read it. */

import {
    CHAN_COMPLETION_BYTES,
    CHAN_OPEN_BYTES,
    CHAN_REQUEST_BYTES,
    ChanCompletion,
    ChanOpen,
    ChanRequest,
} from "./chan";
import {runShuffled, TestCase} from "./shuffle";

const g_mem: StaticArray<u8> = new StaticArray<u8>(128);

function base(): usize {
    memory.fill(changetype<usize>(g_mem), 0, 128);
    return changetype<usize>(g_mem);
}

function testSizes(): i32 {
    if (offsetof<ChanRequest>() != CHAN_REQUEST_BYTES) return 101;
    if (offsetof<ChanCompletion>() != CHAN_COMPLETION_BYTES) return 102;
    if (offsetof<ChanOpen>() != CHAN_OPEN_BYTES) return 103;
    return 0;
}

function testRequestOffsets(): i32 {
    const p = base();
    const r = changetype<ChanRequest>(p);
    r.token = 0x11;
    r.length = 0x33;
    r.resultMax = 0x55;
    r.resultOffset = 0x77;
    if (load<u32>(p, 0) != 0x11) return 201;
    if (load<u32>(p, 8) != 0x33) return 202;
    if (load<u32>(p, 16) != 0x55) return 203;
    if (load<u32>(p, 24) != 0x77) return 204;
    return 0;
}

function testCompletionOffsets(): i32 {
    const p = base();
    store<u32>(p, 9, 4);
    store<i32>(p, -5, 8);
    store<u32>(p, 0xabc, 12);
    store<u32>(p, 0xdef, 28);
    const c = changetype<ChanCompletion>(p);
    if (c.opcode != 9) return 301;
    if (c.status != -5) return 302;
    if (c.resultLength != 0xabc) return 303;
    if (c.reply3 != 0xdef) return 304;
    return 0;
}

function testOpenOffsets(): i32 {
    const p = base();
    const d = changetype<ChanOpen>(p);
    d.version = 1;
    d.bytes = 80;
    d.clientDoorbell = 0x44;
    store<i32>(p, -7, 48);
    store<u32>(p, 0x99, 52);
    store<u32>(p, 0x10, 76);
    if (load<u16>(p, 4) != 1) return 401;
    if (load<u16>(p, 6) != 80) return 402;
    if (load<u32>(p, 44) != 0x44) return 403;
    if (d.status != -7) return 404;
    if (d.serviceDoorbell != 0x99) return 405;
    if (d.limitChannels != 0x10) return 406;
    return 0;
}

/** 0 if every case passed, else the failing case's marker. */
export function runTests(): i32 {
    const cases: StaticArray<TestCase> = [
        testSizes,
        testRequestOffsets,
        testCompletionOffsets,
        testOpenOffsets,
    ];
    return runShuffled(cases);
}

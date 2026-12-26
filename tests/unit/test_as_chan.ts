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
    FS_FD_REQ_BYTES,
    FS_PATH_REQ_BYTES,
    FS_READDIR_REQ_BYTES,
    FS_WRITE_REQ_BYTES,
    FsFdReq,
    FsPathReq,
    FsReaddirReq,
    FsWriteReq,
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

function testFsRequests(): i32 {
    if (offsetof<FsPathReq>() != FS_PATH_REQ_BYTES || FS_PATH_REQ_BYTES != 16) return 501;
    if (offsetof<FsFdReq>() != FS_FD_REQ_BYTES || FS_FD_REQ_BYTES != 16) return 502;
    if (offsetof<FsWriteReq>() != FS_WRITE_REQ_BYTES || FS_WRITE_REQ_BYTES != 16) return 503;
    if (offsetof<FsReaddirReq>() != FS_READDIR_REQ_BYTES || FS_READDIR_REQ_BYTES != 8) return 504;
    const p = base();
    const r = changetype<FsPathReq>(p);
    r.pathLen = 5;
    r.secondLen = 7;
    r.openerContext = 9;
    if (load<u32>(p, 0) != 5 || load<u32>(p, 8) != 7 || load<u32>(p, 12) != 9) return 505;
    const f = changetype<FsFdReq>(p);
    f.arg2 = 0x22;
    if (load<u32>(p, 8) != 0x22) return 506;
    const w = changetype<FsWriteReq>(p);
    w.dataBufferId = 0x31;
    w.dataOffset = 0x41;
    if (load<u32>(p, 8) != 0x31 || load<u32>(p, 12) != 0x41) return 507;
    const d = changetype<FsReaddirReq>(p);
    d.pathLen = 0x51;
    if (load<u32>(p, 4) != 0x51) return 508;
    return 0;
}

/** 0 if every case passed, else the failing case's marker. */
export function runTests(): i32 {
    const cases: StaticArray<TestCase> = [
        testSizes,
        testRequestOffsets,
        testFsRequests,
        testCompletionOffsets,
        testOpenOffsets,
    ];
    return runShuffled(cases);
}

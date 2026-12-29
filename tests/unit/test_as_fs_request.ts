/* test_as_fs_request.ts — the filesystem client of the AssemblyScript binding
 * (src/libc/assemblyscript/wasmos.ts) and the channel client under it
 * (chan.ts; the client rules of docs/architecture/33-completion-ports.md),
 * against the fake kernel and the fake fs-manager serving the
 * completion-channel protocol in tests/unit/as/run_as_test.mjs. Every case
 * meets a fresh fs-manager endpoint (harness fsEp), so the client opens a
 * channel to it at its first call; no call sends fs-manager a plain IPC
 * request.
 *
 * Regression: #653 -- every reply other than a success collapsed to null /
 * false with its packed code dropped, so a caller could not tell NOT_FOUND
 * from NOT_DIR or a protocol fault. The AS calls keep their null / false
 * results; fsLastError() names the code of the last failure, and every code
 * is final: WASMOS_ERR_FS_BUSY ends the call without a retry.
 *
 * Regression: #673 -- File.write and File.seek answered every failure with a
 * bare -1, which decodes as WASMOS_INVAL. Each returns the code of the call
 * or completion that failed.
 *
 * Regression: #673 -- a call waited in a blocking receive rather than on an
 * event loop, and an fs-manager that ended while the request was outstanding
 * was not noticed. A call parks on its loop's select set, and fs-manager's
 * hangup ends the request with WASMOS_PEER_GONE -- after the completions it
 * published before it ended.
 */

import {File, fs, fsLastError, ipc, Mutex} from "./wasmos";
import {
    WASMOS_DENIED,
    WASMOS_ERR_CHAN_CLOSED,
    WASMOS_ERR_CHAN_PROTOCOL,
    WASMOS_ERR_CHAN_WRONG_PROTOCOL,
    WASMOS_ERR_FS_BACKEND_IPC,
    WASMOS_ERR_FS_BAD_ARGS,
    WASMOS_ERR_FS_BUFFER,
    WASMOS_ERR_FS_BUSY,
    WASMOS_ERR_FS_NOT_FOUND,
    WASMOS_ERR_FS_PATH_TOO_LONG,
    WASMOS_ERR_FS_SPAN_TOO_SMALL,
    WASMOS_ERR_XFER_BUFFER_NO_BACKING,
    WASMOS_ERR_XFER_BUFFER_RANGE,
    WASMOS_NOENT,
    WASMOS_PEER_GONE,
    WASMOS_TIMEOUT,
} from "./wasmos_status";
import {
    CHAN_CLOSED,
    CHAN_CLOSING,
    CHAN_NO_RING,
    CHAN_OPEN,
    CHAN_OPENING,
    CHAN_PROTOCOL_FS,
    ChanOp,
    ChanOpCallback,
    ChanParams,
    ChanStatusCallback,
    Channel,
} from "./chan";
import {EventLoop} from "./eventloop";
import {runShuffled, TestCase} from "./shuffle";


@external("harness", "reset") declare function reset(): i32;


@external("harness", "fsEp") declare function fsEp(): i32;


@external("harness", "fsRestart") declare function fsRestart(): i32;


@external("harness", "fsDead") declare function fsDead(endpoint: i32): i32;


@external("harness", "fsMode") declare function fsMode(mode: i32): i32;


@external("harness", "fsStatus") declare function fsStatus(status: i32): i32;


@external("harness", "fsOpenRefuse") declare function fsOpenRefuse(status: i32): i32;


@external("harness", "fsReplyArg0") declare function fsReplyArg0(value: i32): i32;


@external("harness", "fsFile") declare function fsFile(size: i32): i32;


@external("harness", "fsFileByte") declare function fsFileByte(i: i32): i32;


@external("harness", "fsDirEntry") declare function fsDirEntry(len: i32): i32;


@external("harness", "fsLinkTargetLen") declare function fsLinkTargetLen(len: i32): i32;


@external("harness", "fsOffers") declare function fsOffers(endpoint: i32): i32;


@external("harness", "fsSubmissions") declare function fsSubmissions(): i32;


@external("harness", "fsCloses") declare function fsCloses(): i32;


@external("harness", "fsCloseAcks") declare function fsCloseAcks(): i32;


@external("harness", "fsPlainSends") declare function fsPlainSends(): i32;


@external("harness", "fsWritten") declare function fsWritten(): i32;


@external("harness", "fsWrittenByte") declare function fsWrittenByte(i: i32): i32;


@external("harness", "fsLast") declare function fsLast(field: i32): i32;


@external("harness", "failAcquireAtLeast")
declare function failAcquireAtLeast(size: i32, rc: i32): i32;


@external("harness", "failXferWrite") declare function failXferWrite(rc: i32): i32;


@external("harness", "yields") declare function yields(): i32;


@external("harness", "peerAwaitRc") declare function peerAwaitRc(rc: i32): i32;


@external("harness", "blockingRecvs") declare function blockingRecvs(): i32;


@external("harness", "waitCount") declare function waitCount(): i32;


@external("harness", "plant")
declare function plant(
    endpoint: i32,
    type: i32,
    requestId: i32,
    source: i32,
    a0: i32,
    a1: i32,
    a2: i32,
    a3: i32,
): i32;


@external("harness", "recvCount") declare function recvCount(): i32;


@external("harness", "lastTimeoutMs") declare function lastTimeoutMs(): i32;


@external("harness", "fsNoCloseAck") declare function fsNoCloseAck(): i32;
// Transfer buffers alive in the fake kernel.
@external("harness", "buffersAlive") declare function buffersAlive(): i32;


@external("harness", "dmaMapLent") declare function dmaMapLent(on: i32): i32;


@external("harness", "releasedMapped") declare function releasedMapped(): i32;


@external("harness", "fsTargetRefusals") declare function fsTargetRefusals(): i32;


@external("harness", "mutexScript") declare function mutexScript(busy: i32, rc: i32): i32;

/* The fake's answers (FS_MODE_* in run_as_test.mjs). */
const FS_MODE_ON_WAIT = 1;
const FS_MODE_ENDS = 2;
const FS_MODE_ANSWER_THEN_ENDS = 3;
const FS_MODE_HOLD = 5;
const FS_MODE_BOGUS_TOKEN = 6;

/* fsLast fields. */
const LAST_OPCODE = 0;
const LAST_TARGET = 1;
const LAST_RESULT_MAX = 2;
const LAST_EP = 3;
const LAST_WRITE_LENGTH = 4;
const LAST_WRITE_BUFFER = 5;
const LAST_FLAGS = 6;
const LAST_PATH_LEN = 7;
const LAST_SECOND_LEN = 8;

const CHAN_RESULT_INLINE = 0;
const CHAN_RESULT_SLICE = 1;
const CHAN_RESULT_ATTACHED = 2;
const FS_IPC_READ_REQ = 0x401;
const FS_IPC_READLINK_REQ = 0x417;
/* libc's fs layer bounds (WASMOS_SYS_FS_*). */
const FS_WRITE_INLINE_MAX = 4048;
const FS_IO_MIN = 65536;
const FS_SLICE_MAX = 4096;

/** A completion carrying a code fails the call with it, after one request on
 * a channel opened once, and never a plain-IPC send. */
function testAnErrorReplyNamesItsCode(): i32 {
    reset();
    fsStatus(WASMOS_ERR_FS_NOT_FOUND);
    if (new File(3).close()) return 101;
    if (fsLastError() != WASMOS_ERR_FS_NOT_FOUND) return 102;
    if (fsSubmissions() != 1) return 103;
    if (fsOffers(fsEp()) != 1 || fsPlainSends() != 0) return 104;
    return 0;
}

/** BUSY is final: one request, no yield, and the call fails with it. */
function testBusyIsFinal(): i32 {
    reset();
    fsStatus(WASMOS_ERR_FS_BUSY);
    if (new File(3).close()) return 1401;
    if (fsLastError() != WASMOS_ERR_FS_BUSY) return 1402;
    if (fsSubmissions() != 1) return 1403;
    if (yields() != 0) return 1404;
    return 0;
}

/** Each call's outcome replaces the last: a success is 0, a failure its code. */
function testEachCallReplacesTheLastOutcome(): i32 {
    reset();
    fsStatus(WASMOS_ERR_FS_NOT_FOUND);
    if (new File(3).close()) return 501;
    fsMode(0);
    if (!new File(3).close() || fsLastError() != 0) return 502;
    fsStatus(WASMOS_ERR_FS_BUSY);
    if (new File(3).close() || fsLastError() != WASMOS_ERR_FS_BUSY) return 503;
    return 0;
}

/** ipc.recv and ipc.tryRecv place every word of wasmos_ipc_message_t in the
 * Reply field of the same name, in one host call each; an empty queue is null
 * with recvError() 0 for tryRecv and the refusal's code for recv. */
function testIpcReceiveTakesAWholeMessage(): i32 {
    reset();
    const ep = 40;
    plant(ep, 0x300, 7, 20, 51, 52, 53, 54);
    const got = ipc.recv(ep);
    if (got === null) return 601;
    if (got.type != 0x300 || got.requestId != 7 || got.source != 20 || got.destination != ep)
        return 602;
    if (got.arg0 != 51 || got.arg1 != 52 || got.arg2 != 53 || got.arg3 != 54) return 603;
    if (recvCount() != 1) return 604;

    plant(ep, 0x301, 8, 21, 61, 62, 63, 64);
    const next = ipc.tryRecv(ep);
    if (next === null || next.requestId != 8 || next.source != 21 || next.arg3 != 64) return 605;
    if (ipc.tryRecv(ep) !== null || ipc.recvError() != 0) return 606;
    /* The fake refuses a blocking receive on an empty queue with WASMOS_NOENT. */
    if (ipc.recv(ep) !== null || ipc.recvError() != -4) return 607;
    if (recvCount() != 4) return 608;
    return 0;
}

/** A seek that fails returns the code it failed with, and one that succeeds
 * the offset the filesystem reports. */
function testSeekReturnsTheCodeItFailedWith(): i32 {
    reset();
    fsReplyArg0(42);
    if (new File(3).seek(42, 0) != 42) return 701;

    fsStatus(WASMOS_ERR_FS_NOT_FOUND);
    if (new File(3).seek(0, 0) != WASMOS_ERR_FS_NOT_FOUND) return 702;

    reset();
    fsDead(fsEp());
    if (new File(3).seek(0, 0) != WASMOS_PEER_GONE) return 703;
    return 0;
}

/** A write that moved nothing returns the code that stopped it; one that
 * moved bytes returns how many, going on after a short count. */
function testWriteReturnsTheCodeItFailedWith(): i32 {
    const small = new Uint8Array(4);

    // Up to FS_WRITE_INLINE_MAX bytes ride in the request.
    reset();
    if (new File(3).write(small) != 4) return 801;
    if (fsLast(LAST_WRITE_BUFFER) != 0 || fsLast(LAST_WRITE_LENGTH) != 4) return 802;

    // More goes through the write buffer, attached READ.
    reset();
    const big = new Uint8Array(10000);
    for (let i = 0; i < big.length; ++i) big[i] = <u8>(i * 13);
    if (new File(3).write(big) != 10000) return 803;
    if (fsLast(LAST_WRITE_BUFFER) == 0 || fsSubmissions() != 1) return 804;
    if (fsWritten() != 10000 || fsWrittenByte(9999) != ((9999 * 13) & 0xff)) return 805;

    // Without a write buffer each request carries FS_WRITE_INLINE_MAX bytes,
    // and the short counts are followed up.
    reset();
    failAcquireAtLeast(FS_IO_MIN, WASMOS_ERR_XFER_BUFFER_NO_BACKING);
    if (new File(3).write(big) != 10000) return 806;
    if (fsSubmissions() != 3 || fsLast(LAST_WRITE_BUFFER) != 0) return 807;
    if (
        fsWritten() != 10000 ||
        fsWrittenByte(FS_WRITE_INLINE_MAX) != ((FS_WRITE_INLINE_MAX * 13) & 0xff)
    )
        return 808;

    // A failed copy into the write buffer.
    reset();
    failXferWrite(WASMOS_ERR_XFER_BUFFER_RANGE);
    if (new File(3).write(big) != WASMOS_ERR_FS_BUFFER) return 809;
    if (fsSubmissions() != 0) return 810;

    // The filesystem's code.
    reset();
    fsStatus(WASMOS_ERR_FS_NOT_FOUND);
    if (new File(3).write(small) != WASMOS_ERR_FS_NOT_FOUND) return 811;

    // A count above what the request carried.
    reset();
    fsReplyArg0(5);
    if (new File(3).write(small) != WASMOS_ERR_FS_BACKEND_IPC) return 812;
    if (fsLastError() != WASMOS_ERR_FS_BACKEND_IPC) return 813;

    // A request that accepted nothing ends the loop.
    reset();
    fsReplyArg0(0);
    if (new File(3).write(small) != 0 || fsSubmissions() != 1) return 814;
    return 0;
}

/** Mutex.lock yields while another thread owns the mutex and returns what the
 * attempt that ended the wait returned: 0 once held, or the refusal's code. */
function testMutexLockReturnsTheAttemptThatEndedTheWait(): i32 {
    const mutex = changetype<Mutex>(memory.data(8));
    reset();
    mutexScript(2, 0);
    if (mutex.lock() != 0) return 901;
    if (yields() != 2) return 902;

    reset();
    mutexScript(1, WASMOS_DENIED);
    if (mutex.lock() != WASMOS_DENIED) return 903;
    if (yields() != 1) return 904;
    return 0;
}

/** fs-manager ends while a close is outstanding: the call fails with
 * WASMOS_PEER_GONE instead of waiting for an answer that cannot come. */
function testAServerThatEndsRejectsTheRequest(): i32 {
    reset();
    fsMode(FS_MODE_ENDS);
    if (new File(3).close()) return 1001;
    if (fsLastError() != WASMOS_PEER_GONE) return 1002;
    if (fsSubmissions() != 1) return 1003;
    return 0;
}

/** An fs-manager that has already ended is reported before anything is
 * offered or submitted. */
function testAServerAlreadyGoneIsPeerGone(): i32 {
    reset();
    peerAwaitRc(WASMOS_NOENT);
    if (new File(3).close()) return 1101;
    if (fsLastError() != WASMOS_PEER_GONE) return 1102;
    if (fsSubmissions() != 0 || fsOffers(fsEp()) != 0) return 1103;
    return 0;
}

/** The answer that comes while the caller waits settles the call, and the
 * caller waits by parking on its loop's select set, never in a blocking
 * receive. */
function testTheCallWaitsOnItsLoop(): i32 {
    reset();
    fsMode(FS_MODE_ON_WAIT);
    if (!new File(3).close()) return 1201;
    if (blockingRecvs() != 0) return 1202;
    if (waitCount() < 1) return 1203;
    return 0;
}

/** Regression: #817. fs-manager's endpoint is gone when the call starts: the
 * channel cannot be opened, and the call fails with WASMOS_PEER_GONE, not a
 * protocol code. */
function testAServerThatEndsBeforeTheSendIsPeerGone(): i32 {
    reset();
    fsDead(fsEp());
    if (new File(3).close()) return 1301;
    if (fsLastError() != WASMOS_PEER_GONE) return 1302;
    return 0;
}

/** Regression: #817. fs-manager restarted on a new endpoint: the next call
 * opens a channel to it and closes the one to the old endpoint, and the
 * calls after it reuse the new channel. */
function testARestartedServerGetsANewChannel(): i32 {
    reset();
    const first = fsEp();
    if (!new File(3).close()) return 1501;
    if (fsOffers(first) != 1) return 1502;
    const second = fsRestart();
    if (!new File(3).close()) return 1503;
    if (fsOffers(second) != 1 || fsLast(LAST_EP) != second) return 1504;
    if (fsCloses() != 1 || fsCloseAcks() != 1) return 1505;
    if (!new File(3).close() || fsOffers(second) != 1 || fsOffers(first) != 1) return 1506;
    if (fsSubmissions() != 3 || fsPlainSends() != 0) return 1507;
    return 0;
}

/** fs-manager refuses the channel's open: the call fails with the code it
 * wrote into the descriptor, nothing is submitted, and the next call opens
 * again. */
function testARefusedOpenFailsWithItsCode(): i32 {
    reset();
    fsOpenRefuse(WASMOS_ERR_CHAN_WRONG_PROTOCOL);
    if (new File(3).close()) return 1601;
    if (fsLastError() != WASMOS_ERR_CHAN_WRONG_PROTOCOL) return 1602;
    if (fsSubmissions() != 0 || fsOffers(fsEp()) != 1) return 1603;
    fsOpenRefuse(0);
    if (!new File(3).close()) return 1604;
    if (fsOffers(fsEp()) != 2 || fsSubmissions() != 1) return 1605;
    return 0;
}

/** fs-manager publishes its answer and ends before it rings: the hangup
 * delivers the published completion first, so the call succeeds; the next
 * call finds the endpoint gone (WASMOS_PEER_GONE), and the one after a
 * restart opens a new channel. */
function testAHangupDeliversPublishedCompletionsFirst(): i32 {
    reset();
    fsMode(FS_MODE_ANSWER_THEN_ENDS);
    if (!new File(3).close()) return 1701;
    if (fsLastError() != 0) return 1702;
    fsMode(0);
    if (new File(3).close() || fsLastError() != WASMOS_PEER_GONE) return 1703;
    const next = fsRestart();
    if (!new File(3).close() || fsOffers(next) != 1) return 1704;
    return 0;
}

/** A read takes the target its size calls for -- inline, a slice, the read
 * buffer -- and returns exactly the bytes read. */
function testReadTakesTheTargetItsSizeCallsFor(): i32 {
    reset();
    fsFile(5000);
    const f = new File(3);
    const a = f.read(100);
    if (a === null || a.length != 100 || fsLast(LAST_TARGET) != CHAN_RESULT_INLINE) return 1901;
    if (a[99] != <u8>fsFileByte(99)) return 1902;
    const b = f.read(1000);
    if (b === null || b.length != 1000 || fsLast(LAST_TARGET) != CHAN_RESULT_SLICE) return 1903;
    if (b[0] != <u8>fsFileByte(100) || b[999] != <u8>fsFileByte(1099)) return 1904;
    const c = f.read();
    if (c === null || c.length != 3900 || fsLast(LAST_TARGET) != CHAN_RESULT_ATTACHED) return 1905;
    if (fsLast(LAST_OPCODE) != FS_IPC_READ_REQ || fsLast(LAST_RESULT_MAX) < 3900) return 1906;
    if (c[3899] != <u8>fsFileByte(4999)) return 1907;
    const d = f.read();
    if (d === null || d.length != 0) return 1908;

    reset();
    fsFile(70000);
    const whole = fs.readFile("/f");
    if (whole === null || whole.length != 70000) return 1909;
    if (whole[69999] != <u8>fsFileByte(69999)) return 1910;

    reset();
    fsStatus(WASMOS_ERR_FS_NOT_FOUND);
    if (new File(3).read() !== null || fsLastError() != WASMOS_ERR_FS_NOT_FOUND) return 1911;
    return 0;
}

/** readDir returns whole entries only, within maxLen: the chunk whose room
 * takes not even the next entry is refused FS_SPAN_TOO_SMALL, which ends a
 * listing that holds entries and fails one that holds none. */
function testReadDirReturnsWholeEntries(): i32 {
    reset();
    fsDirEntry(10);
    fsDirEntry(10);
    fsDirEntry(10);
    const all = fs.readDir();
    if (all === null || all.length != 30) return 2001;
    const some = fs.readDir(25);
    if (some === null || some.length != 20 || fsLast(LAST_RESULT_MAX) != 5) return 2002;
    if (fs.readDir(8) !== null || fsLastError() != WASMOS_ERR_FS_SPAN_TOO_SMALL) return 2004;

    reset();
    for (let i = 0; i < 600; ++i) fsDirEntry(10);
    const big = fs.readDir(8192);
    if (big === null || big.length != 6000 || fsLast(LAST_TARGET) != CHAN_RESULT_ATTACHED)
        return 2003;
    return 0;
}

/** A path no request can carry fails before anything is sent. */
function testAnUnusablePathFailsBeforeASubmission(): i32 {
    reset();
    if (fs.stat("") !== null || fsLastError() != WASMOS_ERR_FS_BAD_ARGS) return 2101;
    if (fs.openRead("x".repeat(5000)) !== null) return 2102;
    if (fsLastError() != WASMOS_ERR_FS_PATH_TOO_LONG) return 2103;
    if (fs.symlink("", "l")) return 2104;
    if (fsSubmissions() != 0) return 2105;
    return 0;
}

/** Path requests carry their flags and strings as wasmos_fs_path_req_t. */
function testPathRequestsCarryTheirFields(): i32 {
    reset();
    fsFile(77);
    const st = fs.lstat("/a/b");
    if (st === null || st.size != 77 || st.mode != 0x8000) return 2201;
    if (fsLast(LAST_FLAGS) != 0x20000 || fsLast(LAST_PATH_LEN) != 4) return 2202;
    const f = fs.create("/new");
    if (f === null || fsLast(LAST_FLAGS) != (0x1 | 0x40 | 0x200)) return 2203;
    if (!fs.symlink("target", "lnk")) return 2204;
    if (fsLast(LAST_PATH_LEN) != 3 || fsLast(LAST_SECOND_LEN) != 6) return 2205;
    fsLinkTargetLen(300);
    const t = fs.readLink("/lnk");
    if (t === null || t.length != 300) return 2206;
    if (fsLast(LAST_OPCODE) != FS_IPC_READLINK_REQ || fsLast(LAST_RESULT_MAX) != 1024) return 2207;
    if (!fs.mkdir("/d") || !fs.rmdir("/d") || !fs.unlink("/f")) return 2208;
    if (fsOffers(fsEp()) != 1 || fsPlainSends() != 0) return 2209;
    return 0;
}

/* ---- the channel client, driven directly on a loop of its own ---- */

/* The receiver endpoint of the loops below. */
const CHAN_LOOP_ENDPOINT = 60;
/* A CLOSE request record (wasmos_fs_fd_req_t, fd 3). */
const CLOSE_RECORD: usize = memory.data(16, 4);

class Ended extends ChanOpCallback {
    calls: i32 = 0;
    status: i32 = 1;
    call(op: ChanOp): void {
        this.calls++;
        this.status = op.status;
    }
}

class StatusEnded extends ChanStatusCallback {
    calls: i32 = 0;
    status: i32 = 1;
    call(status: i32): void {
        this.calls++;
        this.status = status;
    }
}

/* A fresh loop (so a client of its own) and a channel on it, open to this
 * case's fs-manager; null when the open did not complete. */
let g_loop: EventLoop | null = null;
function openChannel(): Channel | null {
    const loop = new EventLoop();
    loop.init(CHAN_LOOP_ENDPOINT, 1);
    g_loop = loop;
    const params = new ChanParams();
    params.cqEntries = 8;
    params.inlineBytes = 64;
    params.maxRequest = 256;
    params.resultBytes = 4096;
    store<u32>(CLOSE_RECORD, 3);
    const chan = new Channel();
    if (chan.open(loop, fsEp(), CHAN_PROTOCOL_FS, params, 0, null) != 0) return null;
    for (let i = 0; i < 4 && chan.state == CHAN_OPENING; ++i) loop.poll(1);
    return chan.state == CHAN_OPEN ? chan : null;
}

/** The pre-park hook publishes a stored submission and takes no doorbell
 * (#1183): the ring the answer raised ends the park at once, and the
 * doorbell's poll after the park delivers the completion. */
function testTheParkHookFlushesAndTakesNoDoorbell(): i32 {
    reset();
    const chan = openChannel();
    if (chan === null) return 2401;
    const loop = <EventLoop>g_loop;
    const ended = new Ended();
    if (chan.submit(0x402, CLOSE_RECORD, 16, 0, 0, CHAN_NO_RING, ended) != 0) return 2402;
    if (fsSubmissions() != 0) return 2403;
    const waits = waitCount();
    loop.poll(1);
    if (fsSubmissions() != 1) return 2404;
    if (ended.calls != 1 || ended.status != 0) return 2405;
    if (waitCount() != waits) return 2406;
    return 0;
}

/** A request past its deadline ends with WASMOS_TIMEOUT, and the park waits
 * no longer than the deadline. */
function testARequestPastItsDeadlineTimesOut(): i32 {
    reset();
    const chan = openChannel();
    if (chan === null) return 2501;
    const loop = <EventLoop>g_loop;
    fsMode(FS_MODE_HOLD);
    const ended = new Ended();
    if (chan.submit(0x402, CLOSE_RECORD, 16, 0, 100, 0, ended) != 0) return 2502;
    for (let i = 0; i < 4 && ended.calls == 0; ++i) loop.poll(1);
    if (ended.calls != 1 || ended.status != WASMOS_TIMEOUT) return 2503;
    if (lastTimeoutMs() != 100) return 2504;
    if (chan.state != CHAN_OPEN) return 2505;
    return 0;
}

/** A close ends at the service's acknowledgement; a channel past it refuses
 * submissions; a close with no acknowledgement ends at its deadline. */
function testACloseEndsAtItsAcknowledgementOrDeadline(): i32 {
    reset();
    const chan = openChannel();
    if (chan === null) return 2601;
    const loop = <EventLoop>g_loop;
    const closed = new StatusEnded();
    if (chan.close(0, closed) != 0 || chan.state != CHAN_CLOSING) return 2602;
    for (let i = 0; i < 4 && chan.state != CHAN_CLOSED; ++i) loop.poll(1);
    if (chan.state != CHAN_CLOSED || closed.calls != 1 || closed.status != 0) return 2603;
    if (fsCloses() != 1 || fsCloseAcks() != 1) return 2604;
    if (chan.submit(0x402, CLOSE_RECORD, 16, 0, 0, 0, new Ended()) != WASMOS_ERR_CHAN_CLOSED)
        return 2605;

    reset();
    const other = openChannel();
    if (other === null) return 2606;
    fsNoCloseAck();
    const expired = new StatusEnded();
    if (other.close(50, expired) != 0) return 2607;
    for (let i = 0; i < 4 && expired.calls == 0; ++i) (<EventLoop>g_loop).poll(1);
    if (expired.calls != 1 || expired.status != WASMOS_TIMEOUT) return 2608;
    if (other.state != CHAN_CLOSED) return 2609;
    return 0;
}

/** A completion no outstanding request owns fails the channel with
 * WASMOS_ERR_CHAN_PROTOCOL: the request ends with it and the channel
 * closes. */
function testAnUnknownTokenFailsTheChannel(): i32 {
    reset();
    const chan = openChannel();
    if (chan === null) return 2701;
    const loop = <EventLoop>g_loop;
    fsMode(FS_MODE_BOGUS_TOKEN);
    const ended = new Ended();
    if (chan.submit(0x402, CLOSE_RECORD, 16, 0, 0, 0, ended) != 0) return 2702;
    for (let i = 0; i < 4 && chan.state != CHAN_CLOSED; ++i) loop.poll(1);
    if (ended.calls != 1 || ended.status != WASMOS_ERR_CHAN_PROTOCOL) return 2703;
    if (chan.state != CHAN_CLOSED || chan.status != WASMOS_ERR_CHAN_PROTOCOL) return 2704;
    if (fsCloses() != 1) return 2705;
    return 0;
}

/** A loop's fs channel that failed and waits for its close acknowledgement
 * answers every later call with the code it failed with; it is never opened
 * again in place, so nothing new is offered or acquired while it closes. */
function testAClosingChannelIsNotOpenedAgain(): i32 {
    reset();
    fsMode(FS_MODE_BOGUS_TOKEN);
    fsNoCloseAck();
    if (new File(3).close()) return 2801;
    if (fsLastError() != WASMOS_ERR_CHAN_PROTOCOL) return 2802;
    const offers = fsOffers(fsEp());
    const alive = buffersAlive();
    if (new File(3).close()) return 2803;
    if (fsLastError() != WASMOS_ERR_CHAN_PROTOCOL) return 2804;
    if (fsOffers(fsEp()) != offers || offers != 1) return 2805;
    if (buffersAlive() != alive || fsSubmissions() != 1) return 2806;
    return 0;
}

/** A read finding no read buffer to be had (the acquire refused) asks for
 * what a slice holds and returns that short count. */
function testAReadWithoutAReadBufferGoesShort(): i32 {
    reset();
    fsFile(70000);
    failAcquireAtLeast(FS_IO_MIN, WASMOS_ERR_XFER_BUFFER_NO_BACKING);
    const a = new File(3).read(8000);
    if (a === null) return 2901;
    if (a.length != FS_SLICE_MAX || fsLast(LAST_TARGET) != CHAN_RESULT_SLICE) return 2902;
    if (a[FS_SLICE_MAX - 1] != <u8>fsFileByte(FS_SLICE_MAX - 1)) return 2903;
    return 0;
}

/** readFile with no read buffer to be had: every read goes short (a slice),
 * and the whole file still arrives, read until a 0-byte read. */
function testAWholeFileWithoutAReadBufferArrives(): i32 {
    reset();
    fsFile(70000);
    failAcquireAtLeast(FS_IO_MIN, WASMOS_ERR_XFER_BUFFER_NO_BACKING);
    const whole = fs.readFile("/f");
    if (whole === null) return 3201;
    if (whole.length != 70000) return 3202;
    if (whole[69999] != <u8>fsFileByte(69999) || whole[4096] != <u8>fsFileByte(4096)) return 3203;
    return 0;
}

/** Growing the read buffer while fs-manager's borrow of the old one is DMA
 * mapped: the old buffer is not released while mapped, and is released at
 * the client poll after the mapping goes. */
function testADmaMappedReadBufferIsKeptUntilUnborrowed(): i32 {
    reset();
    fsFile(300000);
    const f = new File(3);
    const a = f.read(5000);
    if (a === null || a.length != 5000) return 3001;
    const alive = buffersAlive();
    if (dmaMapLent(1) == 0) return 3002;
    const b = f.read(100000);
    if (b === null || b.length != 100000) return 3003;
    if (releasedMapped() != 0) return 3004;
    if (buffersAlive() != alive + 1) return 3005;
    dmaMapLent(0);
    if (!f.close()) return 3006;
    if (buffersAlive() != alive) return 3007;
    if (fsTargetRefusals() != 0) return 3008;
    return 0;
}

/** fs-manager restarted: the next call closes the old channel, and its read
 * buffer and rings are given back with the close's acknowledgement, while
 * the new channel takes rings of its own. */
function testARetiredChannelGivesBackItsBuffers(): i32 {
    reset();
    fsFile(70000);
    const a = new File(3).read(5000);
    if (a === null || a.length != 5000) return 3101;
    const alive = buffersAlive();
    fsRestart();
    if (!new File(3).close()) return 3102;
    if (fsCloseAcks() != 1) return 3103;
    if (buffersAlive() != alive - 1) return 3104;
    if (releasedMapped() != 0 || fsTargetRefusals() != 0) return 3105;
    return 0;
}

/** 0 if every case passed, else the failing case's marker. */
export function runTests(): i32 {
    const cases: StaticArray<TestCase> = [
        testAnErrorReplyNamesItsCode,
        testBusyIsFinal,
        testEachCallReplacesTheLastOutcome,
        testIpcReceiveTakesAWholeMessage,
        testSeekReturnsTheCodeItFailedWith,
        testWriteReturnsTheCodeItFailedWith,
        testMutexLockReturnsTheAttemptThatEndedTheWait,
        testAServerThatEndsRejectsTheRequest,
        testAServerAlreadyGoneIsPeerGone,
        testTheCallWaitsOnItsLoop,
        testAServerThatEndsBeforeTheSendIsPeerGone,
        testARestartedServerGetsANewChannel,
        testARefusedOpenFailsWithItsCode,
        testAHangupDeliversPublishedCompletionsFirst,
        testReadTakesTheTargetItsSizeCallsFor,
        testReadDirReturnsWholeEntries,
        testAnUnusablePathFailsBeforeASubmission,
        testPathRequestsCarryTheirFields,
        testTheParkHookFlushesAndTakesNoDoorbell,
        testARequestPastItsDeadlineTimesOut,
        testACloseEndsAtItsAcknowledgementOrDeadline,
        testAnUnknownTokenFailsTheChannel,
        testAClosingChannelIsNotOpenedAgain,
        testAReadWithoutAReadBufferGoesShort,
        testAWholeFileWithoutAReadBufferArrives,
        testADmaMappedReadBufferIsKeptUntilUnborrowed,
        testARetiredChannelGivesBackItsBuffers,
    ];
    return runShuffled(cases);
}

/* test_as_fs_request.ts — the FS request path of the AssemblyScript binding
 * (src/libc/assemblyscript/wasmos.ts), against the fake fs-manager of
 * tests/unit/as/run_as_test.mjs.
 *
 * Regression: #653 -- every reply other than FS_IPC_RESP collapsed to null /
 * false with its packed code dropped, so a caller could not tell NOT_FOUND
 * from NOT_DIR or a protocol fault, and fs-manager's retryable answer failed
 * the call at once. The C binding (libc_fs_exchange, src/libc/src/unistd.c)
 * retries WASMOS_ERR_FS_CLIENT_INFLIGHT, the one retryable fs code
 * (docs/architecture/33-completion-ports.md, "Plain IPC"), and returns every
 * other packed code the error reply carries, WASMOS_ERR_FS_BUSY included,
 * without a retry; a reply carrying another request's id is a leftover and is
 * skipped. The AS calls keep their null / false results; fsLastError() names
 * the code of the last refusal.
 *
 * File.close is the request under test: it needs no transfer buffer.
 *
 * Regression: #673 -- File.write and File.seek answered every failure with a
 * bare -1: no transfer buffer, a refused grant, a failed copy, the
 * filesystem's error reply and a malformed response all read the same, and -1
 * decodes as WASMOS_INVAL. Each returns the code of the call or reply that
 * failed.
 *
 * Regression: #673 -- fsRequest was a synchronous exchange: a send, then a
 * blocking receive on the reply endpoint that skipped every message but the
 * reply. A call waited in that receive rather than on an event loop, and an
 * fs-manager that ended while the request was outstanding was not noticed: its
 * hangup was skipped as another request's reply. The exchange is a request on
 * the binding's own EventLoop: the call parks on the loop's select set, and the
 * hangup rejects the request with WASMOS_PEER_GONE.
 */

import {File, fsLastError, ipc, Mutex} from "./wasmos";
import {
    WASMOS_DENIED,
    WASMOS_ERR_FS_BACKEND_IPC,
    WASMOS_ERR_FS_BUFFER,
    WASMOS_ERR_FS_BUSY,
    WASMOS_ERR_FS_CLIENT_INFLIGHT,
    WASMOS_ERR_FS_NOT_FOUND,
    WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED,
    WASMOS_ERR_XFER_BUFFER_NO_BACKING,
    WASMOS_ERR_XFER_BUFFER_RANGE,
    WASMOS_NOENT,
    WASMOS_PEER_GONE,
} from "./wasmos_status";
import {runShuffled, TestCase} from "./shuffle";


@external("harness", "reset") declare function reset(): i32;


@external("harness", "fsMode") declare function fsMode(mode: i32): i32;


@external("harness", "fsSends") declare function fsSends(): i32;


@external("harness", "fsYields") declare function fsYields(): i32;


@external("harness", "peerAwaitRc") declare function peerAwaitRc(rc: i32): i32;


@external("harness", "blockingRecvs") declare function blockingRecvs(): i32;


@external("harness", "waitCount") declare function waitCount(): i32;


@external("harness", "failSendsTo") declare function failSendsTo(endpoint: i32): i32;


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


@external("harness", "fsReplyArg0") declare function fsReplyArg0(value: i32): i32;


@external("harness", "xferFail") declare function xferFail(call: i32, rc: i32): i32;


@external("harness", "mutexScript") declare function mutexScript(busy: i32, rc: i32): i32;

/* The transfer-buffer calls xferFail scripts (XFER_CALL_* in run_as_test.mjs). */
const XFER_CALL_SIZE = 0;
const XFER_CALL_ACQUIRE = 1;
const XFER_CALL_BORROW = 2;
const XFER_CALL_WRITE = 3;

/* The fake fs-manager's endpoint (FS_ENDPOINT in run_as_test.mjs). */
const FS_ENDPOINT = 11;

/* The fake's answers (FS_MODE_* in run_as_test.mjs). */
const FS_MODE_NOT_FOUND = 1;
const FS_MODE_INFLIGHT_TWICE = 2;
const FS_MODE_STALE_FIRST = 3;
const FS_MODE_INFLIGHT_ALWAYS = 4;
const FS_MODE_ENDS = 5;
const FS_MODE_ON_WAIT = 6;
const FS_MODE_ENDS_AT_SEND = 7;
const FS_MODE_BUSY_ALWAYS = 8;

function testAnErrorReplyNamesItsCode(): i32 {
    reset();
    fsMode(FS_MODE_NOT_FOUND);
    if (new File(3).close()) return 101;
    if (fsLastError() != WASMOS_ERR_FS_NOT_FOUND) return 102;
    if (fsSends() != 1) return 103;
    return 0;
}

function testClientInflightIsRetriedUntilAnswered(): i32 {
    reset();
    fsMode(FS_MODE_INFLIGHT_TWICE);
    if (!new File(3).close()) return 201;
    if (fsSends() != 3) return 202;
    if (fsYields() < 2) return 203;
    return 0;
}

function testAReplyForAnotherRequestIsSkipped(): i32 {
    reset();
    fsMode(FS_MODE_STALE_FIRST);
    if (!new File(3).close()) return 301;
    if (fsSends() != 1) return 302;
    return 0;
}

function testClientInflightThatNeverClearsEndsAsClientInflight(): i32 {
    reset();
    fsMode(FS_MODE_INFLIGHT_ALWAYS);
    if (new File(3).close()) return 401;
    if (fsLastError() != WASMOS_ERR_FS_CLIENT_INFLIGHT) return 402;
    // 256 tries, as C's WASMOS_SYS_FS_INFLIGHT_RETRY_LIMIT.
    if (fsSends() != 256) return 403;
    if (fsYields() != 255) return 404;
    return 0;
}

/** BUSY is final: one send, no yield, and the call fails with it. */
function testBusyIsFinal(): i32 {
    reset();
    fsMode(FS_MODE_BUSY_ALWAYS);
    if (new File(3).close()) return 1401;
    if (fsLastError() != WASMOS_ERR_FS_BUSY) return 1402;
    if (fsSends() != 1) return 1403;
    if (fsYields() != 0) return 1404;
    return 0;
}

function testAFailedExchangeReplacesAnEarlierCode(): i32 {
    reset();
    fsMode(FS_MODE_NOT_FOUND);
    if (new File(3).close()) return 501;
    failSendsTo(FS_ENDPOINT);
    if (new File(3).close()) return 502;
    if (fsLastError() != WASMOS_ERR_FS_BACKEND_IPC) return 503;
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

    fsMode(FS_MODE_NOT_FOUND);
    if (new File(3).seek(0, 0) != WASMOS_ERR_FS_NOT_FOUND) return 702;

    reset();
    failSendsTo(FS_ENDPOINT);
    if (new File(3).seek(0, 0) != WASMOS_ERR_FS_BACKEND_IPC) return 703;
    return 0;
}

/** A write that moved nothing returns the code of the call or reply that
 * stopped it. */
function testWriteReturnsTheCodeItFailedWith(): i32 {
    const data = new Uint8Array(4);

    reset();
    fsReplyArg0(4);
    if (new File(3).write(data) != 4) return 801;

    // The transfer-buffer kind reports no capacity, or the call is refused.
    reset();
    xferFail(XFER_CALL_SIZE, 0);
    if (new File(3).write(data) != WASMOS_ERR_FS_BUFFER) return 802;
    xferFail(XFER_CALL_SIZE, WASMOS_DENIED);
    if (new File(3).write(data) != WASMOS_DENIED) return 803;

    reset();
    xferFail(XFER_CALL_ACQUIRE, WASMOS_ERR_XFER_BUFFER_NO_BACKING);
    if (new File(3).write(data) != WASMOS_ERR_XFER_BUFFER_NO_BACKING) return 804;

    reset();
    xferFail(XFER_CALL_BORROW, WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED);
    if (new File(3).write(data) != WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED) return 805;

    reset();
    xferFail(XFER_CALL_WRITE, WASMOS_ERR_XFER_BUFFER_RANGE);
    if (new File(3).write(data) != WASMOS_ERR_XFER_BUFFER_RANGE) return 806;
    if (fsSends() != 0) return 807;

    // The filesystem's error reply.
    reset();
    fsMode(FS_MODE_NOT_FOUND);
    if (new File(3).write(data) != WASMOS_ERR_FS_NOT_FOUND) return 808;

    // A response claiming more bytes than the chunk held.
    reset();
    fsReplyArg0(5);
    if (new File(3).write(data) != WASMOS_ERR_FS_BACKEND_IPC) return 809;
    return 0;
}

/** Mutex.lock yields while another thread owns the mutex and returns what the
 * attempt that ended the wait returned: 0 once held, or the refusal's code. */
function testMutexLockReturnsTheAttemptThatEndedTheWait(): i32 {
    const mutex = changetype<Mutex>(memory.data(8));
    reset();
    mutexScript(2, 0);
    if (mutex.lock() != 0) return 901;
    if (fsYields() != 2) return 902;

    reset();
    mutexScript(1, WASMOS_DENIED);
    if (mutex.lock() != WASMOS_DENIED) return 903;
    if (fsYields() != 1) return 904;
    return 0;
}

/** fs-manager ends while a close is outstanding: the call fails with
 * WASMOS_PEER_GONE instead of waiting for an answer that cannot come. */
function testAServerThatEndsRejectsTheRequest(): i32 {
    reset();
    fsMode(FS_MODE_ENDS);
    if (new File(3).close()) return 1001;
    if (fsLastError() != WASMOS_PEER_GONE) return 1002;
    if (fsSends() != 1) return 1003;
    return 0;
}

/** An fs-manager that has already ended is reported before anything is sent. */
function testAServerAlreadyGoneIsPeerGone(): i32 {
    reset();
    peerAwaitRc(WASMOS_NOENT);
    if (new File(3).close()) return 1101;
    if (fsLastError() != WASMOS_PEER_GONE) return 1102;
    if (fsSends() != 0) return 1103;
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

/** Regression: #817. fs-manager ends between the await and the send: the
 * send's failure is WASMOS_PEER_GONE, not WASMOS_ERR_FS_BACKEND_IPC. */
function testAServerThatEndsBeforeTheSendIsPeerGone(): i32 {
    reset();
    fsMode(FS_MODE_ENDS_AT_SEND);
    if (new File(3).close()) return 1301;
    if (fsLastError() != WASMOS_PEER_GONE) return 1302;
    return 0;
}

/** 0 if every case passed, else the failing case's marker. */
export function runTests(): i32 {
    const cases: StaticArray<TestCase> = [
        testAnErrorReplyNamesItsCode,
        testClientInflightIsRetriedUntilAnswered,
        testAReplyForAnotherRequestIsSkipped,
        testClientInflightThatNeverClearsEndsAsClientInflight,
        testBusyIsFinal,
        testAFailedExchangeReplacesAnEarlierCode,
        testIpcReceiveTakesAWholeMessage,
        testSeekReturnsTheCodeItFailedWith,
        testWriteReturnsTheCodeItFailedWith,
        testMutexLockReturnsTheAttemptThatEndedTheWait,
        testAServerThatEndsRejectsTheRequest,
        testAServerAlreadyGoneIsPeerGone,
        testTheCallWaitsOnItsLoop,
        testAServerThatEndsBeforeTheSendIsPeerGone,
    ];
    return runShuffled(cases);
}

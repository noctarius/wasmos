/* test_as_fs_request.ts — the FS request path of the AssemblyScript binding
 * (src/libc/assemblyscript/wasmos.ts), against the fake fs-manager of
 * tests/unit/as/run_as_test.mjs.
 *
 * Regression: #653 -- every reply other than FS_IPC_RESP collapsed to null /
 * false with its packed code dropped, so a caller could not tell NOT_FOUND
 * from NOT_DIR or a protocol fault, and fs-manager's retryable
 * WASMOS_ERR_FS_BUSY failed the call at once. The C binding (libc_fs_exchange,
 * src/libc/src/unistd.c) retries BUSY and returns the packed code the error
 * reply carries; a reply carrying another request's id is a leftover and is
 * skipped. The AS calls keep their null / false results; fsLastError() names
 * the code of the last refusal.
 *
 * File.close is the request under test: it needs no transfer buffer.
 */

import {File, fsLastError, ipc} from "./wasmos";
import {
    WASMOS_ERR_FS_BACKEND_IPC,
    WASMOS_ERR_FS_BUSY,
    WASMOS_ERR_FS_NOT_FOUND,
} from "./wasmos_status";
import {runShuffled, TestCase} from "./shuffle";


@external("harness", "reset") declare function reset(): i32;


@external("harness", "fsMode") declare function fsMode(mode: i32): i32;


@external("harness", "fsSends") declare function fsSends(): i32;


@external("harness", "fsYields") declare function fsYields(): i32;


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

/* The fake fs-manager's endpoint (FS_ENDPOINT in run_as_test.mjs). */
const FS_ENDPOINT = 11;

/* The fake's answers (FS_MODE_* in run_as_test.mjs). */
const FS_MODE_NOT_FOUND = 1;
const FS_MODE_BUSY_TWICE = 2;
const FS_MODE_STALE_FIRST = 3;
const FS_MODE_BUSY_ALWAYS = 4;

function testAnErrorReplyNamesItsCode(): i32 {
    reset();
    fsMode(FS_MODE_NOT_FOUND);
    if (new File(3).close()) return 101;
    if (fsLastError() != WASMOS_ERR_FS_NOT_FOUND) return 102;
    if (fsSends() != 1) return 103;
    return 0;
}

function testBusyIsRetriedUntilAnswered(): i32 {
    reset();
    fsMode(FS_MODE_BUSY_TWICE);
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

function testBusyThatNeverClearsEndsAsBusy(): i32 {
    reset();
    fsMode(FS_MODE_BUSY_ALWAYS);
    if (new File(3).close()) return 401;
    if (fsLastError() != WASMOS_ERR_FS_BUSY) return 402;
    // 256 tries, as C's LIBC_FS_BUSY_RETRY_LIMIT.
    if (fsSends() != 256) return 403;
    if (fsYields() != 255) return 404;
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

/** 0 if every case passed, else the failing case's marker. */
export function runTests(): i32 {
    const cases: StaticArray<TestCase> = [
        testAnErrorReplyNamesItsCode,
        testBusyIsRetriedUntilAnswered,
        testAReplyForAnotherRequestIsSkipped,
        testBusyThatNeverClearsEndsAsBusy,
        testAFailedExchangeReplacesAnEarlierCode,
        testIpcReceiveTakesAWholeMessage,
    ];
    return runShuffled(cases);
}

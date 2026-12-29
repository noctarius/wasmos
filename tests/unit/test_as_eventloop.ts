/* test_as_eventloop.ts — behaviour tests for the AssemblyScript event loop.
 *
 * The loop and its future bridge are the AS port of the C event loop in
 * wasmos/libsys.h and ipc_future_wasm.c, so the cases below are written against
 * what those do: replies route to the intent that asked for them, everything
 * else routes to a handler, and NOTHING is discarded. That last part is the
 * whole point -- the primitive this replaces (ipc.call in wasmos.ts) silently
 * dropped every message that was not the reply it was waiting for.
 *
 * The host harness (tests/unit/as/run_as_test.mjs) provides a fake IPC fabric:
 * per-endpoint queues, received whole into guest memory as wasmos_ipc_message_t
 * words. The `harness` imports below are its control surface, so each case
 * scripts the peer behaviour it needs.
 *
 * MODELLING NOTE (blocking). On the target, ipc_select_wait_recv parks the
 * process until a peer sends, or returns at once when a message is already
 * queued. Node is single-threaded and the fabric cannot suspend, so when the
 * guest would block the harness performs one scripted delivery -- whatever
 * plantOnWait() armed -- which is precisely where a real peer's send would
 * land. A block that delivered nothing reads to the loop as a spurious wake
 * (untimed) or a timeout (timed), which the real host call allows anyway: the
 * loop takes from its endpoints in turn and gives up when they are still empty.
 * Since the park itself is unobservable here, "blocked rather than spun" is
 * asserted through the harness counters (waitCount, timeoutWaitCount,
 * lastTimeoutMs) instead of through timing.
 *
 * Harness imports. All bind to the `harness` module of run_as_test.mjs and are
 * test-only: no kernel host call corresponds to any of them. They script the
 * `wasmos` fabric that the loop itself imports (ipc_send,
 * ipc_try_recv_messages, ipc_select_*):
 *   plant             enqueue a message on an endpoint's queue, as a peer's
 *                     ipc_send would.
 *   plantOnWait       arm ONE delivery, performed the next time the guest
 *                     blocks (either wait variant); a second call replaces an
 *                     armed delivery that has not fired.
 *   failSendsTo       make ipc_send to that endpoint return WASMOS_FULL (-3);
 *                     -1 disables.
 *                     Sends to any negative destination fail regardless, since
 *                     an endpoint handle is never negative.
 *   pending           queue depth of an endpoint. A guest cannot ask the kernel
 *                     this; it exists so a case can assert what was left
 *                     unconsumed.
 *   peek              read one word of a queued message without consuming it,
 *                     `field` numbered in wasmos_ipc_message_t order (0=type,
 *                     1=requestId, 2..5=arg0..arg3, 6=source, 7=destination).
 *   waitCount         waits the guest blocked in so far, timed ones included;
 *                     a park that found a message queued does not block.
 *   recvCount         receive host calls so far, of every kind.
 *   timeoutWaitCount  of those blocking waits, the bounded ones.
 *   lastTimeoutMs     timeout of the most recent timed wait, -1 if there was
 *                     none.
 *   breakSelect       make ipc_select_create fail, so a loop comes up with no
 *                     select set and cannot park; the kernel reaches that state
 *                     when the select table is exhausted.
 *   sendCount         ipc_send calls so far, failed ones included.
 *   awaits            1 when the guest registered ipc_peer_await(waiter,
 *                     awaited) since the last reset.
 *   peerAwaitRc       what ipc_peer_await answers from here on (0 accepts).
 *   reset             clear the whole fabric: every queue and select set, all
 *                     counters, the armed delivery and
 *                     both failure switches.
 *
 * Each case returns 0 or a distinct marker; runTests() returns the first
 * non-zero one, which the harness prints.
 */

import {
    coroutineMain,
    defaultLoop,
    EventLoop,
    HangupHook,
    IPC_FUTURE_RESENT,
    IpcFuture,
    IpcMessage,
    OnLoopEvent,
    OnMessage,
    ParkHook,
    ReplyStatus,
    Timer,
} from "./eventloop";
import {Box, Coroutine, FutureState, Runtime, Task, TASK_COMPLETE, TASK_YIELDED} from "./coroutine";
import {
    WASMOS_ERR_LIBSYS_BAD_ARGS,
    WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS,
    WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID,
    WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL,
    WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL,
    WASMOS_FULL,
    WASMOS_INVAL,
    WASMOS_NOENT,
    WASMOS_PEER_GONE,
} from "./wasmos_status";
import {runShuffled, TestCase} from "./shuffle";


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


@external("harness", "plantOnWait")
declare function plantOnWait(
    endpoint: i32,
    type: i32,
    requestId: i32,
    source: i32,
    a0: i32,
    a1: i32,
    a2: i32,
    a3: i32,
): i32;


@external("harness", "failSendsTo") declare function failSendsTo(endpoint: i32): i32;


@external("harness", "pending") declare function pending(endpoint: i32): i32;


@external("harness", "peek")
declare function peek(endpoint: i32, index: i32, field: i32): i32;


@external("harness", "waitCount") declare function waitCount(): i32;


@external("harness", "timeoutWaitCount") declare function timeoutWaitCount(): i32;


@external("harness", "lastTimeoutMs") declare function lastTimeoutMs(): i32;


@external("harness", "breakSelect") declare function breakSelect(broken: i32): i32;


@external("harness", "sendCount") declare function sendCount(): i32;


@external("harness", "recvCount") declare function recvCount(): i32;


@external("harness", "reset") declare function reset(): i32;


@external("harness", "awaits") declare function awaits(waiter: i32, awaited: i32): i32;


@external("harness", "peerAwaitRc") declare function peerAwaitRc(rc: i32): i32;


@external("harness", "ring") declare function ring(endpoint: i32): i32;


@external("harness", "ringOnWait") declare function ringOnWait(endpoint: i32): i32;


@external("harness", "bellTakes") declare function bellTakes(): i32;


@external("harness", "setTicks") declare function setTicks(value: u32): i32;

/* The loop's own receiver endpoint and the peer it talks to. Endpoint ids are
 * queue keys in the fabric and nothing validates them, so these only have to
 * differ for a request and its reply to travel opposite ways. */
const SELF: i32 = 10;
const PEER: i32 = 20;
/* A third endpoint, neither this loop's nor the one it sends requests to. */
const OTHER_PEER: i32 = 30;
/** A second endpoint of this process, added to the loop beside SELF. */
const SECOND_EP: i32 = 11;

/* Message types, picked for these cases rather than mirroring a real opcode.
 * TYPE_RESP carries no meaning for the loop: a reply is claimed by matching
 * request id whatever its type, which is why a TYPE_NOTIFY carrying a live
 * request id still settles that intent. */
const TYPE_REQ: i32 = 0x100;
const TYPE_RESP: i32 = 0x180;
const TYPE_NOTIFY: i32 = 0x200;
const TYPE_OTHER: i32 = 0x300;

/** Records what it was handed, so a case can assert routing and payload. */
class Recorder extends OnMessage {
    calls: i32 = 0;
    lastType: i32 = 0;
    lastRequestId: i32 = 0;
    lastArg0: i32 = 0;
    lastSource: i32 = 0;
    lastDestination: i32 = 0;
    /** Bit 0: one arrived on SELF; bit 1: one arrived on SECOND_EP. */
    endpointsSeen: i32 = 0;

    call(msg: IpcMessage): void {
        this.calls++;
        this.lastDestination = msg.destination;
        if (msg.destination == SELF) this.endpointsSeen |= 1;
        if (msg.destination == SECOND_EP) this.endpointsSeen |= 2;
        this.lastType = msg.type;
        this.lastRequestId = msg.requestId;
        this.lastArg0 = msg.arg0;
        this.lastSource = msg.source;
    }
}

/** Accepts only TYPE_RESP; anything else rejects with `status`. */
class ExpectResp extends ReplyStatus {
    constructor(public status: i32) {
        super();
    }

    call(reply: IpcMessage): i32 {
        return reply.type == TYPE_RESP ? 0 : this.status;
    }
}

/**
 * A loop bound to SELF, numbering request ids from 1, on a wiped fabric.
 *
 * The wipe is the harness's reset(), so it clears state shared by everything in
 * the process: every endpoint queue and select set, the counters, the armed
 * plantOnWait delivery and both failure switches. It does not reach loops that
 * already exist -- a case calling this twice leaves the earlier loop holding a
 * select id the harness has dropped, and because ids restart at 1 that stale id
 * can name the new loop's select set.
 */
function freshLoop(): EventLoop {
    reset();
    const loop = new EventLoop();
    loop.init(SELF, 1);
    return loop;
}

// ---------------------------------------------------------------- case 1

/**
 * The defining behaviour: a message that is not the awaited reply is handled,
 * not dropped. Planted BEFORE the reply so the loop must get past it.
 */
function testNothingIsDiscarded(): i32 {
    const loop = freshLoop();
    const notify = new Recorder();
    const fallback = new Recorder();
    loop.register(TYPE_NOTIFY, notify);
    loop.setDefault(fallback);

    const reply = new Recorder();
    const requestId = loop.intentSend(PEER, SELF, TYPE_REQ, 1, 2, 3, 4, reply);
    if (requestId != 1) return 101;
    if (pending(PEER) != 1) return 102;
    if (peek(PEER, 0, 0) != TYPE_REQ) return 103;
    if (peek(PEER, 0, 1) != requestId) return 104;

    plant(SELF, TYPE_NOTIFY, 0, PEER, 55, 0, 0, 0);
    plant(SELF, TYPE_OTHER, 0, PEER, 66, 0, 0, 0);
    plant(SELF, TYPE_RESP, requestId, PEER, 77, 0, 0, 0);

    if (loop.poll(8) != 3) return 105;
    if (notify.calls != 1 || notify.lastArg0 != 55) return 106;
    if (fallback.calls != 1 || fallback.lastArg0 != 66) return 107;
    if (reply.calls != 1 || reply.lastArg0 != 77) return 108;
    if (reply.lastRequestId != requestId || reply.lastSource != PEER) return 109;

    /* A reply whose request id matches no live intent is still delivered. */
    plant(SELF, TYPE_RESP, 4242, PEER, 88, 0, 0, 0);
    if (loop.poll(2) != 1) return 110;
    if (fallback.calls != 2 || fallback.lastArg0 != 88) return 111;
    return 0;
}

// ---------------------------------------------------------------- case 2

/** An intent claims its reply ahead of a typed handler for the same type. */
function testIntentBeatsHandler(): i32 {
    const loop = freshLoop();
    const typed = new Recorder();
    loop.register(TYPE_RESP, typed);

    const reply = new Recorder();
    const requestId = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, reply);
    plant(SELF, TYPE_RESP, requestId, PEER, 9, 0, 0, 0);
    if (loop.poll(2) != 1) return 201;
    if (reply.calls != 1 || typed.calls != 0) return 202;

    /* Intent consumed: the same type now reaches the typed handler. */
    plant(SELF, TYPE_RESP, requestId, PEER, 10, 0, 0, 0);
    if (loop.poll(2) != 1) return 203;
    if (reply.calls != 1 || typed.calls != 1) return 204;

    /* Re-registering a type replaces the handler rather than adding one. */
    const replacement = new Recorder();
    if (loop.register(TYPE_RESP, replacement) != 0) return 205;
    plant(SELF, TYPE_RESP, 0, PEER, 11, 0, 0, 0);
    if (loop.poll(2) != 1) return 206;
    if (typed.calls != 1 || replacement.calls != 1) return 207;
    return 0;
}

// ---------------------------------------------------------------- case 3

/** Intent table: ids increase from the base, the table is finite, and a
 * failed send releases the slot it had claimed rather than leaking it. */
function testIntentTable(): i32 {
    const loop = freshLoop();
    const sink = new Recorder();

    const first = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink);
    const second = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink);
    if (first != 1 || second != 2) return 301;

    /* Fill the remaining slots, then confirm the next send is refused. */
    for (let i = 2; i < 16; ++i) {
        if (loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink) < 0) return 302;
    }
    const sends = sendCount();
    /* Regression: #658: the refusal names the full table. */
    if (
        loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink) !=
        WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL
    ) {
        return 303;
    }
    /* Refused before sending: an intent with nowhere to record its reply must
     * not put a request on the wire. */
    if (sendCount() != sends) return 304;

    /* Freeing one slot lets the next send through. */
    loop.intentCancel(first);
    if (loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink) < 0) return 305;

    /* A send that fails at the transport must free its slot too, otherwise a
     * flaky peer would exhaust the table. */
    const drained = freshLoop();
    failSendsTo(PEER);
    for (let i = 0; i < 20; ++i) {
        /* Regression: #658: the send's own status is what the caller gets. */
        if (drained.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink) != WASMOS_FULL) return 306;
    }
    if (
        drained.intentSendWithRequestId(PEER, SELF, 950, TYPE_REQ, 0, 0, 0, 0, sink) != WASMOS_FULL
    ) {
        return 308;
    }
    failSendsTo(-1);
    if (drained.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink) < 0) return 307;
    return 0;
}

// ---------------------------------------------------------------- case 4

/** A cancelled intent's late reply is dispatched as an ordinary message; the
 * dead callback is never invoked. */
function testCancelAndExplicitRequestIds(): i32 {
    const loop = freshLoop();
    const reply = new Recorder();
    const fallback = new Recorder();
    loop.setDefault(fallback);

    const requestId = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, reply);
    loop.intentCancel(requestId);
    plant(SELF, TYPE_RESP, requestId, PEER, 5, 0, 0, 0);
    if (loop.poll(2) != 1) return 401;
    if (reply.calls != 0) return 402;
    if (fallback.calls != 1 || fallback.lastArg0 != 5) return 403;

    /* Cancelling an id that is not live is a no-op, not a corruption. */
    loop.intentCancel(requestId);
    loop.intentCancel(0);
    loop.intentCancel(-7);

    /* Protocol-dictated request ids: a live id is refused rather than shadowed,
     * because two intents on one id makes the reply route ambiguous. */
    if (loop.intentSendWithRequestId(PEER, SELF, 900, TYPE_REQ, 0, 0, 0, 0, reply) != 0) return 404;
    /* Regression: #658: each refusal is named. */
    if (
        loop.intentSendWithRequestId(PEER, SELF, 900, TYPE_REQ, 0, 0, 0, 0, reply) !=
        WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID
    ) {
        return 405;
    }
    if (
        loop.intentSendWithRequestId(PEER, SELF, 0, TYPE_REQ, 0, 0, 0, 0, reply) !=
        WASMOS_ERR_LIBSYS_BAD_ARGS
    ) {
        return 406;
    }
    plant(SELF, TYPE_RESP, 900, PEER, 6, 0, 0, 0);
    if (loop.poll(2) != 1) return 407;
    if (reply.calls != 1 || reply.lastArg0 != 6) return 408;
    return 0;
}

/** Regression: #817. Request ids stay positive, as intentCancel requires
 * (it ignores ids <= 0): the id after i32.MAX_VALUE is 1, and a loop seeded at
 * 0 hands out 1. A counter that wrapped negative left those intents
 * uncancellable, leaking slots until the table was full. */
function testRequestIdsStayPositive(): i32 {
    reset();
    const loop = new EventLoop();
    loop.init(SELF, i32.MAX_VALUE);
    const reply = new Recorder();
    const fallback = new Recorder();
    loop.setDefault(fallback);
    if (loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, reply) != i32.MAX_VALUE) return 451;
    const wrapped = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, reply);
    if (wrapped != 1) return 452;
    loop.intentCancel(wrapped);
    plant(SELF, TYPE_RESP, wrapped, PEER, 9, 0, 0, 0);
    if (loop.poll(2) != 1) return 453;
    if (reply.calls != 0 || fallback.calls != 1) return 454;

    reset();
    const zero = new EventLoop();
    zero.init(SELF, 0);
    if (zero.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, reply) != 1) return 455;
    return 0;
}

// ---------------------------------------------------------------- case 5

/** Releasing the intent slot BEFORE running its callback is what lets a
 * callback start the next request from a full table. */
function testSlotFreedBeforeCallback(): i32 {
    const loop = freshLoop();
    const sink = new Recorder();
    const first = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink);
    for (let i = 1; i < 16; ++i) {
        if (loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, sink) < 0) return 501;
    }
    const chained = new ChainingHandler(loop, sink);
    /* Re-target the first intent's callback by cancelling and re-issuing it
     * with the chaining handler on the freed slot. */
    loop.intentCancel(first);
    const reissued = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, chained);
    if (reissued < 0) return 502;
    plant(SELF, TYPE_RESP, reissued, PEER, 0, 0, 0, 0);
    if (loop.poll(2) != 1) return 503;
    if (chained.calls != 1) return 504;
    if (chained.followUp < 0) return 505;
    return 0;
}

/**
 * Starts a follow-up request from inside a reply callback. `followUp` holds the
 * new request id, and stays -1 if the callback never ran or the send was
 * refused -- which is the failure this shape is here to detect, since the
 * intent table is full at that point except for the slot just released.
 */
class ChainingHandler extends OnMessage {
    calls: i32 = 0;
    followUp: i32 = -1;

    constructor(
        private loop: EventLoop,
        private sink: OnMessage,
    ) {
        super();
    }

    call(msg: IpcMessage): void {
        this.calls++;
        this.followUp = this.loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, this.sink);
    }
}

// ---------------------------------------------------------------- case 6

/** The future bridge: resolve, reject via ReplyStatus, and reuse. */
function testIpcFuture(): i32 {
    const loop = freshLoop();
    const operation = new IpcFuture(new ExpectResp(-42));

    const future = operation.send(loop, PEER, SELF, TYPE_REQ, 7, 0, 0, 0);
    if (future === null) return 601;
    if (future.state != FutureState.Pending) return 602;
    if (!operation.active) return 603;
    /* In flight: a second send on the same record is refused rather than
     * overwriting the request id the first reply will arrive on. */
    if (operation.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0) !== null) return 604;

    plant(SELF, TYPE_RESP, operation.requestId, PEER, 33, 44, 0, 0);
    if (loop.poll(2) != 1) return 605;
    if (future.state != FutureState.Ready) return 606;
    if (operation.active) return 607;
    if (operation.reply.arg0 != 33 || operation.reply.arg1 != 44) return 608;

    /* The reply was COPIED, not aliased to the loop's shared record: later
     * traffic must not rewrite what a settled future already reported. */
    plant(SELF, TYPE_OTHER, 0, PEER, 999, 999, 0, 0);
    loop.setDefault(new Recorder());
    if (loop.poll(2) != 1) return 609;
    if (operation.reply.arg0 != 33 || operation.reply.arg1 != 44) return 610;

    /* Re-arm and go again; the record is reusable by design because a driver
     * cannot allocate one per round trip under a bump allocator. */
    operation.init(new ExpectResp(-42));
    const second = operation.send(loop, PEER, SELF, TYPE_REQ, 8, 0, 0, 0);
    if (second === null || second.state != FutureState.Pending) return 611;
    plant(SELF, TYPE_RESP, operation.requestId, PEER, 21, 0, 0, 0);
    if (loop.poll(2) != 1) return 612;
    if (second.state != FutureState.Ready || operation.reply.arg0 != 21) return 613;

    /* A reply of the wrong type rejects with the validator's status instead of
     * resolving with a message the caller's state machine cannot read. */
    operation.init(new ExpectResp(-42));
    const third = operation.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (third === null) return 614;
    plant(SELF, TYPE_NOTIFY, operation.requestId, PEER, 0, 0, 0, 0);
    if (loop.poll(2) != 1) return 615;
    if (third.state != FutureState.Failed || third.status != -42) return 616;

    /* No validator accepts whatever comes back. */
    const permissive = new IpcFuture(null);
    const fourth = permissive.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (fourth === null) return 617;
    plant(SELF, TYPE_NOTIFY, permissive.requestId, PEER, 0, 0, 0, 0);
    if (loop.poll(2) != 1) return 618;
    if (fourth.state != FutureState.Ready) return 619;
    return 0;
}

// ---------------------------------------------------------------- case 7

/** A send that cannot reach the wire still settles its future, so a caller
 * that chained onto it learns of the failure through the same path. */
function testIpcFutureFailureAndCancel(): i32 {
    const loop = freshLoop();
    failSendsTo(PEER);
    const operation = new IpcFuture(null);
    const future = operation.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (future === null) return 701;
    /* Regression: #658: a refused send rejects with the send's own status. */
    if (future.state != FutureState.Failed || future.status != WASMOS_FULL) return 702;
    if (operation.active) return 703;
    failSendsTo(-1);

    /* Cancel rejects with the caller's status. */
    const cancelled = new IpcFuture(null);
    const pendingFuture = cancelled.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (pendingFuture === null || pendingFuture.state != FutureState.Pending) return 704;
    const requestId = cancelled.requestId;
    cancelled.cancel(-55);
    if (pendingFuture.state != FutureState.Failed || pendingFuture.status != -55) return 705;
    if (cancelled.active) return 706;

    /* A late reply to a cancelled request cannot re-settle the future; it is
     * delivered as an ordinary message. */
    const fallback = new Recorder();
    loop.setDefault(fallback);
    plant(SELF, TYPE_RESP, requestId, PEER, 12, 0, 0, 0);
    if (loop.poll(2) != 1) return 707;
    if (pendingFuture.status != -55) return 708;
    if (fallback.calls != 1) return 709;

    /* Cancelling an idle record is a no-op. */
    cancelled.cancel(-1);
    if (pendingFuture.status != -55) return 710;

    /* Regression: #658: a cancel given a non-negative status names that. */
    const zero = new IpcFuture(null);
    const zeroFuture = zero.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (zeroFuture === null) return 711;
    zero.cancel(0);
    if (
        zeroFuture.state != FutureState.Failed ||
        zeroFuture.status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS
    ) {
        return 712;
    }

    /* Regression: #658: a full handler table is named. */
    const handlers = freshLoop();
    const sink = new Recorder();
    for (let i = 0; i < 16; ++i) {
        if (handlers.register(0x600 + i, sink) != 0) return 713;
    }
    if (handlers.register(0x700, sink) != WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL) return 714;
    return 0;
}

// ---------------------------------------------------------------- case 8

/** Idle means block, never spin: one wait per poll, not one per budget unit. */
function testPollBlocksInsteadOfSpinning(): i32 {
    const loop = freshLoop();
    const fallback = new Recorder();
    loop.setDefault(fallback);

    if (loop.poll(8) != 0) return 801;
    if (waitCount() != 1) return 802;

    /* The message that arrives while blocked is handled on that same poll. */
    plantOnWait(SELF, TYPE_OTHER, 0, PEER, 31, 0, 0, 0);
    if (loop.poll(8) != 1) return 803;
    if (waitCount() != 2) return 804;
    if (fallback.calls != 1 || fallback.lastArg0 != 31) return 805;

    /* With work already queued the loop does not block at all, and stops at
     * the budget rather than draining everything. */
    for (let i = 0; i < 4; ++i) plant(SELF, TYPE_OTHER, 0, PEER, 40 + i, 0, 0, 0);
    if (loop.poll(2) != 2) return 806;
    if (waitCount() != 2) return 807;
    if (fallback.calls != 3) return 808;
    /* budget 0 means one message, matching the C loop. */
    if (loop.poll(0) != 1) return 809;
    if (fallback.calls != 4) return 810;
    return 0;
}

// ---------------------------------------------------------------- case 9

/** A handler that re-enters poll is refused rather than allowed to overwrite
 * the message record its own caller is still dispatching. */
function testReentrantPollIsRefused(): i32 {
    const loop = freshLoop();
    const reenter = new ReenteringHandler(loop);
    loop.setDefault(reenter);

    plant(SELF, TYPE_OTHER, 0, PEER, 61, 0, 0, 0);
    plant(SELF, TYPE_OTHER, 0, PEER, 62, 0, 0, 0);
    if (loop.poll(4) != 2) return 901;
    if (reenter.calls != 2) return 902;
    if (reenter.nestedHandled != 0) return 903;
    /* The outer dispatch still saw its own message after the nested attempt. */
    if (reenter.firstArg0 != 61 || reenter.secondArg0 != 62) return 904;
    return 0;
}

/**
 * Calls poll() from inside a dispatch. `nestedHandled` keeps the first nested
 * result and is then overwritten by any non-zero one, so a nested call that
 * dispatched anything survives to the assertion. firstArg0/secondArg0 record
 * each outer dispatch's arg0, captured before the nested call, so they pin the
 * order and count of the outer dispatches rather than the record's contents
 * after the nested attempt.
 */
class ReenteringHandler extends OnMessage {
    calls: i32 = 0;
    nestedHandled: i32 = -1;
    firstArg0: i32 = 0;
    secondArg0: i32 = 0;

    constructor(private loop: EventLoop) {
        super();
    }

    call(msg: IpcMessage): void {
        const before = msg.arg0;
        const nested = this.loop.poll(4);
        if (this.nestedHandled < 0 || nested != 0) this.nestedHandled = nested;
        this.calls++;
        if (this.calls == 1) this.firstArg0 = before;
        else this.secondArg0 = before;
    }
}

// ---------------------------------------------------------------- case 10

/** init() re-arms a loop: stale intents and handlers from a previous life
 * must not survive, or a recycled request id would reach a dead callback. */
function testInitClearsState(): i32 {
    const loop = freshLoop();
    const stale = new Recorder();
    loop.register(TYPE_OTHER, stale);
    loop.setDefault(stale);
    const requestId = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, stale);

    loop.init(SELF, 500);
    const fresh = new Recorder();
    loop.setDefault(fresh);
    plant(SELF, TYPE_RESP, requestId, PEER, 1, 0, 0, 0);
    plant(SELF, TYPE_OTHER, 0, PEER, 2, 0, 0, 0);
    if (loop.poll(4) != 2) return 1001;
    if (stale.calls != 0) return 1002;
    if (fresh.calls != 2) return 1003;
    /* Request ids restart at the new base. */
    if (loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, fresh) != 500) return 1004;

    /* A message deferred before the re-arm belongs to the loop's previous life
     * and must not be delivered to whoever receives next. */
    const deferring = freshLoop();
    plant(SELF, TYPE_OTHER, 0, PEER, 3, 0, 0, 0);
    if (deferring.poll(2) != 1) return 1005;
    deferring.init(SELF, 1);
    if (deferring.receive(5) !== null) return 1006;
    return 0;
}

// ---------------------------------------------------------------- case 11

/** A driver whose device is polled, not IPC-driven, still must not spin: the
 * idle wait is bounded instead of absent. */
function testPollTimeout(): i32 {
    const loop = freshLoop();
    const fallback = new Recorder();
    loop.setDefault(fallback);

    if (loop.pollTimeout(4, 25) != 0) return 1101;
    if (timeoutWaitCount() != 1) return 1102;
    if (lastTimeoutMs() != 25) return 1103;

    /* A timed wait that a message arrives during behaves like any other. */
    plantOnWait(SELF, TYPE_OTHER, 0, PEER, 71, 0, 0, 0);
    if (loop.pollTimeout(4, 25) != 1) return 1104;
    if (fallback.calls != 1 || fallback.lastArg0 != 71) return 1105;

    /* Work already queued is handled without any wait at all. */
    const timedWaits = timeoutWaitCount();
    plant(SELF, TYPE_OTHER, 0, PEER, 72, 0, 0, 0);
    if (loop.pollTimeout(4, 25) != 1) return 1106;
    if (timeoutWaitCount() != timedWaits) return 1107;

    /* poll() is the untimed case, and must not take the timed path. */
    if (loop.poll(2) != 0) return 1108;
    if (timeoutWaitCount() != timedWaits) return 1109;
    return 0;
}

// ---------------------------------------------------------------- case 12

/** awaitFuture drives startup steps: the reply settles the future while other
 * traffic is still handled, and a loop that cannot park refuses to spin. */
function testAwaitFuture(): i32 {
    const loop = freshLoop();
    const fallback = new Recorder();
    loop.setDefault(fallback);

    const operation = new IpcFuture(new ExpectResp(-9));
    const future = operation.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (future === null) return 1201;
    /* A client request racing in during the handshake is HANDLED, not dropped;
     * that is the whole reason this replaces a blocking recv. */
    plant(SELF, TYPE_NOTIFY, 0, PEER, 81, 0, 0, 0);
    plantOnWait(SELF, TYPE_RESP, operation.requestId, PEER, 82, 0, 0, 0);
    if (!loop.awaitFuture(future, 4)) return 1202;
    if (future.state != FutureState.Ready) return 1203;
    if (operation.reply.arg0 != 82) return 1204;
    if (fallback.calls != 1 || fallback.lastArg0 != 81) return 1205;

    /* An already-settled future returns immediately without polling. */
    const waits = waitCount();
    if (!loop.awaitFuture(future, 4)) return 1206;
    if (waitCount() != waits) return 1207;

    /* No select set means no way to park. Rather than burn the CPU until the
     * reply happens to arrive, awaitFuture reports that it cannot wait. */
    reset();
    breakSelect(1);
    const blind = new EventLoop();
    blind.init(SELF, 1);
    if (blind.canBlock()) return 1208;
    const orphan = new IpcFuture(null);
    const orphanFuture = orphan.send(blind, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (orphanFuture === null) return 1209;
    if (blind.awaitFuture(orphanFuture, 4)) return 1210;
    if (orphanFuture.state != FutureState.Pending) return 1211;
    breakSelect(0);
    return 0;
}

// ---------------------------------------------------------------- case 13

/** receive() is the sequential face of the loop: it returns what nothing else
 * claimed, and demultiplexes everything else out of the way first. */
function testReceive(): i32 {
    const loop = freshLoop();
    const typed = new Recorder();
    loop.register(TYPE_NOTIFY, typed);

    const operation = new IpcFuture(new ExpectResp(-1));
    const future = operation.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (future === null) return 1301;

    /* A reply, a handled type and two unclaimed messages, interleaved. */
    plant(SELF, TYPE_OTHER, 0, PEER, 91, 0, 0, 0);
    plant(SELF, TYPE_RESP, operation.requestId, PEER, 92, 0, 0, 0);
    plant(SELF, TYPE_NOTIFY, 0, PEER, 93, 0, 0, 0);
    plant(SELF, TYPE_OTHER, 0, PEER, 94, 0, 0, 0);

    /* Only the unclaimed ones come back, oldest first. */
    const first = loop.receive(0);
    if (first === null || first.arg0 != 91) return 1302;
    const second = loop.receive(0);
    if (second === null || second.arg0 != 94) return 1303;
    /* The reply settled its future and the handled type ran, without either
     * being returned here. */
    if (future.state != FutureState.Ready || operation.reply.arg0 != 92) return 1304;
    if (typed.calls != 1 || typed.lastArg0 != 93) return 1305;

    /* Nothing left: a bounded wait gives up and says so. */
    if (loop.receive(5) !== null) return 1306;
    if (lastTimeoutMs() != 5) return 1307;

    /* A message arriving while parked is returned by that same call. */
    plantOnWait(SELF, TYPE_OTHER, 0, PEER, 95, 0, 0, 0);
    const woken = loop.receive(0);
    if (woken === null || woken.arg0 != 95) return 1308;

    /* A default handler consumes what receive() would have returned; the two
     * are the same slot, so receive() then has nothing left to hand back. */
    const fallback = new Recorder();
    loop.setDefault(fallback);
    plant(SELF, TYPE_OTHER, 0, PEER, 96, 0, 0, 0);
    if (loop.receive(5) !== null) return 1309;
    if (fallback.calls != 1 || fallback.lastArg0 != 96) return 1310;
    return 0;
}

// ---------------------------------------------------------------- case 14

/** With no handler and nowhere to put it, a message waits in the kernel queue
 * rather than being dropped: backpressure, not data loss. */
function testDeferralBackpressure(): i32 {
    const loop = freshLoop();
    const total = 12; /* deliberately more than DEFERRED_MAX */
    for (let i = 0; i < total; ++i) plant(SELF, TYPE_OTHER, 0, PEER, 200 + i, 0, 0, 0);

    /* A generous budget still stops at the ring's capacity. */
    const handled = loop.poll(32);
    if (handled != 8) return 1401;
    if (pending(SELF) != total - 8) return 1402;

    /* Draining the ring lets the rest through, in order and complete. */
    for (let i = 0; i < total; ++i) {
        const msg = loop.receive(0);
        if (msg === null) return 1403 + i * 0;
        if (msg.arg0 != 200 + i) return 1450 + i;
    }
    if (pending(SELF) != 0) return 1404;
    if (loop.receive(5) !== null) return 1405;
    return 0;
}

// ---------------------------------------------------------------- case 15

/** A loop that cannot park must not spin in receive() either. */
function testReceiveCannotPark(): i32 {
    reset();
    breakSelect(1);
    const blind = new EventLoop();
    blind.init(SELF, 1);
    if (blind.canBlock()) return 1501;

    /* Queued work is still returned without needing to park. */
    plant(SELF, TYPE_OTHER, 0, PEER, 77, 0, 0, 0);
    const msg = blind.receive(0);
    if (msg === null || msg.arg0 != 77) return 1502;
    /* With nothing queued it reports that it cannot wait, rather than looping. */
    if (blind.receive(0) !== null) return 1503;
    if (waitCount() != 0) return 1504;
    breakSelect(0);
    return 0;
}

// ---------------------------------------------------------------- case 16

/** nextMessage() is receive() for a coroutine: a future settled by the next
 * message nothing else claims. */
function testMessageFuture(): i32 {
    const loop = freshLoop();
    const typed = new Recorder();
    loop.register(TYPE_NOTIFY, typed);

    const first = loop.nextMessage();
    if (first.state != FutureState.Pending) return 1601;
    /* Arming twice hands back the same pending future rather than dropping the
     * first, which would strand whoever awaits it. */
    if (loop.nextMessage() !== first) return 1602;

    /* A handled type runs its handler and does NOT settle the future. */
    plant(SELF, TYPE_NOTIFY, 0, PEER, 11, 0, 0, 0);
    if (loop.poll(2) != 1) return 1603;
    if (typed.calls != 1) return 1604;
    if (first.state != FutureState.Pending) return 1605;

    /* An unclaimed one settles it, carrying the message. */
    plant(SELF, TYPE_OTHER, 0, PEER, 12, 0, 0, 0);
    if (loop.poll(2) != 1) return 1606;
    if (first.state != FutureState.Ready) return 1607;
    if (loop.messageRecord.arg0 != 12) return 1608;

    /* A settled future takes nothing further; the next message defers instead. */
    plant(SELF, TYPE_OTHER, 0, PEER, 13, 0, 0, 0);
    if (loop.poll(2) != 1) return 1609;
    if (loop.messageRecord.arg0 != 12) return 1610;

    /* Re-arming picks up what was deferred meanwhile, so switching between the
     * two styles loses nothing. */
    loop.rearmMessage();
    const second = loop.nextMessage();
    if (second.state != FutureState.Ready) return 1611;
    if (loop.messageRecord.arg0 != 13) return 1612;

    /* An intent still wins: a reply settles its own future, not this one. */
    loop.rearmMessage();
    const third = loop.nextMessage();
    if (third.state != FutureState.Pending) return 1613;
    const operation = new IpcFuture(null);
    const reply = operation.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (reply === null) return 1614;
    plant(SELF, TYPE_RESP, operation.requestId, PEER, 14, 0, 0, 0);
    if (loop.poll(2) != 1) return 1615;
    if (reply.state != FutureState.Ready) return 1616;
    if (third.state != FutureState.Pending) return 1617;
    return 0;
}

// ---------------------------------------------------------------- case 17

/** A coroutine parked on the message future must survive a second
 * nextMessage(). Re-arming an already-armed future would re-initialise it and
 * clear its wait list, stranding the waiter -- invisible unless something is
 * actually parked on it. */
class AwaitingTask extends Task {
    resumes: i32 = 0;
    arg0: i32 = -1;

    constructor(private loop: EventLoop) {
        super();
    }

    resume(out: Box): i32 {
        this.resumes++;
        const status = this.loop.nextMessage().await(out);
        if (status == 1 /* AWAIT_PENDING */) return TASK_YIELDED;
        this.arg0 = this.loop.messageRecord.arg0;
        this.loop.rearmMessage();
        out.value = 0;
        return TASK_COMPLETE;
    }
}

function testArmingTwiceKeepsTheWaiter(): i32 {
    const loop = freshLoop();
    const runtime = new Runtime();
    const coroutine = new Coroutine();
    const task = new AwaitingTask(loop);
    if (runtime.asyncStart(coroutine, task) === null) return 1701;

    /* Parks on the message future. */
    if (runtime.run() != 1) return 1702;
    if (task.resumes != 1) return 1703;

    /* A second arm must be a no-op while one is outstanding. */
    loop.nextMessage();

    plant(SELF, TYPE_OTHER, 0, PEER, 21, 0, 0, 0);
    if (loop.poll(2) != 1) return 1704;
    /* The waiter is still on the list, so the runtime resumes it. */
    if (runtime.run() != 1) return 1705;
    if (task.resumes != 2) return 1706;
    if (task.arg0 != 21) return 1707;
    return 0;
}

// ---------------------------------------------------------------- case 18

/**
 * Two requests landing in one pump turn are each served exactly once, by a
 * coroutine that takes messages the way the rtc, keyboard, mouse and serial
 * drivers do: await nextMessage(), re-arm, then read the message through the
 * awaited value.
 *
 * Regression: 2026-11-27-rearm-overwrites-message. The first request settled
 * the future and the second was deferred; re-arming took the deferred one into
 * the same record the awaited value pointed at, so the driver served the second
 * request twice and never answered the first. A `date` whose request was the
 * first one waited forever for the rtc's reply, and the shell behind it stopped
 * answering (boot-and-init on x86_64_warp_smp, 14 cascading CLI failures).
 */
class DriverStyleTask extends Task {
    served: StaticArray<i32> = new StaticArray<i32>(8);
    count: i32 = 0;

    constructor(private loop: EventLoop) {
        super();
    }

    resume(out: Box): i32 {
        while (this.loop.nextMessage().await(out) != 1 /* AWAIT_PENDING */) {
            this.loop.rearmMessage();
            const msg = changetype<IpcMessage>(out.value);
            if (this.count < this.served.length) {
                unchecked((this.served[this.count] = msg.arg0));
            }
            this.count++;
        }
        return TASK_YIELDED;
    }
}

function testBurstServesEveryMessageOnce(): i32 {
    const loop = freshLoop();
    const runtime = new Runtime();
    const coroutine = new Coroutine();
    const task = new DriverStyleTask(loop);
    if (runtime.asyncStart(coroutine, task) === null) return 1901;
    if (runtime.run() != 1) return 1902;
    if (task.count != 0) return 1903;

    plant(SELF, TYPE_OTHER, 0, PEER, 31, 0, 0, 0);
    plant(SELF, TYPE_OTHER, 0, PEER, 32, 0, 0, 0);
    if (loop.poll(8) != 2) return 1904;
    runtime.run();
    if (task.count != 2) return 1905;
    if (unchecked(task.served[0]) != 31) return 1906;
    if (unchecked(task.served[1]) != 32) return 1907;

    /* The loop is armed again and the next message reaches the task. */
    plant(SELF, TYPE_OTHER, 0, PEER, 33, 0, 0, 0);
    if (loop.poll(8) != 1) return 1908;
    runtime.run();
    if (task.count != 3) return 1909;
    if (unchecked(task.served[2]) != 33) return 1910;
    return 0;
}

/** 0 if every case passed, else the failing case's marker. */
// ---------------------------------------------------------------- health

/**
 * A liveness probe is answered by the loop and reaches nobody else -- not the
 * intent whose request id it happens to carry, not a handler registered for its
 * type, not the default. The answer goes back to the prober from the loop's
 * endpoint with the probe's request id.
 */
function testHealthProbeIsAnswered(): i32 {
    const loop = freshLoop();
    const typed = new Recorder();
    const fallback = new Recorder();
    const reply = new Recorder();
    loop.register(0xff05, typed);
    loop.setDefault(fallback);
    const requestId = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, reply);
    if (pending(PEER) != 1) return 1801;

    plant(SELF, 0xff05, requestId, PEER, 0, 0, 0, 0);
    if (loop.poll(2) != 1) return 1802;
    if (typed.calls != 0 || fallback.calls != 0 || reply.calls != 0) return 1803;
    if (pending(PEER) != 2) return 1804;
    if (peek(PEER, 1, 0) != 0xff85) return 1805;
    if (peek(PEER, 1, 1) != requestId) return 1806;
    if (peek(PEER, 1, 6) != SELF) return 1807;

    /* The intent the probe's request id matched is still pending. */
    plant(SELF, TYPE_RESP, requestId, PEER, 5, 0, 0, 0);
    if (loop.poll(2) != 1) return 1808;
    if (reply.calls != 1 || reply.lastArg0 != 5) return 1809;
    return 0;
}

// ---------------------------------------------------------------- case 20

/** Regression: #554 -- a reply was matched by request id alone, so another
 * peer's request that happened to carry the same id (the vt subscribes to a
 * new serial driver with id 1, which is also that driver's first request id)
 * was taken as the awaited registration reply. The driver read it as a
 * refused registration and gave up, which device-manager reported as
 * "declined the device"; the serial console never came up on that boot. */
function testAnotherPeersIdIsNotTheReply(): i32 {
    const loop = freshLoop();
    const typed = new Recorder();
    loop.register(TYPE_NOTIFY, typed);
    const reply = new Recorder();
    const requestId = loop.intentSend(PEER, SELF, TYPE_REQ, 0, 0, 0, 0, reply);
    if (requestId != 1) return 2001;
    /* A third endpoint's request with the same id, ahead of the reply. */
    plant(SELF, TYPE_NOTIFY, requestId, OTHER_PEER, 5, 0, 0, 0);
    if (loop.poll(2) != 1) return 2002;
    if (reply.calls != 0) return 2003;
    if (typed.calls != 1 || typed.lastArg0 != 5) return 2004;
    /* The real reply, from the endpoint asked, still resolves the intent. */
    plant(SELF, TYPE_RESP, requestId, PEER, 6, 0, 0, 0);
    if (loop.poll(2) != 1) return 2005;
    if (reply.calls != 1 || reply.lastArg0 != 6 || reply.lastSource != PEER) return 2006;
    return 0;
}

// ---------------------------------------------------------------- case 21

/** A task that waits for a message to the process loop, which never comes. */
class StrandedTask extends Task {
    resume(out: Box): i32 {
        if (defaultLoop.nextMessage().await(out) == 1 /* AWAIT_PENDING */) return TASK_YIELDED;
        return TASK_COMPLETE;
    }
}

/* abi/errors.yaml, driver.EVENT_LOOP. */
const DRIVER_EVENT_LOOP: i32 = -0x00070009;

/** Regression: #556 -- coroutineMain, which a driver's generated
 * `initialize` returns, gave up on a coroutine the loop could never wake and
 * then returned 0: the unsettled completion wrote nothing, so the result was
 * its default. The process exit status was 0, read as a driver that declined
 * its device, for a driver that had in fact stalled. */
function testAStrandedCoroutineIsAFailure(): i32 {
    reset();
    /* The process loop is bound but could not get a select set, so it has
     * nothing to park on: coroutineMain gives the coroutine up. */
    breakSelect(1);
    defaultLoop.init(SELF, 1);
    const rc = coroutineMain(new StrandedTask());
    breakSelect(0);
    if (rc != DRIVER_EVENT_LOOP) return 2101;
    return 0;
}

// ---------------------------------------------------------------- case 22

/** A loop takes messages from every endpoint added to it -- a handler sees
 * which one each came in on -- answers a probe of an added endpoint from it,
 * and refuses the receiver or an endpoint it already has. */
function testAnAddedEndpointIsTakenFrom(): i32 {
    const loop = freshLoop();
    if (loop.addEndpoint(SELF) != -1) return 2201;
    if (loop.addEndpoint(SECOND_EP) != 0) return 2202;
    if (loop.addEndpoint(SECOND_EP) != -1) return 2203;
    const typed = new Recorder();
    loop.register(TYPE_NOTIFY, typed);
    plant(SELF, TYPE_NOTIFY, 0, PEER, 1, 0, 0, 0);
    plant(SECOND_EP, TYPE_NOTIFY, 0, PEER, 2, 0, 0, 0);
    if (loop.poll(4) != 2) return 2204;
    if (typed.calls != 2 || typed.endpointsSeen != 3) return 2205;
    /* A probe of the added endpoint is answered from it. */
    plant(SECOND_EP, 0xff05, 77, PEER, 0, 0, 0, 0);
    if (loop.poll(1) != 1) return 2206;
    if (pending(PEER) != 1 || peek(PEER, 0, 6) != SECOND_EP) return 2207;
    return 0;
}

// ---------------------------------------------------------------- case 23

/** Every word of wasmos_ipc_message_t lands in the IpcMessage field of the same
 * name, and each message costs one receive host call: queued, arriving during
 * the park, or taken later in the same poll. */
function testAMessageArrivesWholeInOneHostCall(): i32 {
    const loop = freshLoop();
    plant(SELF, TYPE_OTHER, 7, PEER, 51, 52, 53, 54);
    const queued = loop.receive(0);
    if (queued === null) return 2301;
    if (queued.type != TYPE_OTHER || queued.requestId != 7) return 2302;
    if (queued.arg0 != 51 || queued.arg1 != 52 || queued.arg2 != 53 || queued.arg3 != 54)
        return 2303;
    if (queued.source != PEER || queued.destination != SELF) return 2304;
    /* Already queued: the park returned at once with it. */
    if (recvCount() != 1 || waitCount() != 0) return 2305;

    plantOnWait(SELF, TYPE_OTHER, 8, PEER, 61, 62, 63, 64);
    const parked = loop.receive(0);
    if (parked === null || parked.requestId != 8 || parked.arg3 != 64) return 2306;
    if (recvCount() != 2 || waitCount() != 1) return 2307;

    const fallback = new Recorder();
    loop.setDefault(fallback);
    for (let i = 0; i < 3; ++i) plant(SELF, TYPE_OTHER, 0, PEER, 70 + i, 0, 0, 0);
    if (loop.poll(3) != 3) return 2308;
    if (fallback.lastArg0 != 72) return 2309;
    if (recvCount() != 5) return 2310;
    return 0;
}

// ---------------------------------------------------------------- case 24

/** A park wakes for any endpoint of the set but receives from the one whose
 * turn it is; when that one is empty the loop takes from the others in turn. */
function testAWakeForAnotherLoopEndpointIsTaken(): i32 {
    const loop = freshLoop();
    if (loop.addEndpoint(SECOND_EP) != 0) return 2401;
    plantOnWait(SECOND_EP, TYPE_OTHER, 0, PEER, 81, 0, 0, 0);
    const msg = loop.receive(0);
    if (msg === null || msg.arg0 != 81 || msg.destination != SECOND_EP) return 2402;
    if (waitCount() != 1) return 2403;
    /* A timed park that finds nothing gives up without a second wait. */
    if (loop.receive(5) !== null) return 2404;
    if (timeoutWaitCount() != 1 || lastTimeoutMs() != 5) return 2405;
    return 0;
}

// ---------------------------------------------------------------- case 25

/** The park receives from the loop endpoint whose turn it is, not always from
 * the receiver: with both endpoints busy, one-message polls alternate between
 * them, each in one receive host call, so a busy receiver cannot starve an
 * added endpoint. */
function testTheParkTakesTurns(): i32 {
    const loop = freshLoop();
    if (loop.addEndpoint(SECOND_EP) != 0) return 2501;
    const typed = new Recorder();
    loop.register(TYPE_NOTIFY, typed);
    for (let i = 0; i < 2; ++i) {
        plant(SELF, TYPE_NOTIFY, 0, PEER, 10 + i, 0, 0, 0);
        plant(SECOND_EP, TYPE_NOTIFY, 0, PEER, 20 + i, 0, 0, 0);
    }
    for (let i = 0; i < 4; ++i) {
        const before = recvCount();
        if (loop.poll(1) != 1) return 2502;
        if (recvCount() - before != 1) return 2503;
        const expected = i % 2 == 0 ? SELF : SECOND_EP;
        if (typed.lastDestination != expected) return 2504;
    }
    return 0;
}

// ------------------------------------------------- server hangups (#798)

/* abi/opcodes.yaml system band; the kernel's hangup comes from no endpoint. */
const HANGUP: i32 = 0xff03;
const ENDPOINT_NONE: i32 = -1;

/**
 * Regression: #798 -- the AS IpcFuture followed no server: a server that ended
 * with a request outstanding left the future pending forever. Its hangup
 * rejects the futures addressed to it with WASMOS_PEER_GONE, leaves another
 * server's future pending, and still reaches the owner's HANGUP handler (#155).
 */
function testAServersHangupRejectsItsFuture(): i32 {
    const loop = freshLoop();
    const hangups = new Recorder();
    loop.register(HANGUP, hangups);
    const first = new IpcFuture(null);
    const second = new IpcFuture(null);
    const firstFuture = first.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    const secondFuture = second.send(loop, OTHER_PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (firstFuture === null || secondFuture === null) return 2601;
    plant(SELF, HANGUP, 0, ENDPOINT_NONE, PEER, 0x77, 0, 0);
    loop.poll(1);
    if (firstFuture.state != FutureState.Failed) return 2602;
    if (firstFuture.status != WASMOS_PEER_GONE) return 2603;
    if (first.active) return 2604;
    if (secondFuture.state != FutureState.Pending) return 2605;
    if (hangups.calls != 1 || hangups.lastArg0 != PEER) return 2606;
    return 0;
}

/**
 * Regression: #798 -- a server that ends before it ever answered owes the reply
 * endpoint no hangup of its own, so IpcFuture awaits the destination before
 * every send; a destination with no owner left rejects the future with
 * WASMOS_PEER_GONE and nothing is sent.
 */
function testASendAwaitsItsDestination(): i32 {
    const loop = freshLoop();
    const operation = new IpcFuture(null);
    if (operation.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0) === null) return 2701;
    if (awaits(SELF, PEER) != 1) return 2702;
    operation.cancel(WASMOS_ERR_LIBSYS_BAD_ARGS);

    peerAwaitRc(WASMOS_NOENT);
    const sends = sendCount();
    operation.init(null);
    const future = operation.send(loop, OTHER_PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    peerAwaitRc(0);
    if (future === null) return 2703;
    if (future.state != FutureState.Failed || future.status != WASMOS_PEER_GONE) return 2704;
    if (sendCount() != sends || operation.active) return 2705;
    return 0;
}

/**
 * Asks for the same request again on its first reply and answers
 * IPC_FUTURE_RESENT; accepts the reply after that. With `resend` false it
 * answers RESENT without sending anything.
 */
class ResendOnce extends ReplyStatus {
    operation: IpcFuture | null = null;
    loop: EventLoop | null = null;
    replies: i32 = 0;
    constructor(public resend: bool) {
        super();
    }
    call(reply: IpcMessage): i32 {
        this.replies++;
        if (this.replies > 1) return 0;
        if (this.resend) {
            const operation = <IpcFuture>this.operation;
            if (operation.send(<EventLoop>this.loop, PEER, SELF, TYPE_REQ, 2, 0, 0, 0) === null) {
                return WASMOS_ERR_LIBSYS_BAD_ARGS;
            }
        }
        return IPC_FUTURE_RESENT;
    }
}

/**
 * A reply status that sends on the same record again and answers
 * IPC_FUTURE_RESENT keeps the future waiting for the next reply, as the C
 * bridge's WASMOS_SYS_IPC_FUTURE_RESENT does (doc 32 §51); RESENT with nothing
 * sent rejects, since nothing would settle the future otherwise.
 */
function testAResentRequestKeepsTheFutureWaiting(): i32 {
    const loop = freshLoop();
    const status = new ResendOnce(true);
    const operation = new IpcFuture(status);
    status.operation = operation;
    status.loop = loop;
    const future = operation.send(loop, PEER, SELF, TYPE_REQ, 1, 0, 0, 0);
    if (future === null) return 2751;
    const first = operation.requestId;
    plant(SELF, TYPE_RESP, first, PEER, 0, 0, 0, 0);
    if (loop.poll(2) != 1) return 2752;
    if (future.state != FutureState.Pending || !operation.active) return 2753;
    if (operation.requestId == first) return 2754;
    plant(SELF, TYPE_RESP, operation.requestId, PEER, 5, 0, 0, 0);
    if (loop.poll(2) != 1) return 2755;
    if (future.state != FutureState.Ready || operation.reply.arg0 != 5) return 2756;

    const idle = new ResendOnce(false);
    const lone = new IpcFuture(idle);
    const rejected = lone.send(loop, PEER, SELF, TYPE_REQ, 0, 0, 0, 0);
    if (rejected === null) return 2757;
    plant(SELF, TYPE_RESP, lone.requestId, PEER, 0, 0, 0, 0);
    if (loop.poll(2) != 1) return 2758;
    if (rejected.state != FutureState.Failed) return 2759;
    if (rejected.status != WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS) return 2760;
    return 0;
}

// ----------------------------------------- doorbells, timers, hooks (doc 33)

/** A notification endpoint of this process, added to the loop as a doorbell. */
const BELL: i32 = 40;

/* The order callbacks ran in, one character each. */
let order: string = "";

/** Records each run under its mark. */
class Mark extends OnLoopEvent {
    calls: i32 = 0;
    constructor(public mark: string) {
        super();
    }
    call(): void {
        this.calls++;
        order += this.mark;
    }
}

class MarkHangup extends HangupHook {
    constructor(public mark: string) {
        super();
    }
    call(msg: IpcMessage): void {
        if (msg.type == HANGUP) order += this.mark;
    }
}

class MarkHandler extends OnMessage {
    call(msg: IpcMessage): void {
        if (msg.type == HANGUP) order += "H";
    }
}

/** Records each run and the waits made before it. */
class MarkPark extends ParkHook {
    calls: i32 = 0;
    sawWaits: i32 = -1;
    constructor(public mark: string) {
        super();
    }
    call(): void {
        this.calls++;
        this.sawWaits = waitCount();
        order += this.mark;
    }
}

/**
 * Every poll takes every doorbell, also when a message is delivered: a sender
 * that keeps the queue non-empty cannot hide a raised doorbell. A doorbell wake
 * delivers nothing and is not a timeout.
 */
function testDoorbellsAreTakenOnEveryPoll(): i32 {
    const loop = freshLoop();
    order = "";
    const bell = new Mark("b");
    const handler = new Recorder();
    loop.setDefault(handler);
    if (loop.addDoorbell(BELL, bell) != 0) return 2801;
    if (loop.addDoorbell(BELL, bell) != WASMOS_INVAL) return 2802;
    if (loop.addEndpoint(BELL) != WASMOS_INVAL) return 2803;
    for (let round = 1; round <= 3; ++round) {
        plant(SELF, TYPE_NOTIFY, 0, PEER, round, 0, 0, 0);
        plant(SELF, TYPE_NOTIFY, 0, PEER, round, 0, 0, 0);
        ring(BELL);
        if (loop.poll(1) != 1) return 2804;
        if (bell.calls != round) return 2805;
    }
    if (pending(SELF) != 3) return 2806;
    ringOnWait(BELL);
    loop.poll(8);
    loop.poll(1); /* empties SELF, then a doorbell wake */
    if (handler.calls != 6) return 2807;
    if (bell.calls != 4) return 2808;
    if (loop.addDoorbell(BELL + 1, bell) != 0) return 2809;
    if (loop.addDoorbell(BELL + 2, bell) != WASMOS_FULL) return 2810;
    return 0;
}

/**
 * Timers fire in deadline order across the tick counter's wrap; a park is
 * bounded by the earliest one; a cancelled timer never fires; a due timer is
 * not waited for.
 */
function testTimersFireInDeadlineOrder(): i32 {
    const loop = freshLoop();
    order = "";
    setTicks(0xfffffff0);
    const late = new Timer();
    const early = new Timer();
    const middle = new Timer();
    const cancelled = new Timer();
    if (loop.addTimer(late, 100, new Mark("l")) != 0) return 2901;
    if (loop.addTimer(early, 20, new Mark("e")) != 0) return 2902;
    if (loop.addTimer(cancelled, 40, new Mark("x")) != 0) return 2903;
    if (loop.addTimer(middle, 60, new Mark("m")) != 0) return 2904;
    if (loop.addTimer(late, -1, new Mark("l")) != WASMOS_ERR_LIBSYS_BAD_ARGS) return 2905;
    loop.cancelTimer(cancelled);
    loop.poll(1);
    if (lastTimeoutMs() != 20) return 2906;
    loop.poll(1);
    if (lastTimeoutMs() != 40) return 2907;
    loop.poll(1);
    if (order != "eml") return 2908;
    if (cancelled.armed || late.armed) return 2909;
    const waits = waitCount();
    if (loop.addTimer(early, 0, new Mark("z")) != 0) return 2910;
    loop.poll(1);
    if (order != "emlz" || waitCount() != waits) return 2911;
    return 0;
}

/** Two hangup hooks and the app's handler all see one hangup, hooks first. */
function testHangupHooksAndTheHandlerSeeOneHangup(): i32 {
    const loop = freshLoop();
    order = "";
    const one = new MarkHangup("1");
    const two = new MarkHangup("2");
    loop.register(HANGUP, new MarkHandler());
    loop.addHangupHook(one);
    loop.addHangupHook(two);
    loop.addHangupHook(one);
    plant(SELF, HANGUP, 0, ENDPOINT_NONE, PEER, 0x77, 0, 0);
    if (loop.poll(1) != 1) return 3001;
    if (order != "12H") return 3002;
    loop.removeHangupHook(one);
    plant(SELF, HANGUP, 0, ENDPOINT_NONE, PEER, 0x77, 0, 0);
    loop.poll(1);
    if (order != "12H2H") return 3003;
    return 0;
}

/** Pre-park hooks run immediately before every park, and not when the poll
 * does not park. */
function testParkHooksRunBeforeEveryPark(): i32 {
    const loop = freshLoop();
    order = "";
    const first = new MarkPark("p");
    const second = new MarkPark("q");
    loop.addParkHook(first);
    loop.addParkHook(second);
    for (let round = 1; round <= 3; ++round) {
        loop.poll(1);
        if (first.calls != round || second.calls != round) return 3101;
        if (first.sawWaits != round - 1) return 3102;
    }
    if (order != "pqpqpq") return 3103;
    loop.addTimer(new Timer(), 0, new Mark("t"));
    loop.poll(1);
    if (first.calls != 3 || order != "pqpqpqt") return 3104;
    loop.removeParkHook(second);
    loop.poll(1);
    if (first.calls != 4 || second.calls != 3) return 3105;
    return 0;
}

/** A pre-park hook that arms one timer on its loop, once. The case arms whole
 * numbers of ticks at SCHED_TICK_HZ (250), so the park's bound is exact. */
class ArmTimerPark extends ParkHook {
    calls: i32 = 0;
    timer: Timer = new Timer();
    constructor(
        public loop: EventLoop,
        public ms: i32,
    ) {
        super();
    }
    call(): void {
        this.calls++;
        if (!this.timer.armed && this.ms >= 0) {
            this.loop.addTimer(this.timer, this.ms, new Mark("t"));
            this.ms = -1;
        }
    }
}

/**
 * Regression: #1108 -- the park's bound was computed before the pre-park hooks
 * ran, so a timer a hook armed did not bound the park it ran for. It bounds
 * that park, beating a later timeout; one already due means no park.
 */
function testATimerAParkHookArmsBoundsThePark(): i32 {
    let loop = freshLoop();
    order = "";
    let hook = new ArmTimerPark(loop, 40);
    loop.addParkHook(hook);
    const timedBefore = timeoutWaitCount();
    loop.poll(1);
    if (hook.calls != 1) return 3201;
    if (timeoutWaitCount() != timedBefore + 1 || lastTimeoutMs() != 40) return 3202;
    if (order != "t") return 3203;

    loop = freshLoop();
    order = "";
    hook = new ArmTimerPark(loop, 20);
    loop.addParkHook(hook);
    loop.pollTimeout(1, 1000);
    if (lastTimeoutMs() != 20 || order != "t") return 3204;

    loop = freshLoop();
    order = "";
    hook = new ArmTimerPark(loop, 0);
    loop.addParkHook(hook);
    const waits = waitCount();
    loop.poll(1);
    if (hook.calls != 1 || waitCount() != waits) return 3205;
    if (order != "t") return 3206;
    return 0;
}

/**
 * drain runs the due timers, takes every doorbell and dispatches what is
 * already queued, up to its budget, without parking and without running the
 * pre-park hooks; with nothing queued it returns 0 at once.
 */
function testDrainDispatchesWithoutParking(): i32 {
    const loop = freshLoop();
    order = "";
    const handler = new Recorder();
    loop.setDefault(handler);
    const bell = new Mark("b");
    const park = new MarkPark("p");
    if (loop.addDoorbell(BELL, bell) != 0) return 3301;
    loop.addParkHook(park);
    const timer = new Timer();
    loop.addTimer(timer, 0, new Mark("t"));
    plant(SELF, TYPE_NOTIFY, 0, PEER, 1, 0, 0, 0);
    plant(SELF, TYPE_NOTIFY, 0, PEER, 2, 0, 0, 0);
    plant(SELF, TYPE_NOTIFY, 0, PEER, 3, 0, 0, 0);
    ring(BELL);
    if (loop.drain(2) != 2) return 3302;
    if (handler.calls != 2 || pending(SELF) != 1) return 3303;
    if (order != "tb" || bell.calls != 1) return 3304;
    if (loop.drain(8) != 1 || handler.calls != 3) return 3305;
    if (loop.drain(8) != 0) return 3306;
    if (waitCount() != 0 || park.calls != 0) return 3307;
    return 0;
}

export function runTests(): i32 {
    /* Randomized order: a case that leaks state must not be able to make
     * its neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    const cases: StaticArray<TestCase> = [
        testNothingIsDiscarded,
        testIntentBeatsHandler,
        testIntentTable,
        testCancelAndExplicitRequestIds,
        testSlotFreedBeforeCallback,
        testIpcFuture,
        testIpcFutureFailureAndCancel,
        testPollBlocksInsteadOfSpinning,
        testReentrantPollIsRefused,
        testInitClearsState,
        testPollTimeout,
        testAwaitFuture,
        testReceive,
        testDeferralBackpressure,
        testReceiveCannotPark,
        testMessageFuture,
        testArmingTwiceKeepsTheWaiter,
        testBurstServesEveryMessageOnce,
        testHealthProbeIsAnswered,
        testAnotherPeersIdIsNotTheReply,
        testAStrandedCoroutineIsAFailure,
        testAnAddedEndpointIsTakenFrom,
        testAMessageArrivesWholeInOneHostCall,
        testAWakeForAnotherLoopEndpointIsTaken,
        testTheParkTakesTurns,
        testRequestIdsStayPositive,
        testAServersHangupRejectsItsFuture,
        testASendAwaitsItsDestination,
        testAResentRequestKeepsTheFutureWaiting,
        testDoorbellsAreTakenOnEveryPoll,
        testTimersFireInDeadlineOrder,
        testHangupHooksAndTheHandlerSeeOneHangup,
        testParkHooksRunBeforeEveryPark,
        testATimerAParkHookArmsBoundsThePark,
        testDrainDispatchesWithoutParking,
    ];
    return runShuffled(cases);
}

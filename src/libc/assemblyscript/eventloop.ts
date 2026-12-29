/* eventloop.ts - non-blocking IPC demultiplexer and future bridge for AS guests.
 *
 * The AssemblyScript port of the C event loop in
 * src/libsys/wasm/include/wasmos/libsys.h and the future bridge in
 * src/libsys/wasm/ipc_future_wasm.c. Same reason as coroutine.ts: `asc` has no
 * external linking, so AS cannot compile those in and needs a port.
 *
 * Why a loop rather than ipc.call in wasmos.ts: that primitive sends and then
 * receives until the matching request id turns up, SILENTLY DISCARDING
 * every other message that arrives meanwhile. For a driver that is data loss --
 * a client request landing during a registration handshake is dropped, and the
 * client waits for a reply that never comes. A loop demultiplexes instead:
 * replies settle the future that asked for them, everything else reaches a
 * handler, and anything unclaimed is held for receive().
 *
 * Blocking. poll() parks in ipc_select_wait_recv when there is nothing to do,
 * which is a scheduler block, not a spin. It never calls sched_yield in a loop.
 *
 * Ownership, as in coroutine.ts: the runtime (`--runtime minimal`) never
 * collects, so nothing here allocates per message or per request. Callers own
 * and REUSE their IpcFuture records.
 */

import {
    ipc_notification_take,
    ipc_peer_await,
    ipc_select_add,
    ipc_select_create,
    ipc_select_destroy,
    ipc_select_wait_recv,
    ipc_send,
    ipc_try_recv_messages,
    sched_ticks,
} from "./wasmos_imports";
import {Box, Coroutine, Future, FutureState, Promise, Runtime, Task} from "./coroutine";
import {
    WASMOS_ERR_DRIVER_EVENT_LOOP,
    WASMOS_ERR_LIBSYS_BAD_ARGS,
    WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS,
    WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID,
    WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL,
    WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL,
    WASMOS_FULL,
    WASMOS_INVAL,
    WASMOS_NOENT,
    WASMOS_PEER_GONE,
    WASMOS_TIMEOUT,
} from "./wasmos_status";

/* abi/opcodes.yaml, system band. Spelled out because the AS libc stage holds
 * no generated opcode file. */
const WASMOS_IPC_HEALTH_REQ: i32 = 0xff05;
const WASMOS_IPC_HEALTH_RESP: i32 = 0xff85;
const WASMOS_IPC_HANGUP: i32 = 0xff03;
/* abi/constants.yaml WASMOS_SCHED_TICK_HZ: the rate sched_ticks advances at.
 * Spelled out for the same reason. */
const SCHED_TICK_HZ: u64 = 250;

/* One wasmos_ipc_message_t (abi/hostcalls.yaml ipc_recv_messages): eight i32
 * words, type, request_id, arg0..arg3, source, destination. Every receive
 * writes the whole message into RECV_SCRATCH in one host call; readFrom copies
 * it into the loop's record. The scratch is static, so receiving allocates
 * nothing. */
const IPC_MESSAGE_BYTES: i32 = 32;
const RECV_SCRATCH: usize = memory.data(IPC_MESSAGE_BYTES, 4);

/** Matches WASMOS_SYS_INTENT_MAX / WASMOS_SYS_HANDLER_MAX in libsys.h. */
export const INTENT_MAX: i32 = 16;
export const HANDLER_MAX: i32 = 16;
/** Endpoints a loop takes messages from besides its receiver endpoint
 * (addEndpoint): a select set watches at most eight, the receiver being one. */
export const LOOP_EXTRA_ENDPOINTS: i32 = 7;
/** Matches WASMOS_SYS_LOOP_DOORBELLS: doorbells a loop takes (addDoorbell).
 * TODO(#1085): fixed; a third doorbell is refused with WASMOS_FULL. */
export const LOOP_DOORBELLS: i32 = 2;
/* Messages held for receive() when no handler claimed them. Bounded, because a
 * bump allocator cannot grow one; see poll's backpressure note. */
export const DEFERRED_MAX: i32 = 8;

/** One received message. The loop owns one and refills it; see EventLoop.poll. */
export class IpcMessage {
    type: i32 = 0;
    requestId: i32 = 0;
    source: i32 = 0;
    destination: i32 = 0;
    arg0: i32 = 0;
    arg1: i32 = 0;
    arg2: i32 = 0;
    arg3: i32 = 0;

    /** Fill from a wasmos_ipc_message_t at `ptr`. */
    readFrom(ptr: usize): void {
        this.type = load<i32>(ptr, 0);
        this.requestId = load<i32>(ptr, 4);
        this.arg0 = load<i32>(ptr, 8);
        this.arg1 = load<i32>(ptr, 12);
        this.arg2 = load<i32>(ptr, 16);
        this.arg3 = load<i32>(ptr, 20);
        this.source = load<i32>(ptr, 24);
        this.destination = load<i32>(ptr, 28);
    }

    /** Field-by-field copy, so a record can outlive the loop's reused one. */
    copyFrom(other: IpcMessage): void {
        this.type = other.type;
        this.requestId = other.requestId;
        this.source = other.source;
        this.destination = other.destination;
        this.arg0 = other.arg0;
        this.arg1 = other.arg1;
        this.arg2 = other.arg2;
        this.arg3 = other.arg3;
    }
}

/**
 * A message callback. C passes a function pointer plus `void* user`; the
 * subclass instance IS the user data, the same substitution coroutine.ts makes
 * for Task and OnSuccess.
 */
export abstract class OnMessage {
    abstract call(msg: IpcMessage): void;
}

/**
 * Runs instead of an intent's OnMessage when its reply can no longer come: the
 * kernel reported the end of the endpoint the request was sent to
 * (WASMOS_IPC_HANGUP naming it in arg0), and `status` is WASMOS_PEER_GONE.
 * Registered per intent with EventLoop.intentOnReject.
 */
export abstract class OnReject {
    abstract call(status: i32): void;
}

/** Work to do each time the loop goes idle; see EventLoop.idle. */
export abstract class OnIdle {
    abstract call(): void;
}

/**
 * The callback of a doorbell (EventLoop.addDoorbell) or a timer
 * (EventLoop.addTimer). It runs on the poller's stack and must not block.
 */
export abstract class OnLoopEvent {
    abstract call(): void;
}

/**
 * Caller-owned one-shot timer (wasmos_sys_timer_t), armed with
 * EventLoop.addTimer: linked into the loop's deadline-sorted list while armed,
 * unlinked before its callback runs. deadlineTick is a sched_ticks value,
 * compared wrap-safe.
 */
export class Timer {
    next: Timer | null = null;
    deadlineTick: u32 = 0;
    armed: bool = false;
    onExpire: OnLoopEvent | null = null;
}

/**
 * Caller-owned hangup hook (wasmos_sys_hangup_hook_t): call() runs for every
 * WASMOS_IPC_HANGUP the loop delivers, after the intents are released and
 * before the type or default handler. `next` is the loop's.
 */
export abstract class HangupHook {
    next: HangupHook | null = null;
    abstract call(msg: IpcMessage): void;
}

/**
 * Caller-owned pre-park hook (wasmos_sys_park_hook_t): call() runs immediately
 * before every park of the loop, ahead of the park's bound, so a timer it arms
 * bounds that park. `next` is the loop's.
 */
export abstract class ParkHook {
    next: ParkHook | null = null;
    abstract call(): void;
}

/**
 * Decides how a reply settles its future: 0 resolves, negative rejects with
 * that status. Protocol-specific validation lives here so application state
 * machines never observe a reply of the wrong type.
 */
/**
 * Validates an IpcFuture's reply: 0 resolves, a negative status rejects with
 * it, and IPC_FUTURE_RESENT -- answered after sending a request on the same
 * record (IpcFuture.send), the same one again or the next of an exchange --
 * settles nothing and the future waits for the next reply. Any other value,
 * RESENT with no request in flight included, rejects. Mirrors the C bridge's
 * reply_status (wasmos/libsys.h, doc 32 §51).
 */
export abstract class ReplyStatus {
    abstract call(reply: IpcMessage): i32;
}

/** A ReplyStatus answer: a request on the same record is in flight again. */
export const IPC_FUTURE_RESENT: i32 = 1;

class Intent {
    inUse: bool = false;
    requestId: i32 = 0;
    /* The endpoint the request was sent to; only a reply from it resolves the
     * intent, since request ids are unique per sender only (#554). */
    destination: i32 = -1;
    onResolve: OnMessage | null = null;
    /* Null for none: a hangup naming `destination` then releases the intent
     * with no callback. */
    onReject: OnReject | null = null;
}

class Handler {
    inUse: bool = false;
    msgType: i32 = 0;
    onMessage: OnMessage | null = null;
}

/* The status a future rejects with: a negative status is a code and passes
 * through; a non-negative one names no failure and becomes
 * WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS. */
function bridgeStatus(status: i32): i32 {
    return status < 0 ? status : WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS;
}

/**
 * The IPC demultiplexer: a receive endpoint and up to LOOP_EXTRA_ENDPOINTS
 * more (addEndpoint) under one select set, a table of in-flight requests
 * keyed by request id and peer, a table of per-message-type handlers, and a small ring of
 * messages nothing claimed. Bind it with init, drive it with poll or receive.
 */
export class EventLoop {
    /** Endpoint every message is received from; -1 until init binds one. */
    receiverEndpoint: i32 = -1;
    /** Select set watching receiverEndpoint, so poll can block; -1 if unavailable. */
    selectId: i32 = -1;
    /** Next request id intentSend hands out; seeded by init. */
    nextRequestId: i32 = 1;
    /** Runs for every message no typed handler claimed; see setDefault. */
    defaultHandler: OnMessage | null = null;
    /* Reused across poll iterations rather than allocated per message. */
    message: IpcMessage = new IpcMessage();
    /* Set while inside pollTimeout; a nested poll returns 0 instead of
     * overwriting the message its caller is still dispatching. */
    polling: bool = false;
    intents: StaticArray<Intent> = new StaticArray<Intent>(INTENT_MAX);
    handlers: StaticArray<Handler> = new StaticArray<Handler>(HANDLER_MAX);
    /* Settled by the next message nothing else claims, so a coroutine can await
     * one instead of calling receive(). Armed on demand. */
    messageFuture: Future = new Future();
    messagePromise: Promise = new Promise();
    messageRecord: IpcMessage = new IpcMessage();
    messageArmed: bool = false;
    /**
     * Run by the main pump whenever the loop goes idle, with the idle wait
     * bounded by idleIntervalMs. This is what a driver whose device events do
     * NOT arrive as IPC uses to service the hardware: a park per interval
     * rather than a spin. Left unset, the pump parks indefinitely.
     */
    idle: OnIdle | null = null;
    idleIntervalMs: i32 = 0;
    /* Ring of messages nothing claimed, waiting for receive(). */
    deferred: StaticArray<IpcMessage> = new StaticArray<IpcMessage>(DEFERRED_MAX);
    deferredHead: i32 = 0;
    deferredCount: i32 = 0;
    /* Endpoints added with addEndpoint, and where the next take starts (round
     * robin, so one busy endpoint cannot starve the others). */
    extraEndpoints: StaticArray<i32> = new StaticArray<i32>(LOOP_EXTRA_ENDPOINTS);
    extraCount: i32 = 0;
    takeCursor: i32 = 0;
    /* Doorbells added with addDoorbell, doorbellCount of them, each taken on
     * every poll; armed timers, earliest deadline first; hangup and pre-park
     * hooks in the order they were added. */
    doorbellEndpoints: StaticArray<i32> = new StaticArray<i32>(LOOP_DOORBELLS);
    doorbellCallbacks: StaticArray<OnLoopEvent | null> = new StaticArray<OnLoopEvent | null>(
        LOOP_DOORBELLS,
    );
    doorbellCount: i32 = 0;
    timers: Timer | null = null;
    hangupHooks: HangupHook | null = null;
    parkHooks: ParkHook | null = null;

    constructor() {
        for (let i = 0; i < INTENT_MAX; ++i) unchecked((this.intents[i] = new Intent()));
        for (let i = 0; i < HANDLER_MAX; ++i) unchecked((this.handlers[i] = new Handler()));
        for (let i = 0; i < DEFERRED_MAX; ++i) unchecked((this.deferred[i] = new IpcMessage()));
    }

    /**
     * Bind to `receiverEndpoint` and seed request ids at `requestIdBase`.
     * Bases must not overlap between loops in one process, since a request id
     * is what routes a reply back to the intent that asked for it.
     */
    init(receiverEndpoint: i32, requestIdBase: i32): void {
        this.receiverEndpoint = receiverEndpoint;
        this.nextRequestId = requestIdBase;
        this.defaultHandler = null;
        this.polling = false;
        this.deferredHead = 0;
        this.deferredCount = 0;
        this.messageArmed = false;
        this.idle = null;
        this.idleIntervalMs = 0;
        this.extraCount = 0;
        this.takeCursor = 0;
        this.doorbellCount = 0;
        this.timers = null;
        this.hangupHooks = null;
        this.parkHooks = null;
        this.selectId = -1;
        if (receiverEndpoint >= 0) {
            const sel = ipc_select_create();
            if (sel > 0) {
                if (ipc_select_add(sel, receiverEndpoint) == 0) {
                    this.selectId = sel;
                } else {
                    ipc_select_destroy(sel);
                }
            }
        }
        for (let i = 0; i < INTENT_MAX; ++i) {
            const intent = unchecked(this.intents[i]);
            intent.inUse = false;
            intent.requestId = 0;
            intent.onResolve = null;
            intent.onReject = null;
        }
        for (let i = 0; i < HANDLER_MAX; ++i) {
            const handler = unchecked(this.handlers[i]);
            handler.inUse = false;
            handler.msgType = 0;
            handler.onMessage = null;
        }
    }

    /** Handles every message no typed handler claimed. */
    setDefault(onMessage: OnMessage): i32 {
        this.defaultHandler = onMessage;
        return 0;
    }

    /** Register (or replace) the handler for `msgType`. Returns 0, or
     * WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL when every slot holds another type. */
    register(msgType: i32, onMessage: OnMessage): i32 {
        for (let i = 0; i < HANDLER_MAX; ++i) {
            const handler = unchecked(this.handlers[i]);
            if (handler.inUse && handler.msgType == msgType) {
                handler.onMessage = onMessage;
                return 0;
            }
        }
        for (let i = 0; i < HANDLER_MAX; ++i) {
            const handler = unchecked(this.handlers[i]);
            if (!handler.inUse) {
                handler.inUse = true;
                handler.msgType = msgType;
                handler.onMessage = onMessage;
                return 0;
            }
        }
        return WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL;
    }

    private claimIntent(requestId: i32, destination: i32, onResolve: OnMessage): i32 {
        for (let i = 0; i < INTENT_MAX; ++i) {
            const intent = unchecked(this.intents[i]);
            if (!intent.inUse) {
                intent.inUse = true;
                intent.requestId = requestId;
                intent.destination = destination;
                intent.onResolve = onResolve;
                intent.onReject = null;
                return i;
            }
        }
        return -1;
    }

    private releaseIntent(index: i32): void {
        const intent = unchecked(this.intents[index]);
        intent.inUse = false;
        intent.requestId = 0;
        intent.destination = -1;
        intent.onResolve = null;
        intent.onReject = null;
    }

    /**
     * Send a request and route its reply -- the message carrying its request
     * id from `destinationEndpoint` -- to `onResolve`. Returns the allocated
     * request id, WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL, or the status of a send
     * that failed; on a failure no slot is held.
     */
    intentSend(
        destinationEndpoint: i32,
        sourceEndpoint: i32,
        type: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
        onResolve: OnMessage,
    ): i32 {
        // Ids stay positive, as intentCancel requires: the id after
        // i32.MAX_VALUE is 1, and a counter at 0 or below hands out 1
        // (wasmos_sys_intent_send's rule).
        const requestId = this.nextRequestId > 0 ? this.nextRequestId : 1;
        this.nextRequestId = requestId == i32.MAX_VALUE ? 1 : requestId + 1;
        const index = this.claimIntent(requestId, destinationEndpoint, onResolve);
        if (index < 0) return WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL;
        const rc = ipc_send(
            destinationEndpoint,
            sourceEndpoint,
            type,
            requestId,
            arg0,
            arg1,
            arg2,
            arg3,
        );
        if (rc != 0) {
            this.releaseIntent(index);
            return rc;
        }
        return requestId;
    }

    /**
     * As intentSend, but for a protocol that dictates the request id. A live
     * intent already holding that id is refused rather than shadowed, since two
     * intents on one id would make the reply route ambiguous. Returns 0;
     * WASMOS_ERR_LIBSYS_BAD_ARGS for a non-positive id,
     * WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID, WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL,
     * or the status of a send that failed.
     */
    intentSendWithRequestId(
        destinationEndpoint: i32,
        sourceEndpoint: i32,
        requestId: i32,
        type: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
        onResolve: OnMessage,
    ): i32 {
        if (requestId <= 0) return WASMOS_ERR_LIBSYS_BAD_ARGS;
        for (let i = 0; i < INTENT_MAX; ++i) {
            const intent = unchecked(this.intents[i]);
            if (intent.inUse && intent.requestId == requestId) {
                return WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID;
            }
        }
        const index = this.claimIntent(requestId, destinationEndpoint, onResolve);
        if (index < 0) return WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL;
        const rc = ipc_send(
            destinationEndpoint,
            sourceEndpoint,
            type,
            requestId,
            arg0,
            arg1,
            arg2,
            arg3,
        );
        if (rc != 0) {
            this.releaseIntent(index);
            return rc;
        }
        return 0;
    }

    /**
     * Stop tracking `requestId`. Only local tracking stops: the peer may still
     * reply, and that late reply is then dispatched as an ordinary message.
     */
    intentCancel(requestId: i32): void {
        if (requestId <= 0) return;
        for (let i = 0; i < INTENT_MAX; ++i) {
            const intent = unchecked(this.intents[i]);
            if (intent.inUse && intent.requestId == requestId) {
                this.releaseIntent(i);
                return;
            }
        }
    }

    /**
     * Give the pending intent `requestId` a reject callback: it runs, with
     * WASMOS_PEER_GONE, instead of its OnMessage when the kernel reports the
     * end of the endpoint the request was sent to. Call it right after the
     * send, before the loop is polled again. Returns 0,
     * WASMOS_ERR_LIBSYS_BAD_ARGS for a non-positive id, or WASMOS_NOENT for an
     * id that is not pending.
     */
    intentOnReject(requestId: i32, onReject: OnReject): i32 {
        if (requestId <= 0) return WASMOS_ERR_LIBSYS_BAD_ARGS;
        for (let i = 0; i < INTENT_MAX; ++i) {
            const intent = unchecked(this.intents[i]);
            if (intent.inUse && intent.requestId == requestId) {
                intent.onReject = onReject;
                return 0;
            }
        }
        return WASMOS_NOENT;
    }

    /* Release every intent whose request went to `dead`, the endpoint a
     * WASMOS_IPC_HANGUP names in arg0: its reply can no longer come. Each slot
     * is freed before its reject callback runs, so the callback may send
     * again. */
    private rejectPeer(dead: i32): void {
        for (let i = 0; i < INTENT_MAX; ++i) {
            const intent = unchecked(this.intents[i]);
            if (!intent.inUse || intent.destination != dead) continue;
            const callback = intent.onReject;
            this.releaseIntent(i);
            if (callback !== null) callback.call(WASMOS_PEER_GONE);
        }
    }

    /**
     * Take messages from `endpoint` as well: it joins the loop's select set,
     * poll parks until any of the loop's endpoints has a message, and a handler
     * tells them apart by msg.destination; an intent's reply is matched as
     * always. A select set has no removal, so an endpoint stays with the loop.
     * Returns 0, WASMOS_INVAL for a negative or repeated endpoint, WASMOS_FULL
     * past LOOP_EXTRA_ENDPOINTS, WASMOS_NOENT without a select set, or the
     * select_add failure.
     */
    addEndpoint(endpoint: i32): i32 {
        if (endpoint < 0 || endpoint == this.receiverEndpoint) return WASMOS_INVAL;
        for (let i = 0; i < this.extraCount; ++i) {
            if (unchecked(this.extraEndpoints[i]) == endpoint) return WASMOS_INVAL;
        }
        for (let i = 0; i < this.doorbellCount; ++i) {
            if (unchecked(this.doorbellEndpoints[i]) == endpoint) return WASMOS_INVAL;
        }
        if (this.extraCount >= LOOP_EXTRA_ENDPOINTS) return WASMOS_FULL;
        if (this.selectId <= 0) return WASMOS_NOENT;
        const rc = ipc_select_add(this.selectId, endpoint);
        if (rc != 0) return rc < 0 ? rc : WASMOS_INVAL;
        unchecked((this.extraEndpoints[this.extraCount] = endpoint));
        this.extraCount++;
        return 0;
    }

    /**
     * Take the doorbell `endpoint`, a notification endpoint this process owns
     * (ipc_notification_create): it joins the select set, so a park returns
     * when it is raised, and every poll takes it (ipc_notification_take) and
     * runs `onRing` when it was raised, whether or not a message was delivered
     * too. It is never received from. Returns 0, WASMOS_INVAL for a negative
     * endpoint or one the loop already takes from, WASMOS_FULL past
     * LOOP_DOORBELLS, WASMOS_NOENT without a select set, or the select_add
     * failure.
     */
    addDoorbell(endpoint: i32, onRing: OnLoopEvent): i32 {
        if (endpoint < 0 || endpoint == this.receiverEndpoint) return WASMOS_INVAL;
        for (let i = 0; i < this.extraCount; ++i) {
            if (unchecked(this.extraEndpoints[i]) == endpoint) return WASMOS_INVAL;
        }
        for (let i = 0; i < this.doorbellCount; ++i) {
            if (unchecked(this.doorbellEndpoints[i]) == endpoint) return WASMOS_INVAL;
        }
        if (this.doorbellCount >= LOOP_DOORBELLS) return WASMOS_FULL;
        if (this.selectId <= 0) return WASMOS_NOENT;
        const rc = ipc_select_add(this.selectId, endpoint);
        if (rc != 0) return rc < 0 ? rc : WASMOS_INVAL;
        unchecked((this.doorbellEndpoints[this.doorbellCount] = endpoint));
        unchecked((this.doorbellCallbacks[this.doorbellCount] = onRing));
        this.doorbellCount++;
        return 0;
    }

    /* Take every doorbell and run the callback of each raised one. */
    private takeDoorbells(): void {
        for (let i = 0; i < this.doorbellCount; ++i) {
            if (ipc_notification_take(unchecked(this.doorbellEndpoints[i])) > 0) {
                const callback = unchecked(this.doorbellCallbacks[i]);
                if (callback !== null) callback.call();
            }
        }
    }

    /**
     * Arm `timer` to run `onExpire` once, `deadlineMs` milliseconds from now in
     * scheduler ticks, rounding up; an armed timer is re-armed. A park is
     * bounded by the earliest timer, and a poll runs every expired timer after
     * its wait, before it dispatches. Returns 0, or WASMOS_ERR_LIBSYS_BAD_ARGS
     * for a negative deadlineMs.
     */
    addTimer(timer: Timer, deadlineMs: i32, onExpire: OnLoopEvent): i32 {
        if (deadlineMs < 0) return WASMOS_ERR_LIBSYS_BAD_ARGS;
        this.cancelTimer(timer);
        const ticks = <u32>((<u64>deadlineMs * SCHED_TICK_HZ + 999) / 1000);
        timer.deadlineTick = <u32>sched_ticks() + ticks;
        timer.onExpire = onExpire;
        timer.armed = true;
        /* After every timer due no later than this one: equal deadlines run in
         * the order they were armed. */
        let prev: Timer | null = null;
        let cur = this.timers;
        while (cur !== null && <i32>(cur.deadlineTick - timer.deadlineTick) <= 0) {
            prev = cur;
            cur = cur.next;
        }
        timer.next = cur;
        if (prev === null) this.timers = timer;
        else prev.next = timer;
        return 0;
    }

    /** Unlink `timer` if it is armed on this loop; otherwise a no-op. */
    cancelTimer(timer: Timer): void {
        let prev: Timer | null = null;
        let cur = this.timers;
        while (cur !== null) {
            if (cur === timer) {
                if (prev === null) this.timers = cur.next;
                else prev.next = cur.next;
                break;
            }
            prev = cur;
            cur = cur.next;
        }
        timer.next = null;
        timer.armed = false;
    }

    /* Run every expired timer, earliest first, each unlinked before its
     * callback runs. */
    private runTimers(): void {
        if (this.timers === null) return;
        const now = <u32>sched_ticks();
        while (this.timers !== null) {
            const timer = <Timer>this.timers;
            if (<i32>(now - timer.deadlineTick) < 0) break;
            this.timers = timer.next;
            timer.next = null;
            timer.armed = false;
            const callback = timer.onExpire;
            if (callback !== null) callback.call();
        }
    }

    /**
     * Add `hook`: it runs for every hangup the loop delivers, after the intents
     * are released and before the type or default handler, in the order hooks
     * were added. Adding a hook already on the list changes nothing. Returns 0.
     */
    addHangupHook(hook: HangupHook): i32 {
        let cur = this.hangupHooks;
        if (cur === null) {
            hook.next = null;
            this.hangupHooks = hook;
            return 0;
        }
        while (true) {
            if (cur === hook) return 0;
            const next = (<HangupHook>cur).next;
            if (next === null) break;
            cur = next;
        }
        hook.next = null;
        (<HangupHook>cur).next = hook;
        return 0;
    }

    /** Remove `hook` from the hangup hooks; one not on the list is left alone. */
    removeHangupHook(hook: HangupHook): void {
        let prev: HangupHook | null = null;
        let cur = this.hangupHooks;
        while (cur !== null) {
            if (cur === hook) {
                if (prev === null) this.hangupHooks = cur.next;
                else prev.next = cur.next;
                hook.next = null;
                return;
            }
            prev = cur;
            cur = cur.next;
        }
    }

    /**
     * Add `hook`: it runs immediately before every park of the loop, ahead of
     * the park's bound, in the order hooks were added. A hook may remove
     * itself from call(), never another hook: the pass reads the next hook
     * before it runs one, so removing a later hook cuts the pass short.
     * Adding a hook already on the list changes nothing. Returns 0.
     */
    addParkHook(hook: ParkHook): i32 {
        let cur = this.parkHooks;
        if (cur === null) {
            hook.next = null;
            this.parkHooks = hook;
            return 0;
        }
        while (true) {
            if (cur === hook) return 0;
            const next = (<ParkHook>cur).next;
            if (next === null) break;
            cur = next;
        }
        hook.next = null;
        (<ParkHook>cur).next = hook;
        return 0;
    }

    /** Remove `hook` from the pre-park hooks; one not on the list is left alone. */
    removeParkHook(hook: ParkHook): void {
        let prev: ParkHook | null = null;
        let cur = this.parkHooks;
        while (cur !== null) {
            if (cur === hook) {
                if (prev === null) this.parkHooks = cur.next;
                else prev.next = cur.next;
                hook.next = null;
                return;
            }
            prev = cur;
            cur = cur.next;
        }
    }

    /* How long the next park may last (0 = unbounded): the earliest timer or
     * `timeoutMs`, whichever is sooner; -1 when a timer is already due, so the
     * poll must not park. */
    private parkTimeout(timeoutMs: i32): i32 {
        let timeout = timeoutMs > 0 ? timeoutMs : 0;
        const first = this.timers;
        if (first === null) return timeout;
        const left = <i32>(first.deadlineTick - <u32>sched_ticks());
        if (left <= 0) return -1;
        /* Rounded up: the kernel rounds the milliseconds back up to whole
         * ticks, so the wait never ends before the timer's tick. */
        let ms = (<u64>left * 1000 + SCHED_TICK_HZ - 1) / SCHED_TICK_HZ;
        if (ms > 0x7fffffff) ms = 0x7fffffff;
        if (timeout == 0 || <i32>ms < timeout) timeout = <i32>ms;
        return timeout;
    }

    /* The loop endpoint at `slot`: 0 is the receiver, the rest the extras in
     * the order addEndpoint took them. */
    private endpointAt(slot: i32): i32 {
        return slot == 0 ? this.receiverEndpoint : unchecked(this.extraEndpoints[slot - 1]);
    }

    /* Read the next queued message from one of the loop's endpoints into the
     * loop's record, one host call per endpoint tried, starting after the
     * endpoint the previous take used. An endpoint whose receive is refused
     * (one destroyed after it joined the loop) is passed over. */
    private take(): bool {
        const count = 1 + this.extraCount;
        for (let k = 0; k < count; ++k) {
            const slot = (this.takeCursor + k) % count;
            const endpoint = this.endpointAt(slot);
            if (
                endpoint < 0 ||
                ipc_try_recv_messages(endpoint, <i32>RECV_SCRATCH, IPC_MESSAGE_BYTES) <= 0
            ) {
                continue;
            }
            this.message.readFrom(RECV_SCRATCH);
            this.takeCursor = (slot + 1) % count;
            return true;
        }
        return false;
    }

    /* Run every pre-park hook in registration order. A hook may remove
     * itself, never another hook (addParkHook): the next one is read before
     * it runs. */
    private runParkHooks(): void {
        let hook = this.parkHooks;
        while (hook !== null) {
            const next = hook.next;
            hook.call();
            hook = next;
        }
    }

    /* Park on the loop's select set and receive from the endpoint whose turn
     * it is, in one host call whether the message was already queued or
     * arrives during the park (ipc_select_wait_recv), as the C loop's
     * wasmos_sys_event_loop_park does. `timeoutMs` 0 parks without a bound.
     * Any outcome but a message or a timeout -- a wake for a doorbell or
     * another endpoint of the set, a failed wait, a refused receive -- takes
     * from the loop's endpoints in turn. False when that finds nothing of the
     * loop's, as for a wake for an endpoint the caller added to the set
     * itself, whose message stays queued for the caller. */
    private park(timeoutMs: i32): bool {
        const count = 1 + this.extraCount;
        const slot = this.takeCursor % count;
        const rc = ipc_select_wait_recv(
            this.selectId,
            this.endpointAt(slot),
            <i32>RECV_SCRATCH,
            IPC_MESSAGE_BYTES,
            timeoutMs > 0 ? timeoutMs : 0,
        );
        if (rc > 0) {
            this.message.readFrom(RECV_SCRATCH);
            this.takeCursor = (slot + 1) % count;
            return true;
        }
        return rc != WASMOS_TIMEOUT && this.take();
    }

    private dispatch(msg: IpcMessage): void {
        /* A liveness probe is answered by the loop itself, ahead of the
         * intents: its request id is the prober's and may equal one of ours.
         * The answer means this loop is turning; no handler sees the probe. */
        if (msg.type == WASMOS_IPC_HEALTH_REQ) {
            /* From the endpoint that was probed: any of the loop's. */
            ipc_send(
                msg.source,
                msg.destination,
                WASMOS_IPC_HEALTH_RESP,
                msg.requestId,
                0,
                0,
                0,
                0,
            );
            return;
        }
        /* A hangup releases the intents addressed to the endpoint it names,
         * runs the hangup hooks, then is dispatched like any message: no
         * hangup is discarded (doc 09, "Peer Hangup"). */
        if (msg.type == WASMOS_IPC_HANGUP) {
            this.rejectPeer(msg.arg0);
            /* Each hook may remove itself: the next one is read first. */
            let hook = this.hangupHooks;
            while (hook !== null) {
                const next = hook.next;
                hook.call(msg);
                hook = next;
            }
        }
        for (let i = 0; i < INTENT_MAX; ++i) {
            const intent = unchecked(this.intents[i]);
            /* Matched on the sender too: another peer's request that carries
             * the same id is a message for a handler, not this reply. */
            if (
                intent.inUse &&
                intent.requestId == msg.requestId &&
                intent.destination == msg.source
            ) {
                const callback = intent.onResolve;
                /* Released BEFORE the callback runs, so the callback may start
                 * the next request on this slot. */
                this.releaseIntent(i);
                if (callback !== null) callback.call(msg);
                return;
            }
        }
        for (let i = 0; i < HANDLER_MAX; ++i) {
            const handler = unchecked(this.handlers[i]);
            if (handler.inUse && handler.msgType == msg.type && handler.onMessage !== null) {
                (<OnMessage>handler.onMessage).call(msg);
                return;
            }
        }
        const fallback = this.defaultHandler;
        if (fallback !== null) {
            fallback.call(msg);
            return;
        }
        /* A coroutine awaiting a message takes it ahead of the ring, since it is
         * already waiting for exactly this. */
        if (this.messageArmed) {
            this.messageRecord.copyFrom(msg);
            this.messageArmed = false;
            this.messagePromise.resolve(changetype<usize>(this.messageRecord));
            return;
        }
        /* Nothing claimed it. Held for receive() rather than dropped -- silently
         * discarding an unrecognised message is the exact failure this loop
         * exists to remove. */
        const slot = unchecked(
            this.deferred[(this.deferredHead + this.deferredCount) % DEFERRED_MAX],
        );
        slot.copyFrom(msg);
        this.deferredCount++;
    }

    /** Oldest deferred message, or null. */
    private takeDeferred(): IpcMessage | null {
        if (this.deferredCount == 0) return null;
        const msg = unchecked(this.deferred[this.deferredHead]);
        this.deferredHead = (this.deferredHead + 1) % DEFERRED_MAX;
        this.deferredCount--;
        return msg;
    }

    /**
     * Dispatch up to `budget` messages and return how many were handled. The
     * first message comes from a park on the loop's select set, which returns at
     * once when one of the loop's endpoints already has a message, so a caller
     * that loops on poll() sleeps rather than spins; the rest of the budget
     * takes only what is already queued. The park is bounded by the earliest
     * timer, and a poll with a timer already due does not park. After the wait
     * and before any dispatch, every expired timer runs and every doorbell is
     * taken, on every poll. Without a select set poll takes only what is
     * queued and never parks.
     *
     * NOT re-entrant, which is the one place this diverges from the C loop: C
     * reads each message into a stack local, AS has one loop-owned record so a
     * nested poll would overwrite the message its caller is still dispatching.
     * A nested call returns 0 instead of corrupting it. Handlers that need to
     * drive further traffic should send from the handler and let the outer poll
     * deliver the reply.
     */
    poll(budget: i32): i32 {
        return this.pollTimeout(budget, 0);
    }

    /**
     * As poll, but an idle wait gives up after `timeoutMs` (0 = wait forever).
     * For a device whose events do NOT arrive as IPC -- a polled port, say --
     * this is how its driver stays responsive to IPC without a sched_yield
     * spin: it blocks for the poll interval instead of burning the CPU.
     */
    pollTimeout(budget: i32, timeoutMs: i32): i32 {
        if (this.polling) return 0;
        if (budget == 0) budget = 1;
        this.polling = true;
        const msg = this.message;
        let handled = 0;
        /* Only pull what there is room to hold. A message with nowhere to go
         * stays in the kernel endpoint queue, which is backpressure; the
         * alternative is dropping it. */
        let have = false;
        if (this.deferredCount < DEFERRED_MAX) {
            let timeout = this.parkTimeout(timeoutMs);
            if (this.selectId > 0 && timeout >= 0 && this.parkHooks !== null) {
                /* A timer a hook arms bounds this park; one already due
                 * means no park. */
                this.runParkHooks();
                timeout = this.parkTimeout(timeoutMs);
            }
            have = this.selectId > 0 && timeout >= 0 ? this.park(timeout) : this.take();
        }
        this.runTimers();
        this.takeDoorbells();
        if (have) {
            handled++;
            this.dispatch(msg);
            for (let i = 1; i < budget; ++i) {
                if (this.deferredCount >= DEFERRED_MAX || !this.take()) break;
                handled++;
                this.dispatch(msg);
            }
        }
        this.polling = false;
        return handled;
    }

    /**
     * Run every expired timer, take every doorbell, and dispatch up to `budget`
     * messages already queued, without parking (wasmos_sys_event_loop_drain):
     * how a caller delivers what arrived while it was not polling -- a
     * hangup, a ring -- before it starts something that depends on it.
     * Returns the messages dispatched; 0 from a nested call, as for poll.
     */
    drain(budget: i32): i32 {
        if (this.polling) return 0;
        if (budget == 0) budget = 1;
        this.polling = true;
        this.runTimers();
        this.takeDoorbells();
        let handled = 0;
        for (let i = 0; i < budget; ++i) {
            if (this.deferredCount >= DEFERRED_MAX || !this.take()) break;
            handled++;
            this.dispatch(this.message);
        }
        this.polling = false;
        return handled;
    }

    /**
     * Park until a message arrives that nothing else claimed, and return it.
     * This is the sequential face of the same loop: a driver whose main loop is
     * a switch over message types writes
     *
     *     for (;;) {
     *         const msg = loop.receive(0);
     *         if (msg === null) break;
     *         switch on msg.type
     *     }
     *
     * and still gets full demultiplexing -- replies to in-flight requests
     * settle their futures internally and are never returned here.
     *
     * `timeoutMs` 0 parks with no bound of its own; a positive timeout bounds
     * the wait, for a driver whose device events do NOT arrive as IPC. null
     * means one poll delivered nothing for receive(): the wait timed out on
     * `timeoutMs`, a timer (one a pre-park hook armed included) or a doorbell
     * ended it, another wake found nothing of the loop's, or the loop has no
     * select set and cannot park at all.
     *
     * The returned record is the loop's, valid until the next receive() or
     * poll(). Copy anything that must outlive that.
     *
     * receive() and a default handler are two spellings of the same slot: with
     * a default handler installed, nothing is ever left for receive() to
     * return. Registered per-type handlers compose with it -- they run, and
     * receive() returns what they did not claim.
     */
    receive(timeoutMs: i32): IpcMessage | null {
        let deferred = this.takeDeferred();
        while (deferred === null) {
            if (this.pollTimeout(1, timeoutMs) == 0) {
                /* Nothing delivered: a timeout, a timer or doorbell wake, or
                 * nothing to park on. */
                return null;
            }
            deferred = this.takeDeferred();
        }
        return deferred;
    }

    /**
     * The future settled by the next message nothing else claims -- the
     * coroutine-facing form of receive(). Arms it if it is not already armed,
     * and settles it at once from anything already deferred, so switching
     * between the two styles loses nothing.
     *
     * A SETTLED future is returned untouched. That separation is the whole
     * point: a coroutine resumes by re-running its suspension, so this is
     * called again with the value still sitting in the future, and re-arming
     * here would discard the message it was woken for. Taking the value is the
     * caller's business, and re-arming for the next one is rearmMessage().
     */
    nextMessage(): Future {
        if (!this.messageArmed && this.messageFuture.state == FutureState.Pending) {
            this.armMessage();
        }
        return this.messageFuture;
    }

    /**
     * Release the message just taken, so the next nextMessage() arms for the
     * one after it. Leaves the future pending and unarmed: a message arriving
     * before that call is deferred, and messageRecord keeps the message just
     * taken until then. The awaited value points at messageRecord, so a caller
     * may re-arm first and read the message afterwards.
     */
    rearmMessage(): void {
        this.messageFuture.init(this.messagePromise);
        this.messageArmed = false;
    }

    private armMessage(): void {
        this.messageFuture.init(this.messagePromise);
        this.messageArmed = true;
        const deferred = this.takeDeferred();
        if (deferred !== null) {
            this.messageRecord.copyFrom(deferred);
            this.messageArmed = false;
            this.messagePromise.resolve(changetype<usize>(this.messageRecord));
        }
    }

    /** True while poll can park the process instead of returning immediately. */
    canBlock(): bool {
        return this.selectId > 0;
    }

    /**
     * Drive the loop until `future` settles, handling everything else that
     * arrives meanwhile. This is how a driver performs a sequential startup
     * step -- register, look up a peer -- without blocking on its service
     * endpoint and DISCARDING the client requests that race in.
     *
     * Returns false, rather than spinning, when the loop has no select set and
     * therefore cannot park: a caller that cannot block must report the failure
     * instead of burning the CPU until the reply happens to turn up.
     */
    awaitFuture(future: Future, budget: i32): bool {
        while (future.state == FutureState.Pending) {
            if (this.poll(budget) == 0 && !this.canBlock()) return false;
        }
        return true;
    }
}

/**
 * One in-flight request as a future. Caller-owned and reusable: send() refuses
 * while the previous round trip is still active, and init() re-arms it.
 *
 * The reply is COPIED into this record before the future settles, so the value
 * a continuation reads is the reply to its own request and not whatever the
 * loop received afterwards.
 *
 * It follows the server it sends to: every send first awaits the destination
 * (ipc_peer_await on the source endpoint, which must be one of the loop's), so
 * the server's end reaches the loop as a hangup even if it never answered, and
 * that hangup rejects every future addressed to it with WASMOS_PEER_GONE. A
 * destination with no owner left rejects the future with WASMOS_PEER_GONE and
 * nothing is sent.
 */
export class IpcFuture extends OnMessage {
    future: Future = new Future();
    promise: Promise = new Promise();
    /** The reply, copied in before the future settles; zeroed until then. */
    reply: IpcMessage = new IpcMessage();
    loop: EventLoop | null = null;
    replyStatus: ReplyStatus | null = null;
    /** Id of the in-flight request, 0 once it settled or was cancelled. */
    requestId: i32 = 0;
    /** True between a successful send and settlement; send refuses meanwhile. */
    active: bool = false;
    /* The intent's reject callback, made once with the record: one per send
     * would leak under a bump allocator. */
    private rejected: IpcFutureRejected | null = null;

    /* Its own reply callback: a separate resolver object would be one
     * allocation per send, and under a bump allocator with no collector that
     * leaks for the process's life. */
    constructor(replyStatus: ReplyStatus | null = null) {
        super();
        this.rejected = new IpcFutureRejected(this);
        this.init(replyStatus);
    }

    /** Re-arm for another round trip. `replyStatus` null accepts any reply. */
    init(replyStatus: ReplyStatus | null): void {
        this.future.init(this.promise);
        this.loop = null;
        this.replyStatus = replyStatus;
        this.requestId = 0;
        this.active = false;
    }

    /**
     * Send and return the future that settles with the reply. Returns null when
     * the record is already in flight or was not re-armed; a send that FAILS
     * still returns the future, rejected, so a caller that chained onto it sees
     * the failure through the same path as a rejecting reply.
     */
    send(
        loop: EventLoop,
        destinationEndpoint: i32,
        sourceEndpoint: i32,
        type: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
    ): Future | null {
        if (this.active || this.future.state != FutureState.Pending) return null;
        const awaited = ipc_peer_await(sourceEndpoint, destinationEndpoint);
        if (awaited < 0) {
            this.promise.reject(awaited == WASMOS_NOENT ? WASMOS_PEER_GONE : awaited);
            return this.future;
        }
        const requestId = loop.intentSend(
            destinationEndpoint,
            sourceEndpoint,
            type,
            arg0,
            arg1,
            arg2,
            arg3,
            this,
        );
        if (requestId < 0) {
            this.promise.reject(requestId);
            return this.future;
        }
        loop.intentOnReject(requestId, <IpcFutureRejected>this.rejected);
        this.loop = loop;
        this.requestId = requestId;
        this.active = true;
        return this.future;
    }

    /**
     * Abandon an in-flight request and reject its future with `status`. The
     * peer's reply, if it still comes, is dispatched as an ordinary message.
     */
    cancel(status: i32): void {
        if (!this.active) return;
        const loop = this.loop;
        if (loop !== null) loop.intentCancel(this.requestId);
        this.active = false;
        this.requestId = 0;
        this.promise.reject(bridgeStatus(status));
    }

    /** The loop's reject callback, through IpcFutureRejected: the server ended. */
    peerGone(status: i32): void {
        this.active = false;
        this.requestId = 0;
        this.promise.reject(bridgeStatus(status));
    }

    /** The loop's reply callback; not called by application code. */
    call(msg: IpcMessage): void {
        this.reply.copyFrom(msg);
        this.active = false;
        this.requestId = 0;
        const validator = this.replyStatus;
        const status = validator !== null ? validator.call(this.reply) : 0;
        /* RESENT keeps the future waiting only when a request is in flight
         * again; answered without a send it rejects below, as nothing would
         * ever settle the future otherwise. */
        if (status == IPC_FUTURE_RESENT && this.active) return;
        if (status == 0) {
            /* Resolved with a non-zero marker, not the reply itself: a usize
             * value would be a raw pointer. Continuations read `reply`. */
            this.promise.resolve(<usize>1);
        } else {
            this.promise.reject(bridgeStatus(status));
        }
    }
}

/* The OnReject an IpcFuture hands its intent; a separate class because the
 * record already extends OnMessage. */
class IpcFutureRejected extends OnReject {
    constructor(private owner: IpcFuture) {
        super();
    }

    call(status: i32): void {
        this.owner.peerGone(status);
    }
}

/**
 * The process's event loop. A WASM guest is single-threaded and has exactly one,
 * so it lives here rather than being threaded through every call: the main pump
 * below has to poll the same loop the coroutine is waiting on, and passing it in
 * would mean the generated entry point knowing which loop a driver chose.
 */
export const defaultLoop: EventLoop = new EventLoop();

/**
 * Runs `task` as the process's coroutine, pumping until it finishes, and
 * returns its status -- or the error code it returned -- or
 * WASMOS_ERR_DRIVER_EVENT_LOOP when it cannot start or the loop runs out of
 * anything to wait on before it finishes. The generated entry returns this,
 * and it becomes the process's exit status (#556), so a coroutine that never
 * finished must not read as a clean 0.
 *
 * This is the entry point the @coroutine transform generates a call to for an
 * exported coroutine, so a driver written as one coroutine needs no pump of its
 * own. Advance the coroutine as far as it will go, then park in the loop until
 * something it is waiting for arrives; never spin.
 */
export function coroutineMain(task: Task): i32 {
    const runtime = new Runtime();
    const coroutine = new Coroutine();
    const completion = runtime.asyncStart(coroutine, task);
    if (completion === null) {
        return WASMOS_ERR_DRIVER_EVENT_LOOP;
    }

    while (!completion.poll(null, null)) {
        runtime.run();
        if (completion.poll(null, null)) {
            break;
        }
        const idle = defaultLoop.idle;
        if (idle !== null) {
            defaultLoop.pollTimeout(POLL_BUDGET, defaultLoop.idleIntervalMs);
            idle.call();
        } else if (defaultLoop.poll(POLL_BUDGET) == 0 && !defaultLoop.canBlock()) {
            /* Nothing arrived and nothing to park on: spinning here would burn
             * a core for a coroutine that can never be woken. */
            break;
        }
    }

    const status = new Box();
    const value = new Box();
    if (!completion.poll(status, value)) {
        return WASMOS_ERR_DRIVER_EVENT_LOOP; /* the loop gave up before it finished */
    }
    /* A rejection arrives as the status; a coroutine that returned an error
     * code arrives as the value. */
    let result = <i32>status.value;
    if (result == 0) {
        result = <i32>value.value;
    }
    return result;
}

/** Messages dispatched per pump iteration before the coroutine is advanced. */
const POLL_BUDGET: i32 = 8;

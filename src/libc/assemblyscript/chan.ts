// chan.ts - the completion-channel client for AssemblyScript
// (docs/architecture/33-completion-ports.md): the records of wasmos/chan.h,
// the ring index primitives of wasmos/ringbuf.h the client uses, and the
// client core and loop form of src/libsys/common/chan.c and
// src/libsys/wasm/chan_loop_wasm.c, over the same host calls. asc links no C,
// so this is a port; a service is written against the C library.
//
// Ported: one client per EventLoop (its doorbell in a slot of the loop, a
// hangup hook, a pre-park hook that only flushes, and a deadline timer);
// open, submit (inline or a variable slice of the result buffer), submit to
// an attached range of a buffer the caller owns (a result target, or an INPUT
// target the service reads), batched submission (CHAN_NO_RING and flush), the
// two backlog queues, deadlines, close with its acknowledgement and its
// deadline, hangup (published completions first, then WASMOS_PEER_GONE),
// attach and detach of owned buffers with the DMA_MAPPED retry, and the
// client-side validation of every completion. Not ported, since no
// AssemblyScript client uses them: fixed result chunks, the attachment of a
// buffer the caller holds as a borrower (attach_lent, upstream_borrow), the
// futures form, cancel and asynchronous detach.
//
// The words that publish shared memory -- the rings' read, write and
// space-wanted indices and a ring's magic -- are read and written with atomic
// loads and stores (sequentially consistent in WASM), and the record and slot
// bytes they publish with plain accesses ordered by them (doc 33 "Memory
// Ordering (SMP)"). Every module that imports this file is therefore compiled
// with the threads feature (asc --enable threads; scripts/sdk/wasmos-asc). Each record lives in linear
// memory at an address the caller passes; the field offsets are the C
// header's, little-endian with no padding. Nothing here allocates per
// request: ops are pooled per channel and reused, since the runtime never
// collects.

import {
    ipc_endpoint_owner,
    ipc_notification_create,
    ipc_notification_take,
    ipc_notify,
    ipc_notify_grant,
    ipc_notify_revoke,
    ipc_peer_await,
    sched_ticks,
    xfer_buffer_acquire,
    xfer_buffer_borrow,
    xfer_buffer_map,
    xfer_buffer_release,
    xfer_buffer_unborrow,
    xfer_buffer_write,
} from "./wasmos_imports";
import {
    WASMOS_ERR_CHAN_BAD_OPEN,
    WASMOS_ERR_CHAN_CLOSED,
    WASMOS_ERR_CHAN_NO_CAPACITY,
    WASMOS_ERR_CHAN_NOT_ATTACHED,
    WASMOS_ERR_CHAN_PENDING,
    WASMOS_ERR_CHAN_PROTOCOL,
    WASMOS_ERR_XFER_BUFFER_DMA_MAPPED,
    WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION,
    WASMOS_INVAL,
    WASMOS_PEER_GONE,
    WASMOS_TIMEOUT,
} from "./wasmos_status";
import {EventLoop, HangupHook, IpcMessage, OnLoopEvent, ParkHook, Timer} from "./eventloop";

// The open descriptor's magic, 'CHAN' as a little-endian u32.
export const CHAN_OPEN_MAGIC: u32 = 0x4e414843;
export const CHAN_OPEN_VERSION: u16 = 1;
export const CHAN_OPEN_BYTES: u32 = 80;
// The close record's and the close acknowledgement's opcode (token 0).
export const CHAN_CLOSE: u32 = 0xffffffff;
// Where a request's result goes (ChanRequest.resultTarget).
export const CHAN_RESULT_INLINE: u32 = 0;
export const CHAN_RESULT_SLICE: u32 = 1;
export const CHAN_RESULT_ATTACHED: u32 = 2;

// Bytes of a submission record header and of a completion slot header.
export const CHAN_REQUEST_BYTES: u32 = 28;
export const CHAN_COMPLETION_BYTES: u32 = 32;

/** CHAN_PROTOCOL_FS (abi/constants.yaml): the fs protocol's channel tag,
 * spelled out because the AS libc stage holds no generated constants file. */
export const CHAN_PROTOCOL_FS: u32 = 0x46530001;

/** The borrow rights a target or attachment names (WASMOS_SYS_CHAN_READ,
 * _WRITE), and the open descriptor's OFFER flag. */
export const CHAN_READ: u32 = 0x1;
export const CHAN_WRITE: u32 = 0x2;
const CHAN_OFFER: u32 = 0x4;
/** Submission flag: store the record without publishing it; a flush, the
 * loop's pre-park hook or the next poll publishes it (WASMOS_SYS_CHAN_NO_RING). */
export const CHAN_NO_RING: u32 = 0x1;

/** A channel's state (Channel.state), as WASMOS_SYS_CHAN_*. 0 is a channel
 * never opened. */
export const CHAN_OPENING: u32 = 1;
export const CHAN_OPEN: u32 = 2;
export const CHAN_CLOSING: u32 = 3;
export const CHAN_CLOSED: u32 = 4;

/* A request's state (ChanOp.state), as WASMOS_SYS_CHAN_OP_*. */
const OP_WAIT_SLICE: u32 = 1; // the slice queue; holds nothing
const OP_WAIT: u32 = 2; // the general queue; holds nothing
const OP_ADMITTED: u32 = 3; // holds its CQ slot, token and slice or range
const OP_DONE: u32 = 4; // completion consumed; holds its slice until released
const OP_FREE: u32 = 5; // holds nothing

/* The hangup arg0 that names no endpoint (IPC_ENDPOINT_NONE, doc 09 "Peer
 * Hangup"). */
const IPC_ENDPOINT_NONE: i32 = -1;
/* abi/constants.yaml WASMOS_SCHED_TICK_HZ. */
const SCHED_TICK_HZ: u64 = 250;


@unmanaged
/** wasmos_chan_request_t: one submission record's header, followed in its
 * ring record by `length` payload bytes. */
export class ChanRequest {
    token: u32;
    opcode: u32;
    length: u32;
    resultTarget: u32;
    resultMax: u32;
    resultBufferId: u32;
    resultOffset: u32;
}


@unmanaged
/** wasmos_chan_completion_t: one completion slot's header, followed in the
 * slot by the channel's inline result bytes. */
export class ChanCompletion {
    token: u32;
    opcode: u32;
    status: i32;
    resultLength: u32;
    reply0: u32;
    reply1: u32;
    reply2: u32;
    reply3: u32;
}


@unmanaged
/** wasmos_chan_open_t: the client fills the request half; the service the
 * response half, `status` last. */
export class ChanOpen {
    magic: u32;
    version: u16;
    bytes: u16;
    protocol: u32;
    sqBufferId: u32;
    cqBufferId: u32;
    resultBufferId: u32;
    sqBytes: u32;
    cqEntries: u32;
    inlineBytes: u32;
    maxRequest: u32;
    resultBytes: u32;
    clientDoorbell: u32;
    status: i32;
    serviceDoorbell: u32;
    limitSqBytes: u32;
    limitCqEntries: u32;
    limitInlineBytes: u32;
    limitMaxRequest: u32;
    limitResultBytes: u32;
    limitChannels: u32;
}

/** Byte sizes of the fs requests' SQ payloads (wasmos_driver_abi.h). */
export const FS_PATH_REQ_BYTES: i32 = 16;
export const FS_FD_REQ_BYTES: i32 = 16;
export const FS_WRITE_REQ_BYTES: i32 = 16;
export const FS_READDIR_REQ_BYTES: i32 = 8;


@unmanaged
/** wasmos_fs_path_req_t: OPEN, STAT, UNLINK, MKDIR, RMDIR, RENAME, SYMLINK,
 * CHDIR, READLINK, READ_PATH. Followed by pathLen path bytes; RENAME and
 * SYMLINK add a NUL and secondLen bytes. openerContext is 0 on the client
 * hop. */
export class FsPathReq {
    pathLen: u32;
    flags: u32;
    secondLen: u32;
    openerContext: u32;
}


@unmanaged
/** wasmos_fs_fd_req_t: READ, SEEK, CLOSE. A READ's count is the request's
 * resultMax; arg1 and arg2 are SEEK's, else 0. */
export class FsFdReq {
    fd: u32;
    arg1: u32;
    arg2: u32;
    reserved: u32;
}


@unmanaged
/** wasmos_fs_write_req_t: WRITE. Followed by length bytes when dataBufferId
 * is 0; else the bytes are in a buffer lent READ to the receiver. */
export class FsWriteReq {
    fd: u32;
    length: u32;
    dataBufferId: u32;
    dataOffset: u32;
}


@unmanaged
/** wasmos_fs_readdir_req_t: READDIR. pathLen 0 on the client hop (the working
 * directory); on the backend hop the mount-relative path follows. */
export class FsReaddirReq {
    cursor: u32;
    pathLen: u32;
}

/* ===================================================================== */
/* Rings (wasmos/ringbuf.h)                                              */
/* ===================================================================== */

/* The 64-byte ring header: magic, version (u16), header bytes (u16),
 * capacity, flags; the producer's `write` and `space_wanted`; the consumer's
 * `read` and `space_answered`. */
const RB_MAGIC: u32 = 0x474e5257; // 'WRNG'
const RB_VERSION: u16 = 1;
const RB_HDR_BYTES: u32 = 64;
const RB_MAX_CAPACITY: u32 = 1 << 30;
const RB_OFF_VERSION: usize = 4;
const RB_OFF_HDR_BYTES: usize = 6;
const RB_OFF_CAPACITY: usize = 8;
const RB_OFF_WRITE: usize = 16;
const RB_OFF_SPACE_WANTED: usize = 20;
const RB_OFF_READ: usize = 48;

/**
 * One party's handle onto a ring in a mapped window: the cached capacity and
 * the party's own index as a private shadow (`myRead` for the consumer,
 * `myWrite` for the producer), never read back from shared memory. Every
 * span is derived from one load of the peer's index and checked against the
 * capacity; a span over it is corruption (-1 from the span helpers), never an
 * empty or full ring.
 */
class Ring {
    base: usize = 0;
    data: usize = 0;
    capacity: u32 = 0;
    myRead: u32 = 0;
    myWrite: u32 = 0;

    /* Write a fresh header (indices 0, magic stored last) over a region of
     * `regionBytes` and take it. False for a capacity that is not a power of
     * two within RB_MAX_CAPACITY, or a region too small. */
    init(base: usize, regionBytes: u32, capacity: u32): bool {
        if (capacity == 0 || (capacity & (capacity - 1)) != 0 || capacity > RB_MAX_CAPACITY) {
            return false;
        }
        if (<u64>regionBytes < <u64>RB_HDR_BYTES + capacity) return false;
        memory.fill(base, 0, RB_HDR_BYTES);
        store<u16>(base + RB_OFF_VERSION, RB_VERSION);
        store<u16>(base + RB_OFF_HDR_BYTES, <u16>RB_HDR_BYTES);
        store<u32>(base + RB_OFF_CAPACITY, capacity);
        atomic.store<u32>(base, RB_MAGIC);
        this.base = base;
        this.data = base + RB_HDR_BYTES;
        this.capacity = capacity;
        this.myRead = 0;
        this.myWrite = 0;
        return true;
    }

    /* CONSUMER: units published past myRead, or -1 for a corrupt span. */
    avail(unit: u32): i64 {
        const n = atomic.load<u32>(this.base + RB_OFF_WRITE) - this.myRead;
        if (n > this.capacity) return -1;
        return <i64>(n / unit);
    }

    /* PRODUCER: room before myWrite would overrun `peerRead`, or -1. */
    private room(peerRead: u32): i64 {
        const used = this.myWrite - peerRead;
        if (used > this.capacity) return -1;
        return <i64>(this.capacity - used);
    }

    /* PRODUCER: bytes of room against the consumer's published read, or -1. */
    space(): i64 {
        return this.room(atomic.load<u32>(this.base + RB_OFF_READ));
    }

    /* CONSUMER: advance the private read shadow by `n` units without
     * publishing; the caller checked them with avail. */
    consume(n: u32): void {
        this.myRead += n;
    }

    /* CONSUMER: publish the read shadow. */
    publishRead(): void {
        atomic.store<u32>(this.base + RB_OFF_READ, this.myRead);
    }

    /* PRODUCER: publish the write shadow. */
    publish(): void {
        atomic.store<u32>(this.base + RB_OFF_WRITE, this.myWrite);
    }

    /* PRODUCER: ask the consumer to ring once it has freed room (the #1060
     * wait, wasmos_ringbuf_arm_space), then return the room now, 0 for a
     * corrupt span. */
    armSpace(): u32 {
        const wanted = atomic.load<u32>(this.base + RB_OFF_SPACE_WANTED) + 1;
        atomic.store<u32>(this.base + RB_OFF_SPACE_WANTED, wanted);
        const room = this.room(atomic.load<u32>(this.base + RB_OFF_READ));
        return room < 0 ? 0 : <u32>room;
    }

    /* Copy `n` bytes (at most the capacity) to the data region at `pos`,
     * split at the wrap. */
    private storeAt(pos: u32, src: usize, n: u32): void {
        const off = pos & (this.capacity - 1);
        let first = this.capacity - off;
        if (first > n) first = n;
        memory.copy(this.data + off, src, first);
        if (n > first) memory.copy(this.data, src + first, n - first);
    }

    /* PRODUCER: store one record (a 4-byte little-endian length, then `len`
     * bytes) and advance the write shadow without publishing. False, with
     * nothing stored, when it does not fit or the span is corrupt. */
    writeRecordDeferred(src: usize, len: u32): bool {
        const need = len + 4;
        if (need < len || need > this.capacity) return false;
        const room = this.space();
        if (room < 0 || <i64>need > room) return false;
        const prefix = memory.data(4, 4);
        store<u32>(prefix, len);
        this.storeAt(this.myWrite, prefix, 4);
        if (len != 0) this.storeAt(this.myWrite + 4, src, len);
        this.myWrite += need;
        return true;
    }
}

/* ===================================================================== */
/* Client records                                                        */
/* ===================================================================== */

/** A channel's sizes (wasmos_sys_chan_params_t without fixed chunks): a field
 * left 0 takes the library default (WASMOS_CHAN_DEFAULT_*); inlineBytes
 * 0xffffffff makes a status-only channel. */
export class ChanParams {
    sqBytes: u32 = 0;
    cqEntries: u32 = 0;
    inlineBytes: u32 = 0;
    maxRequest: u32 = 0;
    resultBytes: u32 = 0;
}

/** A request's end (wasmos_sys_chan_cb), run exactly once per submission:
 * with its completion, or with WASMOS_ERR_CHAN_CLOSED, WASMOS_PEER_GONE,
 * WASMOS_TIMEOUT or WASMOS_ERR_CHAN_PROTOCOL in op.status when it ends without
 * one. It runs after the request's attached range is released. `op` is valid
 * for the call and, while op.holdsSlice, until Channel.releaseResult. */
export abstract class ChanOpCallback {
    abstract call(op: ChanOp): void;
}

/** An open's or a close's end: 0 or a negative code (wasmos_sys_chan_status_cb). */
export abstract class ChanStatusCallback {
    abstract call(status: i32): void;
}

/**
 * One request (wasmos_sys_chan_op_t). The fields up to `result` are its
 * result, valid once it has ended: status, the echoed opcode, the four reply
 * words, the result length, and the result's address -- the op's own copy of
 * the inline bytes, or, while holdsSlice, the slice in the channel's result
 * buffer (an ATTACHED result is in the caller's range, `result` 0). The rest
 * is the library's. Ops belong to their channel's pool and are reused.
 */
export class ChanOp {
    status: i32 = 0;
    opcode: u32 = 0;
    reply0: u32 = 0;
    reply1: u32 = 0;
    reply2: u32 = 0;
    reply3: u32 = 0;
    resultLength: u32 = 0;
    result: usize = 0;
    holdsSlice: bool = false;
    /* ---- */
    chan: Channel | null = null;
    next: ChanOp | null = null;
    prev: ChanOp | null = null;
    cb: ChanOpCallback | null = null;
    state: u32 = OP_FREE;
    flags: u32 = 0;
    token: u32 = 0;
    length: u32 = 0;
    target: u32 = CHAN_RESULT_INLINE;
    resultMax: u32 = 0;
    resultBufferId: u32 = 0;
    resultOffset: u32 = 0;
    /* The record: a 28-byte gap for the header, then the payload; heap
     * memory of payloadCap bytes, kept with the op. */
    payload: usize = 0;
    payloadCap: u32 = 0;
    /* The inline result's copy, inlineCap bytes, kept with the op. */
    inlineCopy: usize = 0;
    inlineCap: u32 = 0;
    att: ChanAtt | null = null; // an attached range's attachment, one reference
    copyToRange: bool = false; // a submitTo sent INLINE: the result goes into the range
    inputRange: bool = false; // an INPUT target: the service reads the range
    rangeOffset: u32 = 0;
    rangeCapacity: u32 = 0;
    hasDeadline: bool = false;
    deadlineTick: u32 = 0;
    ended: bool = false; // the callback has run
    endPending: bool = false; // ended early; the callback waits for the range
    endStatus: i32 = 0;
    inCallback: bool = false; // a release from the callback defers the free
}

/* An owned buffer lent to one service, shared by every channel the client
 * has open to it (wasmos_sys_chan_att_t for an owned buffer). refs counts the
 * caller's attaches and every submission holding a range; the borrow is
 * undone with the last one. A last unborrow the kernel refuses with
 * WASMOS_ERR_XFER_BUFFER_DMA_MAPPED keeps the record with no references
 * (`retry`), and every client poll tries it again. With `release` the
 * buffer is released when the record is forgotten -- the borrow undone, or
 * the service ended (Channel.detachRelease). `ranges` holds rangeCount
 * (offset, length) pairs of rangeCap. */
class ChanAtt {
    next: ChanAtt | null = null;
    serviceEp: i32 = 0;
    bufferId: u32 = 0;
    borrowId: u32 = 0;
    rights: u32 = 0;
    size: u32 = 0;
    refs: u32 = 0;
    callerRefs: u32 = 0;
    retry: bool = false;
    release: bool = false;
    ranges: usize = 0;
    rangeCount: u32 = 0;
    rangeCap: u32 = 0;
}

/* The pre-allocated callbacks of a client: its doorbell slot, its hangup
 * hook, its pre-park hook and its deadline timer. */
class ClientRing extends OnLoopEvent {
    cl: ChanClient | null = null;
    call(): void {
        (<ChanClient>this.cl).poll();
    }
}

class ClientHangup extends HangupHook {
    cl: ChanClient | null = null;
    call(msg: IpcMessage): void {
        (<ChanClient>this.cl).onHangup(msg.arg0);
    }
}

/* The pre-park hook: publish every channel's stored submissions and consumed
 * CQ reads, so nothing the client waits for is unsent when it parks (doc 33
 * "Batched submission"). It never takes the doorbell and settles nothing
 * (#1183): a ring that came before the park keeps the doorbell raised, which
 * ends the park at once, and the doorbell slot's poll after the park consumes
 * what it announced. */
class ClientPark extends ParkHook {
    cl: ChanClient | null = null;
    call(): void {
        let chan = (<ChanClient>this.cl).chans;
        while (chan !== null) {
            chan.flush();
            chan = chan.next;
        }
    }
}

class ClientDeadline extends OnLoopEvent {
    cl: ChanClient | null = null;
    call(): void {
        const cl = <ChanClient>this.cl;
        cl.poll();
        cl.arm();
    }
}

/* Scratch for ipc_notification_create's out word. */
const BELL_SCRATCH: usize = memory.data(4, 4);

let g_clients: ChanClient | null = null;

/* A deadline timeoutMs (> 0) from now in scheduler ticks, rounded up so it
 * never comes early. */
function deadlineTick(timeoutMs: i32): u32 {
    const ticks = <u32>((<u64>timeoutMs * SCHED_TICK_HZ + 999) / 1000);
    return <u32>sched_ticks() + ticks;
}

/* `tick` has come at `now`, compared wrap-safe. */
function tickPassed(now: u32, tick: u32): bool {
    return <i32>(now - tick) >= 0;
}

/* ===================================================================== */
/* Client                                                                */
/* ===================================================================== */

/**
 * The channel client of one EventLoop (the loop form's client, doc 33
 * "Futures and the Library", "One client per event loop"): its doorbell in a
 * slot of that loop, a hangup hook on it (the hangup endpoint is the loop's
 * receiver endpoint), a pre-park hook and a deadline timer of that loop. Only
 * this client settles its channels' requests: another loop's park, hangup or
 * deadline never touches them. A client lives as long as the process; a
 * select set has no removal, so its doorbell stays in its loop's set.
 *
 * The loop's own tables are the truth of the binding: a loop re-initialised
 * (EventLoop.init clears its doorbells, timers and hooks) no longer holds the
 * doorbell, and every call through the client first puts it back. A loop
 * re-initialised over another receiver endpoint is a new loop: its first open
 * makes a new client, and the old client's channels never settle again.
 */
export class ChanClient {
    next: ChanClient | null = null;
    loop: EventLoop | null = null;
    hangupEndpoint: i32 = -1;
    doorbell: i32 = -1;
    chans: Channel | null = null;
    /* Bumped whenever a channel leaves `chans`, so a walk whose callback
     * changed the list starts over. */
    listGen: u32 = 0;
    atts: ChanAtt | null = null;
    retryCount: u32 = 0;
    polling: bool = false;
    repoll: bool = false;
    bound: bool = false;
    private ring: ClientRing = new ClientRing();
    private hangup: ClientHangup = new ClientHangup();
    private park: ClientPark = new ClientPark();
    private deadlineCb: ClientDeadline = new ClientDeadline();
    private deadline: Timer = new Timer();

    constructor() {
        this.ring.cl = this;
        this.hangup.cl = this;
        this.park.cl = this;
        this.deadlineCb.cl = this;
    }

    /**
     * The client of `loop`: the one made by the loop's first open, bound to it
     * again if the loop was re-initialised since, or a new one. Null with
     * `clientError` set: WASMOS_INVAL for a loop without a receiver, the code
     * of ipc_notification_create, or the doorbell add's (the client stays
     * unbound and the next call tries again).
     */
    static forLoop(loop: EventLoop): ChanClient | null {
        let c = g_clients;
        while (c !== null && c.loop !== loop) c = c.next;
        if (c !== null && c.hangupEndpoint != loop.receiverEndpoint) {
            c.loop = null;
            c.bound = false;
            c = null;
        }
        if (c === null) {
            if (loop.receiverEndpoint < 0) {
                g_clientError = WASMOS_INVAL;
                return null;
            }
            const rc = ipc_notification_create(<i32>BELL_SCRATCH);
            if (rc < 0) {
                g_clientError = rc;
                return null;
            }
            c = new ChanClient();
            c.doorbell = load<i32>(BELL_SCRATCH);
            c.loop = loop;
            c.hangupEndpoint = loop.receiverEndpoint;
            c.next = g_clients;
            g_clients = c;
        }
        const rc = c.rebind();
        if (rc != 0) {
            g_clientError = rc;
            return null;
        }
        return c;
    }

    /* The doorbell sits in one of the loop's doorbell slots with this
     * client's callback: false once the loop was re-initialised. */
    private onLoop(loop: EventLoop): bool {
        for (let i = 0; i < loop.doorbellCount; ++i) {
            if (
                unchecked(loop.doorbellEndpoints[i]) == this.doorbell &&
                unchecked(loop.doorbellCallbacks[i]) === this.ring
            ) {
                return true;
            }
        }
        return false;
    }

    /* Put the doorbell, both hooks and the deadline timer on the loop again if
     * it no longer holds them. 0, or the doorbell add's code. */
    rebind(): i32 {
        const loop = this.loop;
        if (loop === null) return WASMOS_ERR_CHAN_CLOSED;
        if (this.bound && this.onLoop(loop)) return 0;
        const rc = loop.addDoorbell(this.doorbell, this.ring);
        if (rc != 0) {
            this.bound = false;
            return rc;
        }
        /* A re-initialised loop dropped its hook lists and timers without
         * telling the records; adding an unlinked record links it afresh. */
        this.hangup.next = null;
        this.park.next = null;
        loop.addHangupHook(this.hangup);
        loop.addParkHook(this.park);
        this.bound = true;
        this.deadline.armed = false;
        this.deadline.next = null;
        this.arm();
        return 0;
    }

    /* Bound to a loop that is still this client's (same receiver), and
     * rebound if it was re-initialised in place. */
    live(): bool {
        const loop = this.loop;
        if (loop === null || this.hangupEndpoint != loop.receiverEndpoint) return false;
        this.rebind();
        return true;
    }

    /* Keep the loop timer at the earliest deadline of any channel or request,
     * so the poll that expires it runs then; cancelled when there is none. A
     * deadline that went away early leaves at most one spurious poll. */
    arm(): void {
        const loop = this.loop;
        if (loop === null) return;
        if (!this.anyDeadline()) {
            loop.cancelTimer(this.deadline);
            return;
        }
        const now = <u32>sched_ticks();
        let best: u32 = 0;
        let found = false;
        let chan = this.chans;
        while (chan !== null) {
            if (chan.hasDeadline && (!found || <i32>(chan.deadlineTick - best) < 0)) {
                best = chan.deadlineTick;
                found = true;
            }
            for (let list = 0; list < 3; ++list) {
                let op = chan.listHead(list);
                while (op !== null) {
                    if (
                        op.hasDeadline &&
                        !op.ended &&
                        !op.endPending &&
                        (!found || <i32>(op.deadlineTick - best) < 0)
                    ) {
                        best = op.deadlineTick;
                        found = true;
                    }
                    op = op.next;
                }
            }
            chan = chan.next;
        }
        const left = <i32>(best - now);
        let ms: u64 = left <= 0 ? 0 : (<u64>left * 1000 + SCHED_TICK_HZ - 1) / SCHED_TICK_HZ;
        if (ms > 0x7fffffff) ms = 0x7fffffff;
        loop.addTimer(this.deadline, <i32>ms, this.deadlineCb);
    }

    /* Whether any channel or request carries a deadline: a client with none
     * reads no clock, since a reading is a host call and a client polls on
     * every ring. */
    anyDeadline(): bool {
        let chan = this.chans;
        while (chan !== null) {
            if (chan.hasDeadline) return true;
            for (let list = 0; list < 3; ++list) {
                let op = chan.listHead(list);
                while (op !== null) {
                    if (op.hasDeadline && !op.ended && !op.endPending) return true;
                    op = op.next;
                }
            }
            chan = chan.next;
        }
        return false;
    }

    /**
     * One turn of the client (wasmos_sys_chan_client_poll): take the doorbell,
     * expire what passed its deadline, answer an open, consume completions and
     * run their callbacks, admit backlogged submissions and flush, then retry
     * refused unborrows. Not re-entrant: a poll from a callback inside a poll
     * makes the running one go round again.
     */
    poll(): void {
        if (this.polling) {
            this.repoll = true;
            return;
        }
        this.polling = true;
        do {
            this.repoll = false;
            ipc_notification_take(this.doorbell);
            const timed = this.anyDeadline();
            const now: u32 = timed ? <u32>sched_ticks() : 0;
            let chan = this.chans;
            while (chan !== null) {
                const gen = this.listGen;
                const next: Channel | null = chan.next;
                /* TODO(#1153): an open whose acceptance is already in the
                 * descriptor expires here before checkOpen reads it, and the
                 * service keeps a channel the client forgot. */
                if (timed) chan.expire(now);
                if (gen != this.listGen || chan.state == CHAN_CLOSED) {
                    /* expired; the list may have changed */
                } else if (chan.state == CHAN_OPENING) {
                    chan.checkOpen();
                } else {
                    chan.consume();
                    if (chan.state == CHAN_OPEN) chan.admit();
                    if (chan.state == CHAN_OPEN || chan.state == CHAN_CLOSING) chan.flush();
                }
                /* A callback that closed a channel changed the list: start
                 * over; each step above is idempotent. */
                chan = gen == this.listGen ? next : this.chans;
            }
            this.attRetry();
        } while (this.repoll);
        this.polling = false;
    }

    /**
     * The service at `endpoint` ended (WASMOS_IPC_HANGUP naming it). The
     * completions it published before it ended sit in this client's own CQ
     * and are delivered first, so a request it answered ends with its answer;
     * then every channel to it ends, failing what is still outstanding or
     * backlogged with WASMOS_PEER_GONE, and its attachments are forgotten,
     * since its borrows went with it.
     */
    onHangup(endpoint: i32): void {
        if (endpoint == IPC_ENDPOINT_NONE) return;
        let chan = this.chans;
        while (chan !== null) {
            const gen = this.listGen;
            const next: Channel | null = chan.next;
            if (chan.serviceEp == endpoint) chan.consume();
            chan = gen == this.listGen ? next : this.chans;
        }
        for (;;) {
            let c = this.chans;
            while (c !== null && c.serviceEp != endpoint) c = c.next;
            if (c === null) break;
            if (c.state == CHAN_OPENING) {
                c.openFailed(WASMOS_PEER_GONE);
            } else if (c.state == CHAN_CLOSED) {
                /* A close that expired, its ATTACHED requests waiting for this. */
                c.finish(WASMOS_PEER_GONE, 0);
            } else {
                const closing = c.state == CHAN_CLOSING;
                if (!closing) c.status = WASMOS_PEER_GONE;
                c.finish(WASMOS_PEER_GONE, closing ? 0 : WASMOS_PEER_GONE);
            }
        }
        let a = this.atts;
        while (a !== null) {
            const next = a.next;
            if (a.serviceEp == endpoint) this.attFree(a);
            a = next;
        }
    }

    unlink(chan: Channel): void {
        let prev: Channel | null = null;
        let cur = this.chans;
        while (cur !== null) {
            if (cur === chan) {
                if (prev === null) this.chans = cur.next;
                else prev.next = cur.next;
                this.listGen++;
                break;
            }
            prev = cur;
            cur = cur.next;
        }
        chan.next = null;
    }

    /* --- attachments --- */

    attFind(serviceEp: i32, bufferId: u32): ChanAtt | null {
        let a = this.atts;
        while (a !== null) {
            if (a.serviceEp == serviceEp && a.bufferId == bufferId) return a;
            a = a.next;
        }
        return null;
    }

    attFree(att: ChanAtt): void {
        if (att.retry) this.retryCount--;
        let prev: ChanAtt | null = null;
        let cur = this.atts;
        while (cur !== null) {
            if (cur === att) {
                if (prev === null) this.atts = cur.next;
                else prev.next = cur.next;
                break;
            }
            prev = cur;
            cur = cur.next;
        }
        if (att.ranges != 0) heap.free(att.ranges);
        att.ranges = 0;
        att.rangeCount = 0;
        att.rangeCap = 0;
        att.next = null;
        if (att.release) {
            att.release = false;
            xfer_buffer_release(<i32>att.bufferId);
        }
    }

    /* The last reference went: undo the borrow. A refusal with DMA_MAPPED
     * keeps the record for the poll's retry; any other answer, success
     * included, forgets it. Returns the unborrow's status. */
    attUnborrow(att: ChanAtt): i32 {
        const rc = att.borrowId != 0 ? xfer_buffer_unborrow(<i32>att.borrowId) : 0;
        if (rc == WASMOS_ERR_XFER_BUFFER_DMA_MAPPED) {
            if (!att.retry) {
                att.retry = true;
                this.retryCount++;
            }
            return rc;
        }
        this.attFree(att);
        return rc;
    }

    attUnref(att: ChanAtt): i32 {
        if (att.refs > 0) att.refs--;
        return att.refs == 0 ? this.attUnborrow(att) : 0;
    }

    private attRetry(): void {
        if (this.retryCount == 0) return;
        let a = this.atts;
        while (a !== null) {
            const next = a.next;
            if (a.retry && a.refs == 0) this.attUnborrow(a);
            a = next;
        }
    }
}

/* What ChanClient.forLoop failed with. */
let g_clientError: i32 = 0;

/* Take the range [off, off + len) of an attachment for one request. 0,
 * WASMOS_ERR_CHAN_NO_CAPACITY outside its extent, WASMOS_ERR_CHAN_NOT_ATTACHED
 * for an overlap with a held range. */
function attTakeRange(att: ChanAtt, off: u32, len: u32): i32 {
    if (<u64>off + len > <u64>att.size) return WASMOS_ERR_CHAN_NO_CAPACITY;
    for (let i: u32 = 0; i < att.rangeCount; ++i) {
        const a0 = <u64>load<u32>(att.ranges + <usize>i * 8);
        const a1 = a0 + load<u32>(att.ranges + <usize>i * 8 + 4);
        if (<u64>off < a1 && a0 < <u64>off + len) return WASMOS_ERR_CHAN_NOT_ATTACHED;
    }
    if (att.rangeCount == att.rangeCap) {
        const cap = att.rangeCap != 0 ? att.rangeCap * 2 : 4;
        att.ranges =
            att.ranges != 0 ? heap.realloc(att.ranges, <usize>cap * 8) : heap.alloc(<usize>cap * 8);
        att.rangeCap = cap;
    }
    store<u32>(att.ranges + <usize>att.rangeCount * 8, off);
    store<u32>(att.ranges + <usize>att.rangeCount * 8 + 4, len);
    att.rangeCount++;
    return 0;
}

function attDropRange(att: ChanAtt, off: u32, len: u32): void {
    for (let i: u32 = 0; i < att.rangeCount; ++i) {
        const at = att.ranges + <usize>i * 8;
        if (load<u32>(at) == off && load<u32>(at, 4) == len) {
            const last = att.ranges + <usize>(att.rangeCount - 1) * 8;
            store<u32>(at, load<u32>(last));
            store<u32>(at, load<u32>(last, 4), 4);
            att.rangeCount--;
            return;
        }
    }
}

/* ===================================================================== */
/* Channel                                                               */
/* ===================================================================== */

/**
 * A channel's client side (wasmos_sys_chan_t): caller-owned and reusable, live
 * while its client may still touch it -- until it is CLOSED with no request
 * outstanding (a close that passed its deadline keeps it until the service's
 * hangup while an ATTACHED request still holds its range).
 */
export class Channel {
    next: Channel | null = null;
    cl: ChanClient | null = null;
    state: u32 = 0;
    /** The open's status, then the reason the channel closed. */
    status: i32 = 0;
    serviceEp: i32 = -1;
    serviceDoorbell: i32 = -1;
    protocol: u32 = 0;
    sqBytes: u32 = 0;
    cqEntries: u32 = 0;
    inlineBytes: u32 = 0;
    maxRequest: u32 = 0;
    resultBytes: u32 = 0;
    slotBytes: u32 = 0;
    sqId: u32 = 0;
    cqId: u32 = 0;
    resId: u32 = 0;
    descId: u32 = 0;
    resBase: usize = 0;
    descBase: usize = 0;
    resBorrow: u32 = 0;
    sq: Ring = new Ring();
    cq: Ring = new Ring();
    hasDeadline: bool = false;
    deadlineTick: u32 = 0;
    onOpen: ChanStatusCallback | null = null;
    onClosed: ChanStatusCallback | null = null;
    closeOwed: bool = false;
    unflushed: bool = false;
    cqConsumed: bool = false;
    outstanding: u32 = 0;
    doneSlices: u32 = 0;
    nextToken: u32 = 0;
    /* The admitted requests (doubly linked), and the two backlog queues. */
    admitted: ChanOp | null = null;
    waitHead: ChanOp | null = null;
    waitTail: ChanOp | null = null;
    sliceHead: ChanOp | null = null;
    sliceTail: ChanOp | null = null;
    /* Free result space: holeCount (offset, length) pairs of holeCap, in
     * offset order, merged on release. */
    holes: usize = 0;
    holeCount: u32 = 0;
    holeCap: u32 = 0;
    /* A private copy of one CQ slot, slotCap bytes. */
    slotCopy: usize = 0;
    slotCap: u32 = 0;
    /* Ops no request uses. */
    private freeOps: ChanOp | null = null;

    /* The head of list 0 (admitted), 1 (general queue) or 2 (slice queue). */
    listHead(list: i32): ChanOp | null {
        return list == 0 ? this.admitted : list == 1 ? this.waitHead : this.sliceHead;
    }

    /* --- result space --- */

    /* Carve `len` bytes first-fit from the holes, splitting the one used.
     * True with the slice's offset in g_sliceOffset, false when nothing fits
     * now. */
    private sliceAlloc(len: u32): bool {
        for (let i: u32 = 0; i < this.holeCount; ++i) {
            const at = this.holes + <usize>i * 8;
            const hlen = load<u32>(at, 4);
            if (hlen < len) continue;
            const hoff = load<u32>(at);
            g_sliceOffset = hoff;
            store<u32>(at, hoff + len);
            store<u32>(at, hlen - len, 4);
            if (hlen == len) {
                memory.copy(at, at + 8, <usize>(this.holeCount - i - 1) * 8);
                this.holeCount--;
            }
            return true;
        }
        return false;
    }

    /* Give back a slice: insert it in offset order and merge it with its free
     * neighbours. The list was grown for the worst case at admission
     * (holesReserve), so a release never allocates. */
    private sliceFree(off: u32, len: u32): void {
        let at: u32 = 0;
        while (at < this.holeCount && load<u32>(this.holes + <usize>at * 8) < off) at++;
        const prev = this.holes + <usize>(at - 1) * 8;
        const cur = this.holes + <usize>at * 8;
        const mergePrev = at > 0 && load<u32>(prev) + load<u32>(prev, 4) == off;
        const mergeNext = at < this.holeCount && off + len == load<u32>(cur);
        if (mergePrev && mergeNext) {
            store<u32>(prev, load<u32>(prev, 4) + len + load<u32>(cur, 4), 4);
            memory.copy(cur, cur + 8, <usize>(this.holeCount - at - 1) * 8);
            this.holeCount--;
        } else if (mergePrev) {
            store<u32>(prev, load<u32>(prev, 4) + len, 4);
        } else if (mergeNext) {
            store<u32>(cur, off);
            store<u32>(cur, load<u32>(cur, 4) + len, 4);
        } else {
            memory.copy(cur + 8, cur, <usize>(this.holeCount - at) * 8);
            store<u32>(cur, off);
            store<u32>(cur, len, 4);
            this.holeCount++;
        }
    }

    /* Room for one more hole than the slices held could ever leave: n slices
     * outstanding leave at most n + 1 holes. */
    private holesReserve(): void {
        const want = this.outstanding + this.doneSlices + 2;
        if (this.holeCap >= want) return;
        let cap = this.holeCap != 0 ? this.holeCap * 2 : 8;
        while (cap < want) cap *= 2;
        this.holes =
            this.holes != 0 ? heap.realloc(this.holes, <usize>cap * 8) : heap.alloc(<usize>cap * 8);
        this.holeCap = cap;
    }

    /* --- ops --- */

    /* A pooled op for one submission, its record big enough for this
     * channel's largest request. */
    private opTake(opcode: u32, cb: ChanOpCallback, flags: u32): ChanOp {
        let op = this.freeOps;
        if (op !== null) {
            this.freeOps = op.next;
        } else {
            op = new ChanOp();
        }
        const need = CHAN_REQUEST_BYTES + this.maxRequest;
        if (op.payloadCap < need) {
            op.payload = op.payload != 0 ? heap.realloc(op.payload, need) : heap.alloc(need);
            op.payloadCap = need;
        }
        if (op.inlineCap < this.inlineBytes) {
            op.inlineCopy =
                op.inlineCopy != 0
                    ? heap.realloc(op.inlineCopy, this.inlineBytes)
                    : heap.alloc(this.inlineBytes);
            op.inlineCap = this.inlineBytes;
        }
        op.status = 0;
        op.opcode = opcode;
        op.reply0 = 0;
        op.reply1 = 0;
        op.reply2 = 0;
        op.reply3 = 0;
        op.resultLength = 0;
        op.result = 0;
        op.holdsSlice = false;
        op.chan = this;
        op.next = null;
        op.prev = null;
        op.cb = cb;
        op.state = OP_FREE;
        op.flags = flags;
        op.token = 0;
        op.length = 0;
        op.target = CHAN_RESULT_INLINE;
        op.resultMax = 0;
        op.resultBufferId = 0;
        op.resultOffset = 0;
        op.att = null;
        op.copyToRange = false;
        op.inputRange = false;
        op.rangeOffset = 0;
        op.rangeCapacity = 0;
        op.hasDeadline = false;
        op.deadlineTick = 0;
        op.ended = false;
        op.endPending = false;
        op.endStatus = 0;
        op.inCallback = false;
        return op;
    }

    /* Back to the pool: nothing refers to it any more. */
    private opFree(op: ChanOp): void {
        op.cb = null;
        op.att = null;
        op.state = OP_FREE;
        op.prev = null;
        op.next = this.freeOps;
        this.freeOps = op;
    }

    private static qPush(chan: Channel, slice: bool, op: ChanOp): void {
        op.next = null;
        const tail = slice ? chan.sliceTail : chan.waitTail;
        op.prev = tail;
        if (tail !== null) tail.next = op;
        else if (slice) chan.sliceHead = op;
        else chan.waitHead = op;
        if (slice) chan.sliceTail = op;
        else chan.waitTail = op;
    }

    /* Take `op` off list 0 (admitted, no tail), 1 or 2. */
    private qRemove(list: i32, op: ChanOp): void {
        const prev = op.prev;
        const next = op.next;
        if (prev === null) {
            if (list == 0) this.admitted = next;
            else if (list == 1) this.waitHead = next;
            else this.sliceHead = next;
        } else {
            prev.next = next;
        }
        if (next !== null) {
            next.prev = prev;
        } else if (list == 1) {
            this.waitTail = prev;
        } else if (list == 2) {
            this.sliceTail = prev;
        }
        op.next = null;
        op.prev = null;
    }

    private admittedPush(op: ChanOp): void {
        op.prev = null;
        op.next = this.admitted;
        const head = this.admitted;
        if (head !== null) head.prev = op;
        this.admitted = op;
    }

    /* What a request holds besides its CQ slot: its range and its attachment
     * reference. Released before its end is reported. */
    private opReleaseRange(op: ChanOp): void {
        const att = op.att;
        if (att === null) return;
        op.att = null;
        attDropRange(att, op.rangeOffset, op.rangeCapacity);
        (<ChanClient>this.cl).attUnref(att);
    }

    /* The service may still touch the request's range once it has taken the
     * record: an ATTACHED result's, written, or an INPUT target's, read. */
    private static rangeLive(op: ChanOp): bool {
        return op.target == CHAN_RESULT_ATTACHED || op.inputRange;
    }

    /* Report a request's end: run its callback once, then return the op to
     * the pool unless it is still admitted (returned when its late completion
     * arrives) or holds a slice (returned at releaseResult). */
    private opEnd(op: ChanOp, status: i32): void {
        if (op.ended) return;
        op.ended = true;
        op.endPending = false;
        op.status = status;
        const cb = op.cb;
        if (cb !== null) {
            op.inCallback = true;
            cb.call(op);
            op.inCallback = false;
        }
        if (op.state != OP_ADMITTED && !op.holdsSlice) this.opFree(op);
    }

    /* An admitted request leaves the admitted list for good: it gives back
     * its slot, its token and -- unless it delivered a SLICE result -- its
     * slice. */
    private opUnadmit(op: ChanOp, keepSlice: bool): void {
        this.qRemove(0, op);
        this.outstanding--;
        op.state = OP_FREE;
        if (op.target == CHAN_RESULT_SLICE && op.resultMax != 0 && !keepSlice) {
            this.sliceFree(op.resultOffset, op.resultMax);
        }
    }

    private tokenInUse(token: u32): bool {
        let op = this.admitted;
        while (op !== null) {
            if (op.token == token) return true;
            op = op.next;
        }
        return false;
    }

    private takeToken(): u32 {
        let t: u32;
        do {
            t = ++this.nextToken;
        } while (t == 0 || this.tokenInUse(t));
        return t;
    }

    /* Put the head of queue `list` (1 general, 2 slice) into the SQ when
     * everything it needs is free: a CQ slot (one is kept for the close
     * acknowledgement), SQ room for its record and, for a SLICE, its slice.
     * All or nothing. A full SQ arms the ring's wait for room, which the
     * service answers with a ring after its next drain. */
    private tryAdmit(list: i32, op: ChanOp): bool {
        if (this.outstanding + 1 >= this.cqEntries) return false;
        const need: u32 = 4 + CHAN_REQUEST_BYTES + op.length;
        let room = this.sq.space();
        if (room < 0) {
            this.closeInternal(WASMOS_ERR_CHAN_PROTOCOL);
            return false;
        }
        if (<u32>room < need) {
            /* Armed on every attempt that finds too little room: a wake
             * answers the wait, so one still short after it needs a new one. */
            room = <i64>this.sq.armSpace();
            if (<u32>room < need) return false;
        }
        if (op.target == CHAN_RESULT_SLICE) {
            this.holesReserve();
            if (!this.sliceAlloc(op.resultMax)) return false;
            op.resultOffset = g_sliceOffset;
        }
        op.token = this.takeToken();
        const hdr = changetype<ChanRequest>(op.payload);
        hdr.token = op.token;
        hdr.opcode = op.opcode;
        hdr.length = op.length;
        hdr.resultTarget = op.target;
        hdr.resultMax = op.resultMax;
        hdr.resultBufferId = op.target == CHAN_RESULT_ATTACHED ? op.resultBufferId : 0;
        hdr.resultOffset = op.target == CHAN_RESULT_INLINE ? 0 : op.resultOffset;
        if (!this.sq.writeRecordDeferred(op.payload, CHAN_REQUEST_BYTES + op.length)) {
            if (op.target == CHAN_RESULT_SLICE) this.sliceFree(op.resultOffset, op.resultMax);
            return false;
        }
        this.unflushed = true;
        this.outstanding++;
        this.qRemove(list, op);
        op.state = OP_ADMITTED;
        this.admittedPush(op);
        return true;
    }

    /* Admit from the head of the general queue while it can, then from the
     * head of the slice queue: a request that needs no result space never
     * waits behind one that does. */
    admit(): void {
        let progress = true;
        while (progress && this.state == CHAN_OPEN) {
            progress = false;
            while (this.state == CHAN_OPEN) {
                const head = this.waitHead;
                if (head === null || !this.tryAdmit(1, head)) break;
                progress = true;
            }
            while (this.state == CHAN_OPEN) {
                const head = this.sliceHead;
                if (head === null || !this.tryAdmit(2, head)) break;
                progress = true;
            }
        }
    }

    /**
     * Publish what is stored (wasmos_sys_chan_flush): an owed close record
     * first, then the CQ read before the SQ write -- a slot counts as free for
     * a new admission only once its read is published, so every request the
     * service sees was admitted against a CQ read at least as new as the one
     * it then loads -- and ring the service once when records went out.
     */
    flush(): void {
        if (this.state != CHAN_OPEN && this.state != CHAN_CLOSING) return;
        if (this.closeOwed) {
            const close = changetype<ChanRequest>(CLOSE_RECORD);
            memory.fill(CLOSE_RECORD, 0, CHAN_REQUEST_BYTES);
            close.opcode = CHAN_CLOSE;
            if (this.sq.writeRecordDeferred(CLOSE_RECORD, CHAN_REQUEST_BYTES)) {
                this.closeOwed = false;
                this.unflushed = true;
            } else {
                this.sq.armSpace();
            }
        }
        if (this.cqConsumed) {
            this.cq.publishRead();
            this.cqConsumed = false;
        }
        if (this.unflushed) {
            this.sq.publish();
            this.unflushed = false;
            ipc_notify(this.serviceDoorbell);
        }
    }

    /* Copy the payload behind the header gap and queue the request in its
     * class's queue, then admit and, without CHAN_NO_RING, flush. */
    private enqueue(op: ChanOp, payload: usize, length: u32, timeoutMs: i32): void {
        if (length != 0) memory.copy(op.payload + CHAN_REQUEST_BYTES, payload, length);
        op.length = length;
        if (timeoutMs > 0) {
            op.hasDeadline = true;
            op.deadlineTick = deadlineTick(timeoutMs);
        }
        if (op.target == CHAN_RESULT_SLICE) {
            op.state = OP_WAIT_SLICE;
            Channel.qPush(this, true, op);
        } else {
            op.state = OP_WAIT;
            Channel.qPush(this, false, op);
        }
        this.admit();
        if ((op.flags & CHAN_NO_RING) == 0) this.flush();
        if (timeoutMs > 0) (<ChanClient>this.cl).arm();
    }

    /**
     * Submit a request whose result goes inline (resultMax up to inlineBytes)
     * or to a slice of the result buffer (wasmos_sys_chan_submit_cb). The
     * payload is copied before the call returns. `cb` runs once at the
     * request's end. Returns 0, WASMOS_ERR_CHAN_CLOSED for a channel that is
     * not open, or WASMOS_ERR_CHAN_NO_CAPACITY for a payload over maxRequest
     * or a result the channel can never hold.
     */
    submit(
        opcode: u32,
        payload: usize,
        length: u32,
        resultMax: u32,
        timeoutMs: i32,
        flags: u32,
        cb: ChanOpCallback,
    ): i32 {
        if (this.state != CHAN_OPEN) return WASMOS_ERR_CHAN_CLOSED;
        if (length > this.maxRequest) return WASMOS_ERR_CHAN_NO_CAPACITY;
        let target = CHAN_RESULT_INLINE;
        if (resultMax > this.inlineBytes) {
            if (this.resultBytes == 0 || resultMax > this.resultBytes) {
                return WASMOS_ERR_CHAN_NO_CAPACITY;
            }
            target = CHAN_RESULT_SLICE;
        }
        const cl = this.cl;
        if (cl !== null) cl.live();
        const op = this.opTake(opcode, cb, flags);
        op.target = target;
        op.resultMax = resultMax;
        this.enqueue(op, payload, length, timeoutMs);
        return 0;
    }

    /**
     * Submit a request naming a range of a buffer attached with attachBuffer
     * (wasmos_sys_chan_submit_to_cb with upstream_borrow 0). `rights` with
     * CHAN_WRITE is a RESULT target of `capacity` bytes: above inlineBytes the
     * service writes it there (ATTACHED); at or below, it rides inline and the
     * library copies it into the range. CHAN_READ alone is an INPUT target the
     * service reads, lent whatever its size, with no result. The submission
     * holds one reference on the attachment and the range until the service
     * can no longer touch it. Returns 0, WASMOS_ERR_CHAN_CLOSED,
     * WASMOS_ERR_CHAN_NO_CAPACITY (a payload over maxRequest, a range outside
     * the attachment), or WASMOS_ERR_CHAN_NOT_ATTACHED (no attachment with
     * those rights, or a range overlapping a held one).
     */
    submitTo(
        opcode: u32,
        payload: usize,
        length: u32,
        bufferId: u32,
        offset: u32,
        capacity: u32,
        rights: u32,
        timeoutMs: i32,
        flags: u32,
        cb: ChanOpCallback,
    ): i32 {
        if (this.state != CHAN_OPEN) return WASMOS_ERR_CHAN_CLOSED;
        if (length > this.maxRequest) return WASMOS_ERR_CHAN_NO_CAPACITY;
        const cl = <ChanClient>this.cl;
        cl.live();
        if (rights == 0) rights = CHAN_WRITE;
        const input = (rights & CHAN_WRITE) == 0;
        const att = cl.attFind(this.serviceEp, bufferId);
        if (att === null || att.refs == 0 || (rights & ~att.rights) != 0) {
            return WASMOS_ERR_CHAN_NOT_ATTACHED;
        }
        att.refs++;
        const rc = attTakeRange(att, offset, capacity);
        if (rc != 0) {
            cl.attUnref(att);
            return rc;
        }
        const op = this.opTake(opcode, cb, flags);
        op.att = att;
        op.rangeOffset = offset;
        op.rangeCapacity = capacity;
        op.resultMax = capacity;
        op.resultBufferId = bufferId;
        if (input) {
            op.target = CHAN_RESULT_INLINE;
            op.resultMax = 0;
            op.inputRange = true;
        } else if (capacity <= this.inlineBytes) {
            op.target = CHAN_RESULT_INLINE;
            op.copyToRange = true;
        } else {
            op.target = CHAN_RESULT_ATTACHED;
            op.resultOffset = offset;
        }
        this.enqueue(op, payload, length, timeoutMs);
        return 0;
    }

    /* End a request early with `status` (TIMEOUT): a waiting one is removed;
     * an admitted one keeps its token, slot and slice until the late
     * completion. An INLINE or SLICE request ends now; one whose range the
     * service may still touch ends when it no longer can. */
    private opAbort(op: ChanOp, status: i32): void {
        if (op.ended || op.endPending) return;
        op.hasDeadline = false;
        if (op.state == OP_WAIT) {
            this.qRemove(1, op);
            op.state = OP_FREE;
            this.opReleaseRange(op);
            this.opEnd(op, status);
            return;
        }
        if (op.state == OP_WAIT_SLICE) {
            this.qRemove(2, op);
            op.state = OP_FREE;
            this.opEnd(op, status);
            return;
        }
        if (op.state != OP_ADMITTED) return;
        if (Channel.rangeLive(op)) {
            op.endPending = true;
            op.endStatus = status;
            return;
        }
        this.opReleaseRange(op);
        this.opEnd(op, status);
    }

    /**
     * Give back a SLICE result once the caller has read it
     * (wasmos_sys_chan_release_result). The result buffer of a closed channel
     * is released with its last slice.
     */
    releaseResult(op: ChanOp): void {
        if (op.holdsSlice) {
            op.holdsSlice = false;
            this.sliceFree(op.resultOffset, op.resultMax);
            this.doneSlices--;
            if (this.state == CHAN_CLOSED && this.doneSlices == 0 && this.resId != 0) {
                xfer_buffer_release(<i32>this.resId);
                this.resId = 0;
                this.resBase = 0;
            }
        }
        if (op.ended && op.state != OP_ADMITTED && !op.inCallback) this.opFree(op);
    }

    /* --- open, close, teardown --- */

    /* Another channel to the same service still uses the ring grant. */
    private serviceShared(): bool {
        let c = (<ChanClient>this.cl).chans;
        while (c !== null) {
            if (c !== this && c.serviceEp == this.serviceEp && c.state != CHAN_CLOSED) return true;
            c = c.next;
        }
        return false;
    }

    /* Release the library's buffers (revoking every borrow of them) and the
     * service's ring grant unless another channel to it remains. The result
     * buffer stays while a DONE slice is held: it goes with the last one. */
    private releaseBuffers(): void {
        if (this.descId != 0) xfer_buffer_release(<i32>this.descId);
        if (this.sqId != 0) xfer_buffer_release(<i32>this.sqId);
        if (this.cqId != 0) xfer_buffer_release(<i32>this.cqId);
        this.descId = 0;
        this.sqId = 0;
        this.cqId = 0;
        this.descBase = 0;
        if (this.resId != 0 && this.doneSlices == 0) {
            xfer_buffer_release(<i32>this.resId);
            this.resId = 0;
            this.resBase = 0;
        } else if (this.resId != 0 && this.resBorrow != 0) {
            xfer_buffer_unborrow(<i32>this.resBorrow);
        }
        this.resBorrow = 0;
        if (!this.serviceShared()) {
            const owner = ipc_endpoint_owner(this.serviceEp);
            if (owner > 0) ipc_notify_revoke((<ChanClient>this.cl).doorbell, owner);
        }
    }

    /* The service can no longer write anything of this channel's (its close
     * acknowledgement or its end arrived): end every request still admitted
     * -- an ATTACHED one now that its range is safe -- and every backlogged
     * one, release the buffers, and run the close callback last. */
    finish(opStatus: i32, closeStatus: i32): void {
        if (this.state == CHAN_OPEN) this.state = CHAN_CLOSING;
        while (this.admitted !== null) {
            const op = <ChanOp>this.admitted;
            this.opUnadmit(op, false);
            this.opReleaseRange(op);
            if (op.ended) {
                this.opFree(op);
                continue;
            }
            this.opEnd(op, op.endPending ? op.endStatus : opStatus);
        }
        this.endBacklog(opStatus);
        this.releaseBuffers();
        (<ChanClient>this.cl).unlink(this);
        this.state = CHAN_CLOSED;
        if (closeStatus != 0 || this.status == 0) {
            this.status = closeStatus != 0 ? closeStatus : WASMOS_ERR_CHAN_CLOSED;
        }
        const cb = this.onClosed;
        this.onClosed = null;
        if (cb !== null) cb.call(closeStatus);
    }

    /* Fail and remove every backlogged request: they hold nothing. */
    private endBacklog(status: i32): void {
        while (this.waitHead !== null) {
            const op = <ChanOp>this.waitHead;
            this.qRemove(1, op);
            op.state = OP_FREE;
            this.opReleaseRange(op);
            this.opEnd(op, status);
        }
        while (this.sliceHead !== null) {
            const op = <ChanOp>this.sliceHead;
            this.qRemove(2, op);
            op.state = OP_FREE;
            this.opEnd(op, status);
        }
    }

    /* Start closing: queue the close record, end every outstanding request
     * with `status` now -- one whose range the service may still touch when
     * it can no longer -- and remove the backlog. Every reservation stays
     * until the acknowledgement or the hangup. */
    closeInternal(status: i32): void {
        if (this.state != CHAN_OPEN) return;
        this.state = CHAN_CLOSING;
        this.status = status;
        this.endBacklog(status);
        let op = this.admitted;
        while (op !== null) {
            if (!op.ended && !op.endPending && Channel.rangeLive(op)) {
                op.endPending = true;
                op.endStatus = status;
            }
            op = op.next;
        }
        op = this.admitted;
        while (op !== null) {
            const next: ChanOp | null = op.next;
            if (!op.ended && !op.endPending) {
                this.opReleaseRange(op);
                this.opEnd(op, status);
            }
            op = next;
        }
        this.closeOwed = true;
        this.flush();
    }

    /**
     * Close the channel (wasmos_sys_chan_close_cb): every outstanding request
     * ends with WASMOS_ERR_CHAN_CLOSED now (one whose range the service may
     * still touch, when it no longer can), the close record goes out, and
     * `onClosed` runs with 0 at the service's acknowledgement or its end. With
     * a deadline that passes first it runs with WASMOS_TIMEOUT and the
     * library's own buffers are released. Returns 0, or WASMOS_ERR_CHAN_CLOSED
     * for a channel that is not open.
     */
    close(timeoutMs: i32, onClosed: ChanStatusCallback | null): i32 {
        if (this.state != CHAN_OPEN) return WASMOS_ERR_CHAN_CLOSED;
        const cl = <ChanClient>this.cl;
        cl.live();
        this.onClosed = onClosed;
        this.hasDeadline = timeoutMs > 0;
        if (timeoutMs > 0) this.deadlineTick = deadlineTick(timeoutMs);
        this.closeInternal(WASMOS_ERR_CHAN_CLOSED);
        if (timeoutMs > 0) cl.arm();
        return 0;
    }

    /* The close's deadline passed with no acknowledgement: release the
     * library's own buffers -- revoking every borrow of them -- and give back
     * every request's token, slot and slice. A request whose range the
     * service may still touch keeps it: it ends at the service's hangup, and
     * the channel stays on the client's list until then. */
    private closeExpired(): void {
        this.hasDeadline = false;
        let op = this.admitted;
        while (op !== null) {
            const next: ChanOp | null = op.next;
            if (!Channel.rangeLive(op)) {
                this.opUnadmit(op, false);
                this.opReleaseRange(op);
                if (op.ended) this.opFree(op);
                else this.opEnd(op, this.status);
            }
            op = next;
        }
        this.releaseBuffers();
        this.state = CHAN_CLOSED;
        if (this.admitted === null) (<ChanClient>this.cl).unlink(this);
        const cb = this.onClosed;
        this.onClosed = null;
        if (cb !== null) cb.call(WASMOS_TIMEOUT);
    }

    /* An open that did not complete: release everything it made, then
     * report. */
    openFailed(status: i32): void {
        this.releaseBuffers();
        if (this.resId != 0) {
            xfer_buffer_release(<i32>this.resId);
            this.resId = 0;
            this.resBase = 0;
        }
        (<ChanClient>this.cl).unlink(this);
        this.state = CHAN_CLOSED;
        this.status = status;
        const cb = this.onOpen;
        this.onOpen = null;
        if (cb !== null) cb.call(status);
    }

    /* A new owned transfer object of at least `size` bytes, mapped and
     * zeroed: its id in g_acqId, its window in g_acqBase. 0 or the code of
     * the acquire or the map. */
    private static acquire(size: u32): i32 {
        const id = xfer_buffer_acquire(<i32>size);
        if (id < 0) return id;
        const off = xfer_buffer_map(id);
        if (off < 0) {
            xfer_buffer_release(id);
            return off;
        }
        /* The kernel rounds an acquire up to whole pages (abi/hostcalls.yaml,
         * xfer_buffer_acquire). */
        const real = (size + 4095) & ~4095;
        memory.fill(<usize>off, 0, real);
        g_acqId = <u32>id;
        g_acqBase = <usize>off;
        g_acqSize = real;
        return 0;
    }

    /**
     * Whether the channel holds nothing and is on no client's list: never
     * opened, or CLOSED with no request the service may still touch. Only an
     * idle channel opens.
     */
    idle(): bool {
        return this.state == 0 || (this.state == CHAN_CLOSED && this.admitted === null);
    }

    /**
     * Open a channel to `serviceEp` on `loop`'s client, made by the loop's
     * first open (wasmos_sys_chan_open_loop_cb): grant the service a ring,
     * acquire, map, initialise and lend the SQ, CQ and result buffer, await the
     * service's end, and lend the open descriptor with OFFER. `onOpen` runs
     * with 0 once the service accepts, or with the code that ended the open
     * (the descriptor's, WASMOS_PEER_GONE, WASMOS_TIMEOUT past `timeoutMs`).
     * Returns 0, or the code a step failed with before anything was offered
     * (then `onOpen` does not run and the channel is CLOSED with nothing
     * held). A channel that is not idle (see idle()) is refused WASMOS_INVAL
     * and left as it is.
     */
    open(
        loop: EventLoop,
        serviceEp: i32,
        protocol: u32,
        params: ChanParams,
        timeoutMs: i32,
        onOpen: ChanStatusCallback | null,
    ): i32 {
        if (!this.idle()) return WASMOS_INVAL;
        const cl = ChanClient.forLoop(loop);
        if (cl === null) return g_clientError;
        let sq = params.sqBytes != 0 ? params.sqBytes : 4096;
        let cqn = params.cqEntries != 0 ? params.cqEntries : 64;
        let inl = params.inlineBytes;
        if (inl == 0) inl = 256;
        else if (inl == 0xffffffff) inl = 0;
        let maxReq = params.maxRequest != 0 ? params.maxRequest : 1024;
        if (
            sq == 0 ||
            (sq & (sq - 1)) != 0 ||
            sq > RB_MAX_CAPACITY ||
            cqn < 2 ||
            (cqn & (cqn - 1)) != 0 ||
            (inl & 3) != 0 ||
            <u64>4 + CHAN_REQUEST_BYTES + maxReq > <u64>sq ||
            <u64>RB_HDR_BYTES + <u64>cqn * (CHAN_COMPLETION_BYTES + inl) > 0xffffffff
        ) {
            return WASMOS_ERR_CHAN_BAD_OPEN;
        }
        this.next = null;
        this.cl = cl;
        this.state = CHAN_OPENING;
        this.status = 0;
        this.serviceEp = serviceEp;
        this.serviceDoorbell = -1;
        this.protocol = protocol;
        this.sqBytes = sq;
        this.cqEntries = cqn;
        this.inlineBytes = inl;
        this.maxRequest = maxReq;
        this.resultBytes = params.resultBytes;
        this.slotBytes = CHAN_COMPLETION_BYTES + inl;
        this.sqId = this.cqId = this.resId = this.descId = 0;
        this.resBase = this.descBase = 0;
        this.resBorrow = 0;
        this.hasDeadline = timeoutMs > 0;
        if (timeoutMs > 0) this.deadlineTick = deadlineTick(timeoutMs);
        this.onOpen = onOpen;
        this.onClosed = null;
        this.closeOwed = false;
        this.unflushed = false;
        this.cqConsumed = false;
        this.outstanding = 0;
        this.doneSlices = 0;
        this.nextToken = 0;
        this.admitted = null;
        this.waitHead = this.waitTail = null;
        this.sliceHead = this.sliceTail = null;
        if (this.slotCap < this.slotBytes) {
            this.slotCopy =
                this.slotCopy != 0
                    ? heap.realloc(this.slotCopy, this.slotBytes)
                    : heap.alloc(this.slotBytes);
            this.slotCap = this.slotBytes;
        }
        this.holeCount = 0;
        if (this.resultBytes != 0) {
            this.holesReserve();
            store<u32>(this.holes, 0);
            store<u32>(this.holes, this.resultBytes, 4);
            this.holeCount = 1;
        }
        this.next = cl.chans;
        cl.chans = this;

        const rw = CHAN_READ | CHAN_WRITE;
        let rc = ipc_notify_grant(cl.doorbell, serviceEp);
        if (rc >= 0) rc = Channel.acquire(RB_HDR_BYTES + sq);
        let sqBase: usize = 0;
        let sqSize: u32 = 0;
        if (rc >= 0) {
            this.sqId = g_acqId;
            sqBase = g_acqBase;
            sqSize = g_acqSize;
            rc = Channel.acquire(RB_HDR_BYTES + cqn * this.slotBytes);
        }
        if (rc >= 0) {
            this.cqId = g_acqId;
            if (!this.cq.init(g_acqBase, g_acqSize, cqn) || !this.sq.init(sqBase, sqSize, sq)) {
                rc = WASMOS_ERR_CHAN_BAD_OPEN;
            }
        }
        if (rc >= 0 && this.resultBytes != 0) {
            rc = Channel.acquire(this.resultBytes);
            if (rc >= 0) {
                this.resId = g_acqId;
                this.resBase = g_acqBase;
            }
        }
        if (rc >= 0) {
            rc = Channel.acquire(CHAN_OPEN_BYTES);
            if (rc >= 0) {
                this.descId = g_acqId;
                this.descBase = g_acqBase;
            }
        }
        if (rc >= 0) rc = xfer_buffer_borrow(serviceEp, <i32>this.sqId, rw);
        if (rc >= 0) rc = xfer_buffer_borrow(serviceEp, <i32>this.cqId, rw);
        if (rc >= 0 && this.resId != 0) {
            rc = xfer_buffer_borrow(serviceEp, <i32>this.resId, CHAN_WRITE);
            if (rc >= 0) this.resBorrow = <u32>rc;
        }
        /* The service's end arrives on the loop's receiver as a hangup. */
        if (rc >= 0) rc = ipc_peer_await(cl.hangupEndpoint, serviceEp);
        if (rc >= 0) {
            const d = changetype<ChanOpen>(this.descBase);
            d.magic = CHAN_OPEN_MAGIC;
            d.version = CHAN_OPEN_VERSION;
            d.bytes = <u16>CHAN_OPEN_BYTES;
            d.protocol = protocol;
            d.sqBufferId = this.sqId;
            d.cqBufferId = this.cqId;
            d.resultBufferId = this.resId;
            d.sqBytes = sq;
            d.cqEntries = cqn;
            d.inlineBytes = inl;
            d.maxRequest = maxReq;
            d.resultBytes = this.resultBytes;
            d.clientDoorbell = <u32>cl.doorbell;
            atomic.store<i32>(this.descBase + 48, WASMOS_ERR_CHAN_PENDING);
            /* Lent with OFFER: the kernel tells the service. */
            rc = xfer_buffer_borrow(serviceEp, <i32>this.descId, rw | CHAN_OFFER);
        }
        if (rc < 0) {
            this.onOpen = null;
            this.openFailed(rc);
            return rc;
        }
        if (timeoutMs > 0) cl.arm();
        return 0;
    }

    /* An opening channel's descriptor answered: take the service's doorbell,
     * or fail the open with the code it wrote. The descriptor goes either
     * way. The status word is stored last by the service and loaded first
     * here. */
    checkOpen(): void {
        let status = atomic.load<i32>(this.descBase + 48);
        if (status == WASMOS_ERR_CHAN_PENDING) return;
        const doorbell = atomic.load<i32>(this.descBase + 52);
        if (status > 0) status = WASMOS_ERR_CHAN_PROTOCOL;
        if (status != 0) {
            this.openFailed(status);
            return;
        }
        this.serviceDoorbell = doorbell;
        xfer_buffer_release(<i32>this.descId);
        this.descId = 0;
        this.descBase = 0;
        this.state = CHAN_OPEN;
        this.status = 0;
        this.hasDeadline = false;
        const cb = this.onOpen;
        this.onOpen = null;
        if (cb !== null) cb.call(0);
    }

    /* Deliver one validated completion, its header in the slot copy, to its
     * request. */
    private deliver(op: ChanOp): void {
        const c = changetype<ChanCompletion>(this.slotCopy);
        const keepSlice =
            !op.ended && !op.endPending && op.target == CHAN_RESULT_SLICE && c.resultLength != 0;
        this.opUnadmit(op, keepSlice);
        if (op.ended) {
            this.opReleaseRange(op);
            this.opFree(op);
            return;
        }
        op.opcode = c.opcode;
        op.reply0 = c.reply0;
        op.reply1 = c.reply1;
        op.reply2 = c.reply2;
        op.reply3 = c.reply3;
        op.resultLength = c.resultLength;
        if (op.endPending) {
            op.resultLength = 0;
            this.opReleaseRange(op);
            this.opEnd(op, op.endStatus);
            return;
        }
        const inline = this.slotCopy + CHAN_COMPLETION_BYTES;
        if (op.target == CHAN_RESULT_INLINE && c.resultLength != 0) {
            const att = op.att;
            if (op.copyToRange && att !== null) {
                const rc = xfer_buffer_write(
                    <i32>att.bufferId,
                    <i32>inline,
                    <i32>c.resultLength,
                    <i32>op.rangeOffset,
                );
                if (rc < 0 && c.status == 0) {
                    op.resultLength = 0;
                    this.opReleaseRange(op);
                    this.opEnd(op, rc);
                    return;
                }
            } else {
                memory.copy(op.inlineCopy, inline, c.resultLength);
                op.result = op.inlineCopy;
            }
        } else if (keepSlice) {
            op.holdsSlice = true;
            op.state = OP_DONE;
            op.result = this.resBase + op.resultOffset;
            this.doneSlices++;
        }
        this.opReleaseRange(op);
        this.opEnd(op, c.status);
    }

    /* Consume every published completion. A completion is matched only by
     * its token among the outstanding requests; anything else -- a corrupt
     * index, an unknown token, a mismatched opcode, a positive status, a
     * length over the request's range, an acknowledgement before the close
     * -- fails the channel with WASMOS_ERR_CHAN_PROTOCOL. Each slot is copied
     * out before it is checked. */
    consume(): void {
        for (;;) {
            if (this.state != CHAN_OPEN && this.state != CHAN_CLOSING) return;
            const avail = this.cq.avail(1);
            if (avail < 0) {
                this.closeInternal(WASMOS_ERR_CHAN_PROTOCOL);
                return;
            }
            if (avail == 0) return;
            const slot = this.cq.myRead & (this.cqEntries - 1);
            memory.copy(this.slotCopy, this.cq.data + <usize>slot * this.slotBytes, this.slotBytes);
            this.cq.consume(1);
            this.cqConsumed = true;
            const c = changetype<ChanCompletion>(this.slotCopy);
            if (c.token == 0 && c.opcode == CHAN_CLOSE) {
                if (this.state == CHAN_CLOSING && !this.closeOwed) {
                    this.cq.publishRead();
                    this.cqConsumed = false;
                    this.finish(this.status, 0);
                    return;
                }
                this.closeInternal(WASMOS_ERR_CHAN_PROTOCOL);
                return;
            }
            let op = this.admitted;
            while (op !== null && op.token != c.token) op = op.next;
            if (
                op === null ||
                op.opcode != c.opcode ||
                c.status > 0 ||
                c.resultLength > op.resultMax ||
                (op.target == CHAN_RESULT_INLINE && c.resultLength > this.inlineBytes)
            ) {
                this.closeInternal(WASMOS_ERR_CHAN_PROTOCOL);
                return;
            }
            this.deliver(op);
        }
    }

    /* End what has passed its deadline at `now`: the open, the close, and
     * every request (WASMOS_TIMEOUT). A callback may end the channel or change
     * the queues, so the scan starts over after each expiry. */
    expire(now: u32): void {
        if (this.hasDeadline && tickPassed(now, this.deadlineTick)) {
            if (this.state == CHAN_OPENING) {
                this.hasDeadline = false;
                this.openFailed(WASMOS_TIMEOUT);
                return;
            }
            if (this.state == CHAN_CLOSING) {
                this.closeExpired();
                return;
            }
            this.hasDeadline = false;
        }
        for (;;) {
            if (this.state != CHAN_OPEN && this.state != CHAN_CLOSING) return;
            let due: ChanOp | null = null;
            for (let list = 0; list < 3 && due === null; ++list) {
                let op = this.listHead(list);
                while (op !== null) {
                    if (
                        op.hasDeadline &&
                        !op.ended &&
                        !op.endPending &&
                        tickPassed(now, op.deadlineTick)
                    ) {
                        due = op;
                        break;
                    }
                    op = op.next;
                }
            }
            if (due === null) return;
            this.opAbort(due, WASMOS_TIMEOUT);
        }
    }

    /* --- attachments --- */

    /**
     * Lend an owned buffer of `size` bytes to this channel's service with
     * `rights` (wasmos_sys_chan_attach_buffer). A buffer already attached
     * there takes another reference, its rights a subset of the attachment's
     * (WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION otherwise). Returns 0,
     * WASMOS_ERR_CHAN_CLOSED, WASMOS_INVAL for no rights, or the borrow's
     * code.
     */
    attachBuffer(bufferId: u32, size: u32, rights: u32): i32 {
        if (rights == 0) return WASMOS_INVAL;
        if (this.state != CHAN_OPEN) return WASMOS_ERR_CHAN_CLOSED;
        const cl = <ChanClient>this.cl;
        let att = cl.attFind(this.serviceEp, bufferId);
        if (att !== null) {
            if ((rights & ~att.rights) != 0) return WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION;
            if (att.retry) {
                att.retry = false;
                cl.retryCount--;
            }
            att.release = false;
            att.refs++;
            att.callerRefs++;
            return 0;
        }
        const borrow = xfer_buffer_borrow(this.serviceEp, <i32>bufferId, <i32>rights);
        if (borrow < 0) return borrow;
        att = new ChanAtt();
        att.serviceEp = this.serviceEp;
        att.bufferId = bufferId;
        att.borrowId = <u32>borrow;
        att.rights = rights;
        att.size = size;
        att.refs = 1;
        att.callerRefs = 1;
        att.next = cl.atts;
        cl.atts = att;
        return 0;
    }

    /**
     * Drop the caller's reference on an attachment (wasmos_sys_chan_detach_now):
     * with the last reference and no range held the borrow is undone before
     * the call returns. Returns the unborrow's status (0 while references
     * remain), or WASMOS_ERR_CHAN_NOT_ATTACHED.
     */
    detachNow(bufferId: u32): i32 {
        const cl = this.cl;
        if (cl === null) return WASMOS_ERR_CHAN_NOT_ATTACHED;
        const att = cl.attFind(this.serviceEp, bufferId);
        if (att === null || att.callerRefs == 0) return WASMOS_ERR_CHAN_NOT_ATTACHED;
        att.callerRefs--;
        return cl.attUnref(att);
    }

    /**
     * Drop the caller's reference on an attachment of an owned buffer and
     * release the buffer once the attachment is forgotten: when the borrow is
     * undone (at once, or at the client poll that retries an unborrow the
     * kernel refused with WASMOS_ERR_XFER_BUFFER_DMA_MAPPED), or when the
     * service ends. A buffer with no attachment here is released at once.
     * Returns as detachNow.
     */
    detachRelease(bufferId: u32): i32 {
        const cl = this.cl;
        let att: ChanAtt | null = null;
        if (cl !== null) att = cl.attFind(this.serviceEp, bufferId);
        if (cl === null || att === null || att.callerRefs == 0) {
            xfer_buffer_release(<i32>bufferId);
            return WASMOS_ERR_CHAN_NOT_ATTACHED;
        }
        att.release = true;
        att.callerRefs--;
        return cl.attUnref(att);
    }
}

/* Out values of the helpers above, kept static so nothing allocates. */
let g_sliceOffset: u32 = 0;
let g_acqId: u32 = 0;
let g_acqBase: usize = 0;
let g_acqSize: u32 = 0;
/* The close record's bytes. */
const CLOSE_RECORD: usize = memory.data(28, 4);

/* Host harness for AssemblyScript unit tests.
 *
 * asc compiles the test to wasm; node instantiates it and calls the exported
 * runTests(), which returns 0 or a marker identifying the failed assertion.
 * `--runtime stub` modules have no GC and no WASI, so the only import the
 * coroutine test needs is abort.
 *
 * The `wasmos` import object below is a fake IPC fabric for tests that exercise
 * the event loop: per-endpoint message queues, received whole into guest memory
 * as the real ipc_recv_messages family does. It is inert for tests that never
 * call it.
 *
 * The `harness` module is the control surface the AS test drives it through --
 * plant a message, script a peer reply, make the next send fail, count blocking
 * waits. Keeping the script in the AS test rather than here means one dumb
 * fabric serves every case and the expectations live next to the assertions.
 */
import { readFileSync } from "node:fs";

const [wasmPath, label] = process.argv.slice(2);

/* Randomized case order, replayable via WASMOS_TEST_SEED. The guest exports
   only runTests(), so the case list and the shuffle live there
   (tests/unit/as/shuffle.ts); this side supplies the seed and prints what
   failed. */
const configuredSeed = process.env.WASMOS_TEST_SEED;
const testSeed = configuredSeed
  ? BigInt.asIntN(64, BigInt(configuredSeed))
  : BigInt.asIntN(64, BigInt(Date.now()) * 0x2545f4914f6cdd1dn);
const failedOrder = [];

/* endpoint -> queued messages, in arrival order. */
const queues = new Map();
/* The guest's linear memory, which the receive host calls write into. */
let memory = null;
let nextSelectId = 1;
const selects = new Map();

/* Test-controlled fabric behaviour. */
/* Destination whose sends fail; -1 disables it. Sends to any negative
   destination fail regardless, since an endpoint handle is never negative. */
let sendFailFrom = -1;
let waitCount = 0;
let sendCount = 0;
let recvCount = 0;
let selectBroken = false;
/* One scripted delivery performed the next time the guest blocks (either wait
 * variant), modelling a peer that replies while the guest is blocked. */
let onWait = null;
/* Timeouts the guest asked for, so a test can assert it blocked rather than
   spun, and for how long. */
let timeoutWaits = [];

/* The (waiter, awaited) pairs registered with ipc_peer_await, as "waiter:awaited"
   keys, and what the call answers (0 = accept). */
const peerAwaits = new Set();
let peerAwaitRc = 0;
/* Blocking receives (ipc_recv_messages) and thread_yield calls since the last
   reset. */
let blockingRecvs = 0;
let yields = 0;

/* mutex_try_lock answers 1 (held by another thread) this many times, then
   mutexFinalRc. */
let mutexBusyLeft = 0;
let mutexFinalRc = 0;
/* Notification counters by endpoint (ipc_notification_take reads and clears
 * one), the takes made, and the scheduler clock sched_ticks reports, which a
 * timed wait that times out advances by its timeout at WASMOS_SCHED_TICK_HZ. */
const bells = new Map();
let bellTakes = 0;
let ticks = 0;
const SCHED_TICK_HZ = 250;

/* wasmos_ipc_message_t (abi/hostcalls.yaml ipc_recv_messages): eight int32
 * words in this order, 32 bytes. The fabric writes them by this table, not by
 * how a binding declares its record, so a binding that reads the words in
 * another order reads the wrong fields. */
const WORD_ORDER = ["type", "requestId", "arg0", "arg1", "arg2", "arg3", "source", "destination"];
const MESSAGE_BYTES = 32;
const WASMOS_INVAL = -1;
const WASMOS_NOENT = -4;
const WASMOS_TIMEOUT = -5;

/* A fake kernel object store and a fake fs-manager serving the completion
 * channel protocol (docs/architecture/33-completion-ports.md) for the fs
 * client of wasmos.ts and the channel client of chan.ts
 * (test_as_fs_request.ts).
 *
 * Transfer buffers: xfer_buffer_acquire makes an object with a store of its
 * own; xfer_buffer_map places a window in pages grown for it at the end of the
 * guest memory (never part of the TLSF heap) and the object's bytes live there
 * from then on. Each borrow keeps its buffer, grantee and rights; an unborrow
 * ends it, or is refused WASMOS_ERR_XFER_BUFFER_DMA_MAPPED while dmaMapLent
 * marks its buffer mapped, and a release of a buffer whose live borrow is
 * marked mapped is counted (releasedMapped), as the kernel would refuse it.
 * Notification endpoints, grants and owner contexts are tracked only as far
 * as the tests observe them. Kernel objects persist across reset(), as the
 * guest's own records of them do.
 *
 * fs-manager: every reset() names a fresh fs-manager endpoint (fsEp), so the
 * guest's fs client meets a new fs-manager in every case and opens a channel
 * to it; fsRestart() names another, as a restarted fs-manager does (#817).
 * An OFFER borrow of an open descriptor is answered at once -- the service
 * doorbell and status 0, or the code fsOpenRefuse scripted -- and rings the
 * client's doorbell. A ring of a service doorbell drains that channel's SQ:
 * each request is answered by fsMode, its result written to the target the
 * record names (inline in the CQ slot, the slice in the result buffer, or the
 * attached buffer), and the client's doorbell is rung once per drain. A
 * record whose target the service library would refuse -- an unknown kind,
 * an inline result above the slot's inline bytes, a buffer id on an inline or
 * slice target, an attached range outside its buffer or in a buffer not lent
 * to this fs-manager WRITE, a WRITE's data buffer not lent READ -- completes
 * with that refusal and is counted (fsTargetRefusals). The close record is
 * acknowledged unless fsNoCloseAck. */
const FS_EP_BASE = 1000;
const FS_REPLY_ENDPOINT = 12;
const FS_OWNER_CONTEXT = 77;
const WASMOS_IPC_HANGUP = 0xff03;
const CHAN_OPEN_MAGIC = 0x4e414843;
const CHAN_CLOSE = 0xffffffff;
const CHAN_RESULT_INLINE = 0;
const CHAN_RESULT_SLICE = 1;
const CHAN_RESULT_ATTACHED = 2;
const BORROW_OFFER = 0x4;
const FS_IPC_OPEN_REQ = 0x400;
const FS_IPC_READ_REQ = 0x401;
const FS_IPC_CLOSE_REQ = 0x402;
const FS_IPC_STAT_REQ = 0x403;
const FS_IPC_SEEK_REQ = 0x405;
const FS_IPC_WRITE_REQ = 0x406;
const FS_IPC_READDIR_REQ = 0x410;
const FS_IPC_SYMLINK_REQ = 0x416;
const FS_IPC_READLINK_REQ = 0x417;
const WASMOS_ERR_XFER_BUFFER_RANGE = -0x000b0015;
const WASMOS_ERR_XFER_BUFFER_DMA_MAPPED = -0x000b0010;
const WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW = -0x000b0014;
const WASMOS_ERR_CHAN_NOT_LENT = -0x00360004;
const WASMOS_ERR_CHAN_PROTOCOL = -0x00360007;
const RIGHT_READ = 0x1;
const RIGHT_WRITE = 0x2;
const WASMOS_ERR_FS_SPAN_TOO_SMALL = -0x0004002c;
const FS_MODE_OK = 0; /* answer every request */
/* No answer: the request is held until the guest waits, then answered. */
const FS_MODE_ON_WAIT = 1;
/* No answer: fs-manager ends while the guest waits. Its hangup reaches the
   client's receiver only when it awaits fs-manager (ipc_peer_await). */
const FS_MODE_ENDS = 2;
/* The answer is published in the CQ without a ring, and fs-manager ends at
   once: the hangup arrives with the completion unannounced. */
const FS_MODE_ANSWER_THEN_ENDS = 3;
/* Every request completes with status fsStatus. */
const FS_MODE_STATUS = 4;
/* No answer, ever. */
const FS_MODE_HOLD = 5;
/* Every answer carries a token no request was given. */
const FS_MODE_BOGUS_TOKEN = 6;

let fsEp = FS_EP_BASE;
let fsResets = 0;
let fsMode = FS_MODE_OK;
let fsStatus = 0;
let fsOpenRefuse = 0;
let fsNoCloseAck = false;
/* Endpoints the kernel no longer has. */
const deadEndpoints = new Set();
/* reply0 the fake answers WRITE and SEEK with when set (else the count the
   WRITE carried, the offset the SEEK asked for). */
let fsReplyArg0 = null;
/* The fake file every READ reads from: byte i is (i * 7 + 3) & 0xff. */
let fsFileSize = 0;
let fsFilePos = 0;
/* The bytes every WRITE delivered, in order. */
let fsWritten = [];
/* The listing READDIR serves, as entries (each a line with its newline). */
let fsDirEntries = [];
let fsLinkTarget = "";
/* Counters and the last request's fields. */
let fsOffers = new Map();
let fsSubmissions = 0;
let fsCloses = 0;
let fsCloseAcks = 0;
let fsPlainSends = 0;
let fsLast = {};
let fsHeld = [];
let fsEnded = false;
/* Consecutive untimed waits that found nothing: a guest waiting for an answer
   that never comes is stopped instead of hanging the run. */
let emptyWaits = 0;

/* Kernel objects: transfer buffers, borrows, notification endpoints. */
const buffers = new Map();
let nextBufferId = 100;
let nextBorrowId = 5000;
let nextNotification = 200;
let nextServiceBell = 300;
/* Borrows by id: { buffer, grantee, flags, live }. */
const borrowTable = new Map();
/* Buffers whose borrows refuse their unborrow (dmaMapLent). */
let dmaMapped = new Set();
let releasedMapped = 0;
let fsTargetRefusals = 0;

/* Whether buffer `id` is lent to endpoint `ep` with `right`. */
function lentTo(id, ep, right) {
  for (const b of borrowTable.values()) {
    if (b.live && b.buffer === id && b.grantee === ep && (b.flags & right) !== 0) return true;
  }
  return false;
}

/* The refusal the service library answers `req` with, or 0. */
function targetRefusal(ch, req) {
  if (req.target === CHAN_RESULT_ATTACHED) {
    const b = buffers.get(req.resultBufferId);
    if (!b || req.resultOffset + req.resultMax > b.size) return WASMOS_ERR_CHAN_NOT_LENT;
    if (!lentTo(req.resultBufferId, ch.ep, RIGHT_WRITE)) return WASMOS_ERR_CHAN_NOT_LENT;
  } else if (req.target === CHAN_RESULT_INLINE || req.target === CHAN_RESULT_SLICE) {
    if (req.resultBufferId !== 0) return WASMOS_ERR_CHAN_PROTOCOL;
    if (req.target === CHAN_RESULT_INLINE && req.resultMax > ch.inline) return WASMOS_ERR_CHAN_PROTOCOL;
  } else {
    return WASMOS_ERR_CHAN_PROTOCOL;
  }
  if (req.opcode === FS_IPC_WRITE_REQ && req.payload.length >= 16) {
    const p = new DataView(req.payload.buffer, req.payload.byteOffset);
    const length = p.getUint32(4, true);
    const dataId = p.getUint32(8, true);
    if (dataId !== 0) {
      const b = buffers.get(dataId);
      if (!b || p.getUint32(12, true) + length > b.size) return WASMOS_ERR_CHAN_NOT_LENT;
      if (!lentTo(dataId, ch.ep, RIGHT_READ)) return WASMOS_ERR_CHAN_NOT_LENT;
    }
  }
  return 0;
}

/* Acquires of at least this many bytes fail with acquireRc (0 = none). */
let acquireFailAtLeast = 0;
let acquireRc = 0;
/* xfer_buffer_write answers this when negative. */
let xferWriteRc = 0;
/* Channels by service doorbell. */
const channels = new Map();

function mem8() {
  return new Uint8Array(memory.buffer);
}
function dv() {
  return new DataView(memory.buffer);
}

function bufferBytes(id) {
  const b = buffers.get(id);
  if (!b) return null;
  if (b.window !== null) return mem8().subarray(b.window, b.window + b.size);
  return b.store;
}

function endpointLive(ep) {
  return !deadEndpoints.has(ep);
}

function ring(endpoint) {
  bells.set(endpoint, (bells.get(endpoint) || 0) + 1);
}

/* The OFFER of an open descriptor: validate it the way the service library
   does as far as the tests need, record the channel, answer, ring. */
function offerOpen(grantee, descId) {
  fsOffers.set(grantee, (fsOffers.get(grantee) || 0) + 1);
  const desc = buffers.get(descId);
  if (!desc || desc.window === null) return;
  const d = dv();
  const at = desc.window;
  if (d.getUint32(at, true) !== CHAN_OPEN_MAGIC) return;
  const sq = buffers.get(d.getUint32(at + 12, true));
  const cq = buffers.get(d.getUint32(at + 16, true));
  const resId = d.getUint32(at + 20, true);
  const clientBell = d.getUint32(at + 44, true);
  if (fsOpenRefuse !== 0) {
    d.setInt32(at + 48, fsOpenRefuse, true);
    ring(clientBell);
    return;
  }
  const bell = nextServiceBell++;
  channels.set(bell, {
    ep: grantee,
    sqBase: sq.window,
    sqCap: d.getUint32(at + 24, true),
    cqBase: cq.window,
    cqEntries: d.getUint32(at + 28, true),
    inline: d.getUint32(at + 32, true),
    resId,
    clientBell,
    sqRead: 0,
    cqWrite: 0,
    closed: false,
  });
  d.setUint32(at + 52, bell, true);
  d.setInt32(at + 48, 0, true);
  ring(clientBell);
}

/* `n` bytes of the SQ data region from free-running position `pos`. */
function sqBytes(ch, pos, n) {
  const out = new Uint8Array(n);
  const m = mem8();
  for (let i = 0; i < n; i++) out[i] = m[ch.sqBase + 64 + ((pos + i) & (ch.sqCap - 1))];
  return out;
}

/* Publish one completion into the channel's CQ. */
function complete(ch, req, status, reply, result) {
  const slotBytes = 32 + ch.inline;
  const at = ch.cqBase + 64 + (ch.cqWrite & (ch.cqEntries - 1)) * slotBytes;
  const d = dv();
  const len = result ? result.length : 0;
  d.setUint32(at, req.token, true);
  d.setUint32(at + 4, req.opcode, true);
  d.setInt32(at + 8, status, true);
  d.setUint32(at + 12, len, true);
  for (let i = 0; i < 4; i++) d.setUint32(at + 16 + i * 4, (reply[i] || 0) >>> 0, true);
  if (len && status === 0) {
    if (req.target === CHAN_RESULT_INLINE) {
      mem8().set(result, at + 32);
    } else if (req.target === CHAN_RESULT_SLICE) {
      const res = buffers.get(ch.resId);
      mem8().set(result, res.window + req.resultOffset);
    } else {
      bufferBytes(req.resultBufferId).set(result, req.resultOffset);
    }
  }
  ch.cqWrite++;
  dv().setUint32(ch.cqBase + 16, ch.cqWrite, true);
}

function fileBytes(n) {
  const out = new Uint8Array(n);
  for (let i = 0; i < n; i++) out[i] = ((fsFilePos + i) * 7 + 3) & 0xff;
  return out;
}

function utf8(s) {
  return new TextEncoder().encode(s);
}

/* The answer to one request: [status, reply words, result bytes]. */
function answer(ch, req) {
  if (fsMode === FS_MODE_STATUS) return [fsStatus, [], null];
  const p = new DataView(req.payload.buffer);
  switch (req.opcode) {
    case FS_IPC_OPEN_REQ:
    case FS_IPC_STAT_REQ:
    case FS_IPC_SYMLINK_REQ:
    case FS_IPC_READLINK_REQ: {
      const pathLen = p.getUint32(0, true);
      fsLast.flags = p.getUint32(4, true);
      const secondLen = p.getUint32(8, true);
      const dec = new TextDecoder();
      fsLast.path = dec.decode(req.payload.subarray(16, 16 + pathLen));
      fsLast.second = secondLen
        ? dec.decode(req.payload.subarray(17 + pathLen, 17 + pathLen + secondLen))
        : "";
      if (req.opcode === FS_IPC_OPEN_REQ) return [0, [5], null];
      if (req.opcode === FS_IPC_STAT_REQ) return [0, [fsFileSize, 0x8000], null];
      if (req.opcode === FS_IPC_SYMLINK_REQ) return [0, [0], null];
      const target = utf8(fsLinkTarget).subarray(0, req.resultMax);
      return [0, [target.length], target];
    }
    case FS_IPC_CLOSE_REQ:
      return [0, [0], null];
    case FS_IPC_SEEK_REQ:
      return [0, [fsReplyArg0 !== null ? fsReplyArg0 : p.getInt32(4, true)], null];
    case FS_IPC_WRITE_REQ: {
      const length = p.getUint32(4, true);
      const dataId = p.getUint32(8, true);
      fsLast.writeLength = length;
      fsLast.writeBufferId = dataId;
      const data = dataId
        ? bufferBytes(dataId).subarray(p.getUint32(12, true), p.getUint32(12, true) + length)
        : req.payload.subarray(16, 16 + length);
      fsWritten.push(...data);
      return [0, [fsReplyArg0 !== null ? fsReplyArg0 : length], null];
    }
    case FS_IPC_READ_REQ: {
      const n = Math.min(req.resultMax, Math.max(0, fsFileSize - fsFilePos));
      const out = fileBytes(n);
      fsFilePos += n;
      return [0, [n], out];
    }
    case FS_IPC_READDIR_REQ: {
      let cursor = p.getUint32(0, true);
      const parts = [];
      let bytes = 0;
      let entries = 0;
      while (cursor < fsDirEntries.length) {
        const e = utf8(fsDirEntries[cursor]);
        if (bytes + e.length > req.resultMax) break;
        parts.push(e);
        bytes += e.length;
        entries++;
        cursor++;
      }
      const out = new Uint8Array(bytes);
      let at = 0;
      for (const e of parts) {
        out.set(e, at);
        at += e.length;
      }
      /* A backend refuses a chunk that takes not even the next line
         (wasmos/fs_listing.h). */
      if (entries === 0 && cursor < fsDirEntries.length) {
        return [WASMOS_ERR_FS_SPAN_TOO_SMALL, [], null];
      }
      const next = cursor < fsDirEntries.length ? cursor : 0;
      return [0, [0, bytes, entries, next], out];
    }
    default:
      return [0, [0], null];
  }
}

/* fs-manager ends: every channel to it is dropped and its end is delivered
   to the client's receiver when that awaits it. */
function fsEnds(ep) {
  fsEnded = true;
  deadEndpoints.add(ep);
  if (peerAwaits.has(`${FS_REPLY_ENDPOINT}:${ep}`)) {
    plant(FS_REPLY_ENDPOINT, WASMOS_IPC_HANGUP, 0, -1, ep, FS_OWNER_CONTEXT, 0, 0);
  }
}

/* Drain one channel's SQ (its service doorbell rang). */
function serve(ch) {
  const d = dv();
  const write = d.getUint32(ch.sqBase + 16, true);
  let answered = false;
  let endAfter = false;
  while (ch.sqRead !== write) {
    const len = new DataView(sqBytes(ch, ch.sqRead, 4).buffer).getUint32(0, true);
    const rec = sqBytes(ch, ch.sqRead + 4, len);
    ch.sqRead += 4 + len;
    const h = new DataView(rec.buffer);
    const req = {
      token: h.getUint32(0, true),
      opcode: h.getUint32(4, true),
      length: h.getUint32(8, true),
      target: h.getUint32(12, true),
      resultMax: h.getUint32(16, true),
      resultBufferId: h.getUint32(20, true),
      resultOffset: h.getUint32(24, true),
      payload: rec.slice(28, 28 + h.getUint32(8, true)),
    };
    if (req.opcode === CHAN_CLOSE) {
      fsCloses++;
      ch.closed = true;
      if (!fsNoCloseAck) {
        fsCloseAcks++;
        complete(ch, req, 0, [], null);
        answered = true;
      }
      continue;
    }
    fsSubmissions++;
    fsLast.opcode = req.opcode;
    fsLast.target = req.target;
    fsLast.resultMax = req.resultMax;
    fsLast.ep = ch.ep;
    const refusal = targetRefusal(ch, req);
    if (refusal !== 0) {
      fsTargetRefusals++;
      complete(ch, req, refusal, [], null);
      answered = true;
      continue;
    }
    if (fsMode === FS_MODE_ON_WAIT || fsMode === FS_MODE_ENDS) {
      fsHeld.push([ch, req]);
      continue;
    }
    if (fsMode === FS_MODE_HOLD) continue;
    if (fsMode === FS_MODE_BOGUS_TOKEN) req.token += 1000;
    const [status, reply, result] = answer(ch, req);
    complete(ch, req, status, reply, result);
    if (fsMode === FS_MODE_ANSWER_THEN_ENDS) endAfter = true;
    else answered = true;
  }
  d.setUint32(ch.sqBase + 48, ch.sqRead, true);
  if (answered) ring(ch.clientBell);
  if (endAfter) fsEnds(ch.ep);
}

/* What the fake fs-manager does while the guest waits: answer what it held,
   or, in FS_MODE_ENDS, end. */
function guestWaits() {
  if (fsMode === FS_MODE_ENDS) {
    if (fsHeld.length > 0 && !fsEnded) {
      const [ch] = fsHeld[0];
      fsHeld = [];
      fsEnds(ch.ep);
    }
    return;
  }
  if (fsHeld.length > 0) {
    const held = fsHeld;
    fsHeld = [];
    for (const [ch, req] of held) {
      const [status, reply, result] = answer(ch, req);
      complete(ch, req, status, reply, result);
      ring(ch.clientBell);
    }
  }
}

/* The fake's host calls, merged into the `wasmos` import module. */
const chanImports = {
  xfer_buffer_acquire: (size) => {
    if (acquireFailAtLeast > 0 && size >= acquireFailAtLeast) return acquireRc;
    const real = (size + 4095) & ~4095;
    const id = nextBufferId++;
    buffers.set(id, { size: real, store: new Uint8Array(real), window: null, borrows: 0 });
    return id;
  },
  xfer_buffer_map: (id) => {
    const b = buffers.get(id);
    if (!b) return WASMOS_NOENT;
    const pages = Math.ceil(b.size / 65536);
    const at = memory.grow(pages) * 65536;
    mem8().set(b.store, at);
    b.window = at;
    return at;
  },
  xfer_buffer_unmap: () => 0,
  xfer_buffer_release: (id) => {
    for (const b of borrowTable.values()) {
      if (b.live && b.buffer === id) {
        if (dmaMapped.has(id)) releasedMapped++;
        b.live = false;
      }
    }
    buffers.delete(id);
    return 0;
  },
  xfer_buffer_borrow: (grantee, id, flags) => {
    if (!endpointLive(grantee)) return WASMOS_NOENT;
    const b = buffers.get(id);
    if (!b) return WASMOS_INVAL;
    b.borrows++;
    const borrow = nextBorrowId++;
    borrowTable.set(borrow, { buffer: id, grantee, flags, live: true });
    if (flags & BORROW_OFFER) offerOpen(grantee, id);
    return borrow;
  },
  xfer_buffer_unborrow: (id) => {
    const b = borrowTable.get(id);
    if (!b || !b.live) return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    if (dmaMapped.has(b.buffer)) return WASMOS_ERR_XFER_BUFFER_DMA_MAPPED;
    b.live = false;
    const buf = buffers.get(b.buffer);
    if (buf) buf.borrows--;
    return 0;
  },
  xfer_buffer_read: (id, ptr, len, off) => {
    const bytes = bufferBytes(id);
    if (!bytes || off + len > bytes.length) return WASMOS_ERR_XFER_BUFFER_RANGE;
    mem8().set(bytes.slice(off, off + len), ptr);
    return 0;
  },
  xfer_buffer_write: (id, ptr, len, off) => {
    if (xferWriteRc < 0) return xferWriteRc;
    const bytes = bufferBytes(id);
    if (!bytes || off + len > bytes.length) return WASMOS_ERR_XFER_BUFFER_RANGE;
    bytes.set(mem8().slice(ptr, ptr + len), off);
    return 0;
  },
  ipc_notification_create: (out) => {
    dv().setInt32(out, nextNotification++, true);
    return 0;
  },
  ipc_notify: (endpoint) => {
    const ch = channels.get(endpoint);
    if (ch) {
      if (!ch.closed && endpointLive(ch.ep)) serve(ch);
      return 0;
    }
    ring(endpoint);
    return 0;
  },
  ipc_notify_grant: (bell, grantee) => (endpointLive(grantee) ? 0 : WASMOS_NOENT),
  ipc_notify_revoke: () => 0,
  ipc_endpoint_owner: (ep) => (endpointLive(ep) ? FS_OWNER_CONTEXT : WASMOS_NOENT),
  fs_endpoint: () => fsEp,
};

function fsReset() {
  /* The fake fs-manager of the last case is forgotten: a close the guest
     sends it later is never acknowledged. */
  for (const ch of channels.values()) ch.closed = true;
  fsResets++;
  fsEp = FS_EP_BASE + fsResets * 2;
  fsMode = FS_MODE_OK;
  fsStatus = 0;
  fsOpenRefuse = 0;
  fsNoCloseAck = false;
  fsReplyArg0 = null;
  fsFileSize = 0;
  fsFilePos = 0;
  fsWritten = [];
  fsDirEntries = [];
  fsLinkTarget = "";
  fsOffers = new Map();
  fsSubmissions = 0;
  fsCloses = 0;
  fsCloseAcks = 0;
  fsPlainSends = 0;
  fsLast = {};
  fsHeld = [];
  fsEnded = false;
  emptyWaits = 0;
  acquireFailAtLeast = 0;
  acquireRc = 0;
  xferWriteRc = 0;
  dmaMapped = new Set();
  releasedMapped = 0;
  fsTargetRefusals = 0;
}

/* The fake's controls, merged into the `harness` module. */
const chanHarness = {
  /* The fs-manager endpoint of this case, and a restart onto the next one. */
  fsEp: () => fsEp,
  fsRestart: () => {
    fsEp++;
    return fsEp;
  },
  /* The kernel no longer has `endpoint`. */
  fsDead: (endpoint) => {
    deadEndpoints.add(endpoint);
    return 0;
  },
  /* How the fake answers (FS_MODE_*), and FS_MODE_STATUS's status. */
  fsMode: (mode) => {
    fsMode = mode;
    return 0;
  },
  fsStatus: (status) => {
    fsMode = FS_MODE_STATUS;
    fsStatus = status;
    return 0;
  },
  /* The status the next opens are refused with (0 accepts). */
  fsOpenRefuse: (status) => {
    fsOpenRefuse = status;
    return 0;
  },
  fsNoCloseAck: () => {
    fsNoCloseAck = true;
    return 0;
  },
  fsReplyArg0: (value) => {
    fsReplyArg0 = value;
    return 0;
  },
  fsFile: (size) => {
    fsFileSize = size;
    fsFilePos = 0;
    return 0;
  },
  /* Byte `i` of the fake file's pattern, to check what a read returned. */
  fsFileByte: (i) => (i * 7 + 3) & 0xff,
  /* Add one directory entry line ("name\n") of `len` bytes, the newline
     included, named by its index. */
  fsDirEntry: (len) => {
    const name = `e${fsDirEntries.length}`.padEnd(len - 1, "x");
    fsDirEntries.push(`${name}\n`);
    return 0;
  },
  fsLinkTargetLen: (len) => {
    fsLinkTarget = "t".repeat(len);
    return 0;
  },
  fsOffers: (endpoint) => fsOffers.get(endpoint) || 0,
  fsSubmissions: () => fsSubmissions,
  fsCloses: () => fsCloses,
  fsCloseAcks: () => fsCloseAcks,
  /* Plain-IPC sends (ipc_send) to any fs-manager endpoint since the reset. */
  fsPlainSends: () => fsPlainSends,
  fsWritten: () => fsWritten.length,
  fsWrittenByte: (i) => fsWritten[i],
  /* Fields of the last request: 0 opcode, 1 target, 2 result_max, 3 the
     endpoint it went to, 4 a WRITE's length, 5 its data buffer id, 6 a path
     request's flags, 7 its path's length, 8 its second string's length. */
  fsLast: (field) => {
    switch (field) {
      case 0: return fsLast.opcode || 0;
      case 1: return fsLast.target || 0;
      case 2: return fsLast.resultMax || 0;
      case 3: return fsLast.ep || 0;
      case 4: return fsLast.writeLength || 0;
      case 5: return fsLast.writeBufferId || 0;
      case 6: return fsLast.flags || 0;
      case 7: return fsLast.path ? utf8(fsLast.path).length : 0;
      case 8: return fsLast.second ? utf8(fsLast.second).length : 0;
      default: return 0;
    }
  },
  /* Acquires of at least `size` bytes fail with `rc`. */
  failAcquireAtLeast: (size, rc) => {
    acquireFailAtLeast = size;
    acquireRc = rc;
    return 0;
  },
  /* xfer_buffer_write answers `rc` (0 restores it). */
  failXferWrite: (rc) => {
    xferWriteRc = rc;
    return 0;
  },
  /* Transfer buffers alive. */
  buffersAlive: () => buffers.size,
  /* Every buffer lent to the current fs-manager is DMA mapped (on != 0) or
     no longer (0): its unborrow is refused WASMOS_ERR_XFER_BUFFER_DMA_MAPPED
     while mapped. */
  dmaMapLent: (on) => {
    if (!on) {
      dmaMapped = new Set();
      return 0;
    }
    for (const b of borrowTable.values()) {
      if (b.live && b.grantee === fsEp && (b.flags & BORROW_OFFER) === 0) dmaMapped.add(b.buffer);
    }
    return dmaMapped.size;
  },
  /* Releases of a buffer while a borrow of it was mapped. */
  releasedMapped: () => releasedMapped,
  /* Records refused for their target (targetRefusal). */
  fsTargetRefusals: () => fsTargetRefusals,
};


function queueFor(endpoint) {
  let q = queues.get(endpoint);
  if (!q) {
    q = [];
    queues.set(endpoint, q);
  }
  return q;
}

function plant(endpoint, type, requestId, source, arg0, arg1, arg2, arg3) {
  queueFor(endpoint).push({
    type,
    requestId,
    source,
    destination: endpoint,
    arg0,
    arg1,
    arg2,
    arg3,
  });
}

/* Move up to len / 32 messages queued on `endpoint` to guest memory at `out`,
 * in queue order; the count moved, or WASMOS_INVAL for a bad len. */
function take(endpoint, out, len) {
  recvCount++;
  if (len <= 0 || len % MESSAGE_BYTES !== 0) return WASMOS_INVAL;
  const q = queues.get(endpoint) || [];
  const words = new Int32Array(memory.buffer);
  let n = 0;
  while (n < len / MESSAGE_BYTES && q.length > 0) {
    const msg = q.shift();
    WORD_ORDER.forEach((name, i) => {
      words[((out + n * MESSAGE_BYTES) >> 2) + i] = msg[name];
    });
    n++;
  }
  return n;
}

/* The fake fabric, bound as the guest's `wasmos` import module. Return
 * polarities follow abi/hostcalls.yaml: ipc_send is 0 on success and negative on
 * failure; ipc_try_recv_messages is the count received, 0 when empty;
 * ipc_select_add and ipc_select_destroy are 0 on success and -1 on failure;
 * ipc_select_create returns a positive set ID or -1; ipc_select_wait_recv is
 * the count received from its endpoint, 0 when the wake found it empty, or
 * WASMOS_TIMEOUT.
 *
 * Divergences from the real host calls, all in the direction of being more
 * permissive:
 *  - The receives never refuse an endpoint: an unknown one reads as empty
 *    rather than invalid, so the error arm of a receive is unreachable except
 *    through ipc_recv_messages on an empty queue (below).
 *  - ipc_select_add accepts any endpoint, including one that was never planted
 *    to or that a real kernel would not let this context watch.
 *  - Endpoints spring into existence on first use; there is no registration
 *    step, no ownership, and no per-endpoint capacity, so a queue never fills.
 */
const wasmos = {
  ipc_send: (dest, src, type, reqId, a0, a1, a2, a3) => {
    sendCount++;
    if (dest === sendFailFrom) return -3; /* WASMOS_FULL: the destination queue is full */
    if (dest < 0) return -1;
    if (dest >= FS_EP_BASE) {
      fsPlainSends++;
      return 0;
    }
    plant(dest, type, reqId, src, a0, a1, a2, a3);
    return 0;
  },
  /* A blocking receive. Nothing else runs while the guest waits here, so an
     empty queue is WASMOS_NOENT rather than a block: a guest that keeps
     waiting fails its case instead of hanging the run. */
  ipc_recv_messages: (endpoint, out, len) => {
    blockingRecvs++;
    if ((queues.get(endpoint) || []).length === 0) guestWaits();
    const n = take(endpoint, out, len);
    return n === 0 ? WASMOS_NOENT : n;
  },
  /* One await per (waiter, awaited) pair, registering a pair again holds the
     one record (doc 09); a refusal the test scripted is answered instead. */
  ipc_peer_await: (waiter, awaited) => {
    if (peerAwaitRc !== 0) return peerAwaitRc;
    if (!endpointLive(awaited)) return WASMOS_NOENT;
    peerAwaits.add(`${waiter}:${awaited}`);
    return 0;
  },
  ipc_try_recv_messages: take,
  ipc_create_endpoint: () => FS_REPLY_ENDPOINT,
  thread_yield: () => {
    yields++;
    return 0;
  },
  ...chanImports,
  mutex_try_lock: () => {
    if (mutexBusyLeft > 0) {
      mutexBusyLeft--;
      return 1;
    }
    return mutexFinalRc;
  },
  ipc_select_create: () => {
    if (selectBroken) return -1;
    const id = nextSelectId++;
    selects.set(id, []);
    return id;
  },
  ipc_select_add: (selectId, endpoint) => {
    const set = selects.get(selectId);
    if (!set) return -1;
    set.push(endpoint);
    return 0;
  },
  /* The wait returns at once, without blocking, when an endpoint of the set
   * already has a message. Otherwise the guest blocks: that is counted, and the
   * peer the test scripted (plantOnWait) sends, single-threaded here, as the
   * thing the wait unblocks on. Then the receive from `endpoint` alone. A
   * block that delivered nothing anywhere reads as a timeout to a timed wait
   * and as 0 to an untimed one. The real untimed call never returns with
   * nothing ready -- it goes on waiting -- so that 0 is this harness's way to
   * end a wait nothing will ever satisfy, not a kernel outcome; a guest that
   * treats it as "nothing of mine" still ends its poll. */
  ipc_select_wait_recv: (selectId, endpoint, out, len, timeoutMs) => {
    const set = selects.get(selectId);
    if (!set) return WASMOS_INVAL;
    const ready = () =>
      set.some((ep) => (queues.get(ep) || []).length > 0 || (bells.get(ep) || 0) > 0);
    if (!ready()) {
      waitCount++;
      if (timeoutMs > 0) timeoutWaits.push(timeoutMs);
      guestWaits();
      if (onWait) {
        const deliver = onWait;
        onWait = null;
        deliver();
      }
      if (!ready()) {
        if (timeoutMs <= 0) {
          if (++emptyWaits > 10000) throw new Error(`${label}: the guest waits for what never comes`);
          return 0;
        }
        ticks = (ticks + Math.ceil((timeoutMs * SCHED_TICK_HZ) / 1000)) >>> 0;
        return WASMOS_TIMEOUT;
      }
    }
    emptyWaits = 0;
    return take(endpoint, out, len);
  },
  ipc_select_destroy: (selectId) => {
    selects.delete(selectId);
    return 0;
  },
  /* Read and clear the endpoint's counter; any endpoint reads as unraised
     until the test rings it. */
  ipc_notification_take: (endpoint) => {
    bellTakes++;
    const count = bells.get(endpoint) || 0;
    bells.set(endpoint, 0);
    return count;
  },
  sched_ticks: () => ticks | 0,
};

const harness = {
  /* Queue a message as if a peer had sent it to `endpoint`. */
  plant: (endpoint, type, requestId, source, a0, a1, a2, a3) => {
    plant(endpoint, type, requestId, source, a0, a1, a2, a3);
    return 0;
  },
  /* Deliver this message the next time the guest blocks, not before. */
  plantOnWait: (endpoint, type, requestId, source, a0, a1, a2, a3) => {
    onWait = () => plant(endpoint, type, requestId, source, a0, a1, a2, a3);
    return 0;
  },
  /* Sends addressed to `endpoint` fail; -1 disables. */
  failSendsTo: (endpoint) => {
    sendFailFrom = endpoint;
    return 0;
  },
  /* Messages queued on `endpoint` and not yet drained. An endpoint never sent to
     reads as 0, the same as one that has been fully drained. */
  pending: (endpoint) => {
    const q = queues.get(endpoint);
    return q ? q.length : 0;
  },
  /* Read word `field` (wasmos_ipc_message_t order) of a queued message
     without consuming it. */
  peek: (endpoint, index, field) => {
    const q = queues.get(endpoint);
    if (!q || index >= q.length) return 0;
    const name = WORD_ORDER[field];
    return name === undefined ? 0 : q[index][name];
  },
  /* Seed for the randomized case order, printed as the guest takes it rather
     than on failure: a suite that traps or hangs never reaches its failure
     path, and that is the run whose order you need back. */
  seed: () => {
    console.log(`${label}: WASMOS_TEST_SEED=0x${BigInt.asUintN(64, testSeed).toString(16)}`);
    return testSeed;
  },
  reportSeed: (seed) => {
    console.log(`${label}: replay this order with WASMOS_TEST_SEED=0x${BigInt.asUintN(64, seed).toString(16)}`);
  },
  reportOrder: (index) => {
    failedOrder.push(index);
  },
  /* Waits the guest has blocked in since the last reset, bounded ones
     included: the evidence that it blocked rather than spun. A wait that
     returned at once because a message was already queued is not counted. */
  waitCount: () => waitCount,
  /* Receive host calls since the last reset, of every kind. */
  recvCount: () => recvCount,
  /* Of the blocking waits, how many were bounded, and the timeout the last one
     asked for in milliseconds -- -1 when there has been none. A guest asking for
     0 ms means "wait forever", so 0 and -1 are different answers. */
  timeoutWaitCount: () => timeoutWaits.length,
  lastTimeoutMs: () => (timeoutWaits.length ? timeoutWaits[timeoutWaits.length - 1] : -1),
  /* Refuse select-set creation, so a test can drive the cannot-block path. */
  breakSelect: (broken) => {
    selectBroken = broken !== 0;
    return 0;
  },
  /* thread_yield calls since the last reset. */
  yields: () => yields,
  /* What ipc_peer_await answers from here on (0 accepts). */
  peerAwaitRc: (rc) => {
    peerAwaitRc = rc;
    return 0;
  },
  /* Blocking receives (ipc_recv_messages) since the last reset. */
  blockingRecvs: () => blockingRecvs,
  /* 1 when `waiter` awaits `awaited` (ipc_peer_await) since the last reset. */
  awaits: (waiter, awaited) => (peerAwaits.has(`${waiter}:${awaited}`) ? 1 : 0),
  /* mutex_try_lock reports another owner `busy` times, then answers `rc`. */
  mutexScript: (busy, rc) => {
    mutexBusyLeft = busy;
    mutexFinalRc = rc;
    return 0;
  },
  /* Sends attempted since the last reset, counting the ones made to fail. */
  sendCount: () => sendCount,
  /* Raise notification endpoint `endpoint` once, as a granted peer's
     ipc_notify would. */
  ring: (endpoint) => {
    bells.set(endpoint, (bells.get(endpoint) || 0) + 1);
    return 0;
  },
  /* Raise `endpoint` the next time the guest blocks, not before. */
  ringOnWait: (endpoint) => {
    onWait = () => bells.set(endpoint, (bells.get(endpoint) || 0) + 1);
    return 0;
  },
  /* ipc_notification_take calls since the last reset. */
  bellTakes: () => bellTakes,
  ...chanHarness,
  /* Set the scheduler clock (sched_ticks). */
  setTicks: (value) => {
    ticks = value >>> 0;
    return 0;
  },
  /* Return the fabric to its start state between cases: queues, every scripted
     behaviour and every counter.
     NOT reset, deliberately: the seed and the recorded failure order, which
     belong to the run rather than to a case, and the select sets with their ID
     counter, which are kernel objects of the guest -- a set a module-level
     loop created in one case is still that loop's in the next, and IDs are
     never reused, so no two sets collide. */
  reset: () => {
    queues.clear();
    sendFailFrom = -1;
    waitCount = 0;
    sendCount = 0;
    recvCount = 0;
    onWait = null;
    timeoutWaits = [];
    selectBroken = false;
    fsReset();
    yields = 0;
    peerAwaits.clear();
    peerAwaitRc = 0;
    blockingRecvs = 0;
    mutexBusyLeft = 0;
    mutexFinalRc = 0;
    bells.clear();
    bellTakes = 0;
    ticks = 0;
    return 0;
  },
};

const { instance } = await WebAssembly.instantiate(readFileSync(wasmPath), {
  env: {
    abort: (_msg, _file, line, col) => {
      throw new Error(`${label}: abort at ${line}:${col}`);
    },
  },
  wasmos,
  harness,
});

memory = instance.exports.memory;

const rc = instance.exports.runTests();
if (rc === 0) {
  console.log(`${label}: ok`);
  process.exit(0);
}
console.log(`${label}: FAIL, assertion marker ${rc}`);
if (failedOrder.length) {
  console.log(`${label}: case order was ${failedOrder.join(", ")}`);
}
process.exit(1);

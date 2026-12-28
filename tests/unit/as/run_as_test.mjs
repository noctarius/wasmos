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

/* A fake fs-manager on FS_ENDPOINT for the FS request path of wasmos.ts
 * (test_as_fs_request.ts). Each request is answered on the sender's endpoint
 * according to fsMode, which the test sets through harness.fsMode: */
const FS_ENDPOINT = 11;
const FS_REPLY_ENDPOINT = 12;
const FS_IPC_RESP = 0x480;
const FS_IPC_ERROR = 0x4ff;
const WASMOS_ERR_FS_NOT_FOUND = -0x00040005;
const WASMOS_ERR_FS_BUSY = -0x0004000b;
const WASMOS_ERR_FS_IO = -0x0004000d;
const WASMOS_ERR_FS_CLIENT_INFLIGHT = -0x00040033;
const FS_MODE_OK = 0; /* a response */
const FS_MODE_NOT_FOUND = 1; /* an error reply carrying WASMOS_ERR_FS_NOT_FOUND */
const FS_MODE_INFLIGHT_TWICE = 2; /* CLIENT_INFLIGHT twice, then a response */
const FS_MODE_STALE_FIRST = 3; /* a reply for another request id, then a response */
const FS_MODE_INFLIGHT_ALWAYS = 4; /* CLIENT_INFLIGHT on every send */
/* No answer: fs-manager ends while the guest waits for one. Its hangup reaches
   the reply endpoint only when that endpoint awaits FS_ENDPOINT (ipc_peer_await)
   or the fake had sent there before (docs/architecture/09-process-and-ipc.md,
   "Peer Hangup"). */
const FS_MODE_ENDS = 5;
/* A response, sent only once the guest waits for it. */
const FS_MODE_ON_WAIT = 6;
/* fs-manager ends between the guest's await and its send: the send finds the
   endpoint gone (WASMOS_NOENT). */
const FS_MODE_ENDS_AT_SEND = 7;
const FS_MODE_BUSY_ALWAYS = 8; /* BUSY on every send */
const WASMOS_IPC_HANGUP = 0xff03;
let fsMode = FS_MODE_OK;
let fsSends = 0;
let fsYields = 0;
/* The request FS_MODE_ON_WAIT holds until the guest waits: [src, requestId]. */
let fsHeld = null;
let fsEnded = false;
/* The fake has sent to the guest's reply endpoint, so its end is owed there. */
let fsSentBefore = false;
/* The (waiter, awaited) pairs registered with ipc_peer_await, as "waiter:awaited"
   keys, and what the call answers (0 = accept). */
const peerAwaits = new Set();
let peerAwaitRc = 0;
/* Blocking receives (ipc_recv_messages) since the last reset. */
let blockingRecvs = 0;
/* arg0 of the fake's response: the count a WRITE accepted, the offset a SEEK
   reached. */
let fsReplyArg0 = 0;

/* The transfer-buffer calls File.write reaches, by the XFER_CALL_* index
 * harness.xferFail takes. Each answers with its entry when that is negative,
 * and otherwise as a buffer that works: xfer_buffer_size with the entry itself
 * (the capacity in bytes), acquire and borrow with an id, write with 0. */
const XFER_CALL_SIZE = 0;
const XFER_CALL_ACQUIRE = 1;
const XFER_CALL_BORROW = 2;
const XFER_CALL_WRITE = 3;
const XFER_DEFAULTS = [4096, 0, 0, 0];
let xferRc = [...XFER_DEFAULTS];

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

function fsAnswer(src, requestId) {
  fsSends++;
  const error = (id, code) => {
    fsSentBefore = true;
    plant(src, FS_IPC_ERROR, id, FS_ENDPOINT, code, 0, 0, 0);
  };
  const ok = () => {
    fsSentBefore = true;
    plant(src, FS_IPC_RESP, requestId, FS_ENDPOINT, fsReplyArg0, 0, 0, 0);
  };
  if (fsMode === FS_MODE_ENDS) return;
  if (fsMode === FS_MODE_ON_WAIT) {
    fsHeld = [src, requestId];
    return;
  }
  if (fsMode === FS_MODE_NOT_FOUND) error(requestId, WASMOS_ERR_FS_NOT_FOUND);
  else if (fsMode === FS_MODE_INFLIGHT_TWICE && fsSends <= 2)
    error(requestId, WASMOS_ERR_FS_CLIENT_INFLIGHT);
  else if (fsMode === FS_MODE_STALE_FIRST) {
    error(requestId + 1000, WASMOS_ERR_FS_IO);
    ok();
  } else if (fsMode === FS_MODE_INFLIGHT_ALWAYS) error(requestId, WASMOS_ERR_FS_CLIENT_INFLIGHT);
  else if (fsMode === FS_MODE_BUSY_ALWAYS) error(requestId, WASMOS_ERR_FS_BUSY);
  else ok();
}

/* What the fake fs-manager does while the guest waits on FS_REPLY_ENDPOINT: it
 * sends the answer it held, or, in FS_MODE_ENDS, ends -- its hangup naming
 * FS_ENDPOINT from the kernel (source -1, IPC_ENDPOINT_NONE) is owed when the
 * reply endpoint awaits it or the fake had sent there. */
function guestWaits() {
  if (fsHeld !== null) {
    const [src, requestId] = fsHeld;
    fsHeld = null;
    fsSentBefore = true;
    plant(src, FS_IPC_RESP, requestId, FS_ENDPOINT, fsReplyArg0, 0, 0, 0);
  } else if (fsMode === FS_MODE_ENDS && fsSends > 0 && !fsEnded) {
    fsEnded = true;
    if (peerAwaits.has(`${FS_REPLY_ENDPOINT}:${FS_ENDPOINT}`) || fsSentBefore) {
      plant(FS_REPLY_ENDPOINT, WASMOS_IPC_HANGUP, 0, -1, FS_ENDPOINT, 0, 0, 0);
    }
  }
}

/* wasmos_ipc_message_t (abi/hostcalls.yaml ipc_recv_messages): eight int32
 * words in this order, 32 bytes. The fabric writes them by this table, not by
 * how a binding declares its record, so a binding that reads the words in
 * another order reads the wrong fields. */
const WORD_ORDER = ["type", "requestId", "arg0", "arg1", "arg2", "arg3", "source", "destination"];
const MESSAGE_BYTES = 32;
const WASMOS_INVAL = -1;
const WASMOS_NOENT = -4;
const WASMOS_TIMEOUT = -5;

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
    if (dest === FS_ENDPOINT) {
      if (fsMode === FS_MODE_ENDS_AT_SEND) return WASMOS_NOENT;
      fsAnswer(src, reqId);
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
    peerAwaits.add(`${waiter}:${awaited}`);
    return 0;
  },
  ipc_try_recv_messages: take,
  ipc_create_endpoint: () => FS_REPLY_ENDPOINT,
  fs_endpoint: () => FS_ENDPOINT,
  thread_yield: () => {
    fsYields++;
    return 0;
  },
  xfer_buffer_size: () => xferRc[XFER_CALL_SIZE],
  xfer_buffer_acquire: () => (xferRc[XFER_CALL_ACQUIRE] < 0 ? xferRc[XFER_CALL_ACQUIRE] : 7),
  xfer_buffer_borrow: () => (xferRc[XFER_CALL_BORROW] < 0 ? xferRc[XFER_CALL_BORROW] : 1),
  xfer_buffer_write: () => xferRc[XFER_CALL_WRITE],
  xfer_buffer_read: () => 0,
  xfer_buffer_release: () => 0,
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
        if (timeoutMs <= 0) return 0;
        ticks = (ticks + Math.ceil((timeoutMs * SCHED_TICK_HZ) / 1000)) >>> 0;
        return WASMOS_TIMEOUT;
      }
    }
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
  /* How the fake fs-manager answers (FS_MODE_* above). */
  fsMode: (mode) => {
    fsMode = mode;
    return 0;
  },
  /* Requests the fake fs-manager received, and yields the guest took, since
     the last reset. */
  fsSends: () => fsSends,
  fsYields: () => fsYields,
  /* What ipc_peer_await answers from here on (0 accepts). */
  peerAwaitRc: (rc) => {
    peerAwaitRc = rc;
    return 0;
  },
  /* Blocking receives (ipc_recv_messages) since the last reset. */
  blockingRecvs: () => blockingRecvs,
  /* 1 when `waiter` awaits `awaited` (ipc_peer_await) since the last reset. */
  awaits: (waiter, awaited) => (peerAwaits.has(`${waiter}:${awaited}`) ? 1 : 0),
  /* arg0 of the fake fs-manager's responses from here on. */
  fsReplyArg0: (value) => {
    fsReplyArg0 = value;
    return 0;
  },
  /* What transfer-buffer call `call` (XFER_CALL_* above) answers from here on:
     a negative code refuses it, and for xfer_buffer_size any value is the
     capacity it reports. */
  xferFail: (call, rc) => {
    xferRc[call] = rc;
    return 0;
  },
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
    fsMode = FS_MODE_OK;
    fsSends = 0;
    fsYields = 0;
    fsHeld = null;
    fsEnded = false;
    fsSentBefore = false;
    peerAwaits.clear();
    peerAwaitRc = 0;
    blockingRecvs = 0;
    fsReplyArg0 = 0;
    xferRc = [...XFER_DEFAULTS];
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

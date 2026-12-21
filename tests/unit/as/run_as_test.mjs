/* Host harness for AssemblyScript unit tests.
 *
 * asc compiles the test to wasm; node instantiates it and calls the exported
 * runTests(), which returns 0 or a marker identifying the failed assertion.
 * `--runtime stub` modules have no GC and no WASI, so the only import the
 * coroutine test needs is abort.
 *
 * The `wasmos` import object below is a fake IPC fabric for tests that exercise
 * the event loop: per-endpoint message queues plus a last-received slot, which
 * is exactly the shape the real hostcalls present to a guest. It is inert for
 * tests that never call it.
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
/* The caller's last-received message, as ipc_last_field reads it. */
let last = new Array(8).fill(0);
let nextSelectId = 1;
const selects = new Map();

/* Test-controlled fabric behaviour. */
/* Destination whose sends fail; -1 disables it. Sends to any negative
   destination fail regardless, since an endpoint handle is never negative. */
let sendFailFrom = -1;
let waitCount = 0;
let sendCount = 0;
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
const FS_MODE_OK = 0; /* a response */
const FS_MODE_NOT_FOUND = 1; /* an error reply carrying WASMOS_ERR_FS_NOT_FOUND */
const FS_MODE_BUSY_TWICE = 2; /* BUSY twice, then a response */
const FS_MODE_STALE_FIRST = 3; /* a reply for another request id, then a response */
const FS_MODE_BUSY_ALWAYS = 4; /* BUSY on every send */
let fsMode = FS_MODE_OK;
let fsSends = 0;
let fsYields = 0;

function fsAnswer(src, requestId) {
  fsSends++;
  const error = (id, code) => plant(src, FS_IPC_ERROR, id, FS_ENDPOINT, code, 0, 0, 0);
  const ok = () => plant(src, FS_IPC_RESP, requestId, FS_ENDPOINT, 0, 0, 0, 0);
  if (fsMode === FS_MODE_NOT_FOUND) error(requestId, WASMOS_ERR_FS_NOT_FOUND);
  else if (fsMode === FS_MODE_BUSY_TWICE && fsSends <= 2) error(requestId, WASMOS_ERR_FS_BUSY);
  else if (fsMode === FS_MODE_STALE_FIRST) {
    error(requestId + 1000, WASMOS_ERR_FS_IO);
    ok();
  } else if (fsMode === FS_MODE_BUSY_ALWAYS) error(requestId, WASMOS_ERR_FS_BUSY);
  else ok();
}

const FIELD_ORDER = ["type", "requestId", "arg0", "arg1", "source", "destination", "arg2", "arg3"];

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

/* The fake fabric, bound as the guest's `wasmos` import module. Return
 * polarities follow abi/hostcalls.yaml: ipc_send is 0 on success and negative on
 * failure; ipc_drain is 1 received / 0 empty / -1 error; ipc_select_add and
 * ipc_select_destroy are 0 on success and -1 on failure; ipc_select_create
 * returns a positive set ID or -1; ipc_select_wait returns the ready endpoint.
 *
 * Divergences from the real host calls, all in the direction of being more
 * permissive:
 *  - ipc_last_field answers 0 for an out-of-range field and for a slot no
 *    message has been written into, where the real call answers -1 for both. A
 *    guest that distinguishes "field absent" from "field is zero" is not
 *    exercised.
 *  - ipc_drain never returns -1: an unknown endpoint reads as empty rather than
 *    invalid, so the error arm of a drain loop is unreachable.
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
      fsAnswer(src, reqId);
      return 0;
    }
    plant(dest, type, reqId, src, a0, a1, a2, a3);
    return 0;
  },
  /* A blocking receive. Nothing else runs while the guest waits here, so an
     empty queue is an error rather than a block: a guest that keeps waiting
     fails its case instead of hanging the run. */
  ipc_recv: (endpoint) => (wasmos.ipc_drain(endpoint) === 1 ? 0 : -1),
  ipc_create_endpoint: () => FS_REPLY_ENDPOINT,
  fs_endpoint: () => FS_ENDPOINT,
  thread_yield: () => {
    fsYields++;
    return 0;
  },
  ipc_drain: (endpoint) => {
    const q = queues.get(endpoint);
    if (!q || q.length === 0) return 0;
    const msg = q.shift();
    last = FIELD_ORDER.map((name) => msg[name]);
    return 1;
  },
  ipc_last_field: (field) => (field >= 0 && field < last.length ? last[field] : 0),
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
  ipc_select_wait: (selectId) => {
    waitCount++;
    /* A real wait returns when a peer sends. Single-threaded here, so the test
     * scripts that peer's send as the thing the wait unblocks on. The first
     * endpoint in the set is reported ready either way; the guest re-drains
     * afterwards, so a wait that delivered nothing reads as a spurious wake. */
    if (onWait) {
      const deliver = onWait;
      onWait = null;
      deliver();
    }
    const set = selects.get(selectId);
    return set && set.length > 0 ? set[0] : -1;
  },
  ipc_select_wait_timeout: (selectId, timeoutMs) => {
    timeoutWaits.push(timeoutMs);
    return wasmos.ipc_select_wait(selectId);
  },
  ipc_select_destroy: (selectId) => {
    selects.delete(selectId);
    return 0;
  },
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
  /* Read a field of a queued message without consuming it. */
  peek: (endpoint, index, field) => {
    const q = queues.get(endpoint);
    if (!q || index >= q.length) return 0;
    const name = FIELD_ORDER[field];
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
  /* Blocking waits the guest has performed since the last reset, counting both
     wait variants: the evidence that it blocked rather than spun. */
  waitCount: () => waitCount,
  /* Of those, how many were the bounded variant, and the timeout the last one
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
  /* Sends attempted since the last reset, counting the ones made to fail. */
  sendCount: () => sendCount,
  /* Return the fabric to its start state between cases: queues, select sets, the
     last-received slot, the select-ID counter, every scripted behaviour and
     every counter. Select-set IDs restart at 1, so an ID a case still holds
     across a reset can collide with a freshly created set.
     NOT reset, deliberately: the seed and the recorded failure order, which
     belong to the run rather than to a case. */
  reset: () => {
    queues.clear();
    selects.clear();
    last = new Array(8).fill(0);
    nextSelectId = 1;
    sendFailFrom = -1;
    waitCount = 0;
    sendCount = 0;
    onWait = null;
    timeoutWaits = [];
    selectBroken = false;
    fsMode = FS_MODE_OK;
    fsSends = 0;
    fsYields = 0;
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

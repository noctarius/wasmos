/* Host harness for the Go (TinyGo) coroutine test.
 *
 * Unlike the Rust and Zig suites, which run on the host against the C
 * implementation, the Go binding's records are opaque blobs sized for wasm32 --
 * so it has to be exercised on that target. TinyGo builds the module against
 * the same wasmos-tinygo.json the Go examples use, which already compiles the
 * WASM coroutine runtime (coroutines_wasm.c, coroutines_core.c) into it; node
 * instantiates it and calls runTests(), which returns 0 or a marker
 * identifying the failed assertion.
 *
 * The module is linked against the whole Go binding, so every host call
 * wasmos.go declares is an import whether or not the coroutine tests reach it.
 * An unstubbed one is a LinkError at instantiate, not a test failure, so adding
 * a //go:wasmimport to wasmos.go means adding it here too. */
import { readFileSync } from "node:fs";

const [wasmPath, label] = process.argv.slice(2);

/* A fake kernel mailbox for ipc.Call (testIPCCallMatchesItsReply). A request to
 * SERVER is answered on the sender's endpoint with arg0 + 1; arg1 selects what
 * is queued AHEAD of that answer: nothing (0), a stale reply carrying another
 * request id (1), or an impostor carrying this request id from another endpoint
 * (2). Both decoys carry arg0 = -1.
 *
 * ipc_recv_messages and ipc_try_recv_messages write each message as the eight
 * int32 words of wasmos_ipc_message_t in C order (type, request_id, arg0..arg3,
 * source, destination) straight into linear memory, independently of how the
 * Go binding declares IPCReply, so a binding whose field order disagrees reads
 * the wrong words. ipc_recv_messages fails with WASMOS_NOENT on an empty queue
 * rather than blocking, so a Call that keeps waiting fails its case instead of
 * hanging the suite. ipc_pending (module wasmos_test) reports what is still
 * queued, ipc_receives how many receive host calls were made since it was last
 * read, and ipc_enqueue(endpoint, base) queues a message whose eight words are
 * base, base + 1, ..., base + 7.
 *
 * ipc_peer_await records the endpoint the reply endpoint awaits and refuses
 * DEAD, an endpoint with no owner, with WASMOS_NOENT; arg1 = 3 has the server
 * queue a WASMOS_IPC_HANGUP naming itself in place of an answer.
 * ipc_call_stats (module wasmos_test) reports, packed, how many requests went
 * out and how many of those went out before an await on their destination. */
const SERVER = 5;
const IMPOSTOR = 6;
const DEAD = 7;
const CALL_REPLY_ENDPOINT = 90;
const WASMOS_NOENT = -4;
const WASMOS_IPC_HANGUP = 0xff03;
const MESSAGE_BYTES = 32;
const W_TYPE = 0;
const W_REQUEST_ID = 1;
const W_ARG0 = 2;
const W_SOURCE = 6;
const W_DESTINATION = 7;
function fakeMailbox() {
  const queues = new Map();
  let memory = null;
  let receives = 0;
  let awaited = -1;
  let sends = 0;
  let sendsUnawaited = 0;
  const push = (endpoint, type, requestId, source, arg0) => {
    const m = new Int32Array(8);
    m[W_TYPE] = type;
    m[W_REQUEST_ID] = requestId;
    m[W_ARG0] = arg0;
    m[W_SOURCE] = source;
    m[W_DESTINATION] = endpoint;
    enqueue(endpoint, m);
  };
  const enqueue = (endpoint, m) => {
    if (!queues.has(endpoint)) queues.set(endpoint, []);
    queues.get(endpoint).push(m);
  };
  /* Move up to len / 32 queued messages to `out`; the count taken. */
  const take = (endpoint, out, len) => {
    receives++;
    const q = queues.get(endpoint) || [];
    const words = new Int32Array(memory.buffer);
    let n = 0;
    while (n < Math.floor(len / MESSAGE_BYTES) && q.length > 0) {
      words.set(q.shift(), (out + n * MESSAGE_BYTES) >> 2);
      n++;
    }
    return n;
  };
  const fs = fakeFs(push);
  return {
    fs,
    ipc_create_endpoint: () => CALL_REPLY_ENDPOINT,
    ipc_peer_await: (waiter, endpoint) => {
      if (endpoint === DEAD) return WASMOS_NOENT;
      if (waiter === CALL_REPLY_ENDPOINT) awaited = endpoint;
      return 0;
    },
    ipc_call_stats: () => {
      const stats = sends * 1000 + sendsUnawaited;
      awaited = -1;
      sends = 0;
      sendsUnawaited = 0;
      return stats;
    },
    ipc_send: (dest, src, type, requestId, arg0, arg1) => {
      if (src === CALL_REPLY_ENDPOINT) {
        sends++;
        if (awaited !== dest) sendsUnawaited++;
      }
      if (dest === FS_ENDPOINT) {
        fs.send(src, requestId, arg0);
        return 0;
      }
      if (dest !== SERVER) return 0;
      if (arg1 === 3) {
        push(src, WASMOS_IPC_HANGUP, 0, -1, SERVER);
        return 0;
      }
      if (arg1 === 1) push(src, type, requestId + 1000, SERVER, -1);
      if (arg1 === 2) push(src, type, requestId, IMPOSTOR, -1);
      push(src, type, requestId, SERVER, arg0 + 1);
      return 0;
    },
    setMemory: (m) => {
      memory = m;
    },
    ipc_recv_messages: (endpoint, out, len) => {
      const n = take(endpoint, out, len);
      return n === 0 ? WASMOS_NOENT : n;
    },
    ipc_try_recv_messages: take,
    ipc_pending: (endpoint) => (queues.get(endpoint) || []).length,
    ipc_receives: () => {
      const n = receives;
      receives = 0;
      return n;
    },
    ipc_enqueue: (endpoint, base) => {
      const m = new Int32Array(8);
      for (let i = 0; i < 8; i++) m[i] = base + i;
      enqueue(endpoint, m);
    },
  };
}
/* A fake fs-manager on FS_ENDPOINT for the FS request path
 * (test_fs_request.go). A request is answered on the sender's endpoint
 * according to its arg0 -- for CLOSE, the fd: 1 an FS_IPC_ERROR carrying
 * WASMOS_ERR_FS_NOT_FOUND, 2 CLIENT_INFLIGHT twice and then a response, 3 a
 * reply for another request id and then a response, 4 CLIENT_INFLIGHT every
 * time, 5 BUSY every time. Every other value is answered with a response.
 * fs_sends and fs_yields (module wasmos_test) report the requests sent and the
 * yields taken since they were last read. */
const FS_ENDPOINT = 11;
const FS_IPC_RESP = 0x480;
const FS_IPC_ERROR = 0x4ff;
const WASMOS_ERR_FS_NOT_FOUND = -0x00040005;
const WASMOS_ERR_FS_BUSY = -0x0004000b;
const WASMOS_ERR_FS_CLIENT_INFLIGHT = -0x00040033;
const WASMOS_ERR_FS_IO = -0x0004000d;
function fakeFs(push) {
  let sends = 0;
  let inflight = 0;
  let yields = 0;
  return {
    send: (src, requestId, arg0) => {
      sends++;
      if (arg0 === 1) {
        push(src, FS_IPC_ERROR, requestId, FS_ENDPOINT, WASMOS_ERR_FS_NOT_FOUND);
      } else if (arg0 === 2 && inflight < 2) {
        inflight++;
        push(src, FS_IPC_ERROR, requestId, FS_ENDPOINT, WASMOS_ERR_FS_CLIENT_INFLIGHT);
      } else if (arg0 === 3) {
        push(src, FS_IPC_ERROR, requestId + 1000, FS_ENDPOINT, WASMOS_ERR_FS_IO);
        push(src, FS_IPC_RESP, requestId, FS_ENDPOINT, 0);
      } else if (arg0 === 4) {
        push(src, FS_IPC_ERROR, requestId, FS_ENDPOINT, WASMOS_ERR_FS_CLIENT_INFLIGHT);
      } else if (arg0 === 5) {
        push(src, FS_IPC_ERROR, requestId, FS_ENDPOINT, WASMOS_ERR_FS_BUSY);
      } else {
        push(src, FS_IPC_RESP, requestId, FS_ENDPOINT, 0);
      }
    },
    yield: () => {
      yields++;
      return 0;
    },
    sends: () => {
      const n = sends;
      sends = 0;
      inflight = 0;
      return n;
    },
    yields: () => {
      const n = yields;
      yields = 0;
      return n;
    },
  };
}
const mailbox = fakeMailbox();
let exited = null;

const { instance } = await WebAssembly.instantiate(readFileSync(wasmPath), {
  wasmos: {
    proc_exit: (code) => {
      exited = code;
      throw new Error(`${label}: module called proc_exit(${code})`);
    },
    /* No process manager here, so there is no spawn-info buffer: 0 is the
       documented "none" answer, and the Go port's loadSpawnInfo treats it as
       "leave the record zeroed". That short-circuit is also why xfer_buffer_read
       is never actually called -- it is stubbed because an import must resolve
       at instantiate, not because the tests reach it. */
    spawn_info_buffer: () => 0,
    xfer_buffer_read: () => -1,
    /* The event loop the IPCFuture case drives builds a select set over its
       receiver endpoint at init. No case polls the loop, so the set is never
       waited on: these only have to succeed. */
    ipc_select_create: () => 1,
    ipc_select_add: () => 0,
    ipc_select_destroy: () => 0,
    ipc_create_endpoint: mailbox.ipc_create_endpoint,
    ipc_send: mailbox.ipc_send,
    ipc_recv_messages: mailbox.ipc_recv_messages,
    ipc_try_recv_messages: mailbox.ipc_try_recv_messages,
    ipc_peer_await: mailbox.ipc_peer_await,
    fs_endpoint: () => FS_ENDPOINT,
    thread_yield: mailbox.fs.yield,
  },
  wasmos_test: {
    ipc_pending: mailbox.ipc_pending,
    ipc_receives: mailbox.ipc_receives,
    ipc_enqueue: mailbox.ipc_enqueue,
    ipc_call_stats: mailbox.ipc_call_stats,
    fs_sends: mailbox.fs.sends,
    fs_yields: mailbox.fs.yields,
  },
});

mailbox.setMemory(instance.exports.memory);

/* TinyGo initialises package globals in _initialize; calling an export before
 * it runs leaves them zero, which traps on the first map/slice access. */
if (typeof instance.exports._initialize === "function") {
  instance.exports._initialize();
}

const rc = instance.exports.runTests();
if (rc === 0 && exited === null) {
  console.log(`${label}: ok`);
  process.exit(0);
}
console.log(`${label}: FAIL, assertion marker ${rc}`);
process.exit(1);

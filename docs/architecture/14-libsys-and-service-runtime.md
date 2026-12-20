## libsys and IPC Service Runtime

> **Documentation status: Implemented reference with future async-runtime
> extensions.**

This document describes the WASM-side service runtime library (`libsys`): the
event loop, intent tracking, message handler registration, and utility
functions used by WASM drivers and services.

**Sources**: `src/libsys/wasm/include/wasmos/libsys.h`,
`src/libsys/wasm/include/wasmos/libsys_string.h`,
`src/libsys/native/zig/libsys.zig` (native variant)

---

### Purpose

`libsys.h` is a header-only library (all functions are `static inline`). It
provides a structured event loop on top of the raw `wasmos_ipc_send` /
`wasmos_ipc_recv` / `wasmos_ipc_try_recv` hostcalls. All WASM services that
handle more than one IPC opcode use it.

It also exposes a small process-local reentrant mutex helper
(`wasmos_mutex_t` / `wasmos_sys_mutex_t`) for threaded services and drivers.
The helper uses kernel-backed ownership transitions plus cooperative
`thread_yield` / `sched_yield` retry on contention rather than WebAssembly
atomics.

---

### Event Loop

```c
#define WASMOS_SYS_INTENT_MAX  16
#define WASMOS_SYS_HANDLER_MAX 16

typedef struct {
    int32_t receiver_endpoint;
    int32_t next_request_id;
    void (*default_on_message)(void *user, const wasmos_ipc_message_t *msg);
    void *default_user;
    wasmos_sys_intent_t  intents [WASMOS_SYS_INTENT_MAX];   // pending send callbacks
    wasmos_sys_handler_t handlers[WASMOS_SYS_HANDLER_MAX];  // persistent type callbacks
    /* ... poll timeout fields ... */
    int32_t intent_destination[WASMOS_SYS_INTENT_MAX];      // where each intent's request went
    int32_t extra_endpoints[WASMOS_SYS_LOOP_EXTRA_ENDPOINTS]; // add_endpoint, up to 7
    int32_t extra_count;
    int32_t take_cursor;                                     // round robin over the endpoints
} wasmos_sys_event_loop_t;
```

#### Initialization

`wasmos_sys_event_loop_init(loop, receiver_endpoint, request_id_base)`:
- Sets `loop->receiver_endpoint` and `loop->next_request_id`.
- Zeroes all intent and handler slots.

#### Several Endpoints

A loop owns one select set, and a select set watches several endpoints:
`wasmos_sys_event_loop_add_endpoint(loop, endpoint)` adds one to it, beside the
receiver endpoint, up to `WASMOS_SYS_LOOP_EXTRA_ENDPOINTS` (7: a select set
watches eight). `poll` parks until any of them has a message and takes from them
in turn, starting after the one it took from last, so one busy endpoint cannot
starve the others; `drain` does the same without parking. A handler tells them
apart by `msg->destination`, the endpoint the message arrived on; a health probe
is answered from that endpoint; an intent's reply is matched as always, whichever
of the loop's endpoints sent its request. A select set has no removal, so an
endpoint stays with the loop for its life. It returns `WASMOS_INVAL` (a negative
endpoint, the receiver, or one already added), `WASMOS_FULL`, or `WASMOS_NOENT`
for a loop without a select set. This is how one loop serves several windows of
an app, each on its own endpoint, or an app's own endpoints beside its window's.
The native loop (`wasmos_sys_native_event_loop_add_endpoint`, no select set: its
poll receives from each in turn) and the AssemblyScript `EventLoop.addEndpoint`
behave the same; Zig (`EventLoop.addEndpoint`), Rust (`EventLoop::add_endpoint`)
and Go (`EventLoop.AddEndpoint`) bind it.

#### Handler Registration

`wasmos_sys_event_register(loop, msg_type, on_message, user)`:
- Registers a persistent callback for a specific IPC message type.
- At most `WASMOS_SYS_HANDLER_MAX` (16) type-specific handlers per loop.
- If the type is already registered, the callback is replaced in-place.
- Returns `WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL` if the handler table is full.

`wasmos_sys_event_set_default(loop, on_message, user)`:
- Sets a catch-all handler for message types with no registered handler.

#### Intent Tracking

An *intent* is a one-shot callback tied to a specific `request_id` from a
specific peer: the endpoint the request was sent to. It is used to associate a
response from a target service with the action that sent the request. Request
ids are unique only per sender (every loop numbers its own), so a message from
another peer that carries the same id -- that peer's own request, with an id
of its own counter -- is not the reply and goes to the handlers. That once
broke the serial driver's registration: the vt's SUBSCRIBE to a newly bound
driver carried the id of the driver's pending registration and was taken as
its answer (#554).

`wasmos_sys_intent_send(loop, dest_ep, src_ep, type, arg0–3, on_resolve, user, *out_request_id)`:
- Sends an IPC message with an auto-assigned request ID.
- Registers `on_resolve` to fire when a reply with that `request_id` arrives
  from `dest_ep`.
- Returns `WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL` if the intent table is full (16
  in-flight intents maximum), or the send's status when the send fails.
- The callback fires exactly once; the slot is freed before calling `on_resolve`.

`wasmos_sys_intent_send_with_request_id(...)`:
- Same as above but uses a caller-supplied `request_id`.
- Fails if a pending intent with that ID already exists.

#### Polling

`wasmos_sys_event_loop_poll(loop, budget)`:
- Calls `wasmos_ipc_try_recv` (non-blocking) up to `budget` times.
- For each received message:
  0. A `WASMOS_IPC_HEALTH_REQ` liveness probe is answered with
     `WASMOS_IPC_HEALTH_RESP` (same `request_id`, from the endpoint probed) and
     goes no further. The native loop and the AssemblyScript `EventLoop` do the
     same, so the answer means "this loop is turning" for every service on
     one; a supervisor probes the endpoint a unit names in its READY
     (`PROC_READY_FLAG_LIVENESS`).
  1. Checks the intent table: if `msg.request_id` matches a pending intent and
     `msg.source` is the endpoint that intent's request was sent to, fires the
     one-shot callback and removes the entry.
  2. Otherwise checks the handler table by `msg.type`.
  3. Falls through to the default handler if no type match.
- Returns the number of messages processed.

`budget = 0` is treated as `budget = 1` (always processes at least one
message if available).

`wasmos_sys_event_loop_drain(loop, budget)` delivers the same way but only what
is already queued, and never parks. It is for a caller that owns its own outer
wait (a select set over several endpoints, a periodic tick) and only needs the
loop's queue handled after waking. Zig (`EventLoop.drain`), Rust
(`EventLoop::drain`) and Go (`EventLoop.Drain`) bind it like `poll`.

---

### Blocking Helpers

`wasmos_sys_ipc_recv_matching(reply_endpoint, request_id, *out_reply)`:
- Loops on `wasmos_ipc_recv` (blocking), discarding messages whose
  `request_id` does not match.
- Returns 0 when the matching reply arrives, `WASMOS_ERR_LIBSYS_RECEIVE_FAILED`
  on a receive error.
- Used for synchronous one-shot requests where out-of-order replies must be
  filtered out without losing them.

---

### Service Lifecycle Utilities

`wasmos_sys_notify_ready(proc_endpoint, source_endpoint)`:
- Sends `PROC_IPC_NOTIFY_READY (0x20C)` to the process manager.
- READY means the service's endpoint is live and accepts requests. It is sent
  as early as that is true, before any dependency is resolved; it is never a
  milestone of the system or of the service's peers. A supervisor waits for it
  within a deadline and kills a unit that does not send it.

`wasmos_sys_svc_watch_*` and `wasmos_sys_svc_await_start` -- name watches
([Process Model and IPC](09-process-and-ipc.md), "Name Watches"):
- A watch set binds to one event loop and installs its `SVC_IPC_NAME_EVENT`
  handler there; each watch follows one name, subscribing first and looking up
  second, and reports every bind to a different endpoint through `on_bind`.
- A watch outlives its provider: on `WASMOS_IPC_HANGUP` from it the client
  drops the peer and calls `wasmos_sys_svc_watch_forget`, because a restarted
  provider may come back on a reused endpoint id, and the next bind rebinds it.
- `wasmos_sys_svc_await_start` is the one-shot form, a future that resolves
  with the endpoint or rejects with `WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT`.
  Deadlines are enforced by `wasmos_sys_svc_watch_set_expire`, which the
  owner calls from its loop: a loop has one timeout hook, and it is the
  owner's.
- The native C runtime (`svc_watch_native.c`) and `libsys.zig`
  (`svcWatch*`, `svcAwaitStart`) carry the same contract.

`wasmos_sys_svc_lookup_retry(proc_endpoint, src_endpoint, name, request_id, retries)`:
- Sends `SVC_IPC_LOOKUP_REQ (0x221)` for the named service, retrying up to
  `retries` times with `sched_yield()` between attempts;
  `WASMOS_ERR_LIBSYS_NOT_REGISTERED` when none answers.
- Superseded by name watches for new code: its bound is a yield count, so how
  long it waits depends on CPU speed, and a provider that registers late or
  restarts is missed. The remaining callers are tracked in #216.

---

### String and Encoding Utilities

`wasmos_sys_ipc_pack_name16(name, out_args[4])`:
- Packs up to 15 characters of a null-terminated string into four `int32_t`
  values (4 bytes per word, little-endian byte order within each word).
- Used to encode service names in IPC messages where the name fits in four
  argument fields.

`wasmos_sys_ipc_unpack_name16(arg0, arg1, arg2, arg3, out, out_len)`:
- Reverses the above packing.

`wasmos_sys_trim_left(s)`, `wasmos_sys_trim_right(s)`:
- In-place / pointer-advance whitespace trimming.
- Used by the rule parser and config readers.

`wasmos_sys_strcpy(dst, dst_cap, src)`:
- Null-terminated bounded string copy.

`wasmos_sha256_hex16_prefix(in, out[17])`:
- Computes a 16-character hex prefix of the SHA-256 of a string.
- Used by the device manager for rule-file fingerprinting.

---

### Multiple Loops per Service

Services with multiple concerns (e.g. device manager) maintain separate
`wasmos_sys_event_loop_t` instances on separate endpoints:

```
device_manager:
  g_dm_ipc_loop       ← main IPC endpoint (commands from other services)
  g_dm_inventory_loop ← inventory endpoint (device records from bus scanners)
  g_dm_query_loop     ← query endpoint (device info requests)
  g_dm_rules_loop     ← rules endpoint (file reads from fs manager)
```

Each loop polls its own endpoint and dispatches to its own set of handlers.
Multiple loops allow the device manager to interleave rule loading with device
arrival events without blocking either path.

---

### Native Variant

`src/libsys/native/zig/libsys.zig` provides equivalent functionality for
native ELF services (compositor, font service). It wraps the native driver
API (`wasmos_driver_api_t`) rather than raw WASM imports, but exposes the
same event loop, intent, and handler patterns.

The Zig native event loop exposes:
- `eventRegister` — registers a handler for a message type
- `eventPoll` / `eventLoop` — drives the polling/blocking loop
- `svcLookupEndpointRetry` — lookup with retry, using the native IPC send path

---

### Hardware Entropy Helpers

`virtio-rng` and future entropy providers register the `hrng` service class.
`libsys` exposes equivalent non-blocking client helpers in the WASM C header,
native C ABI, and native Zig wrapper:

- `random_bytes_async` fills an arbitrary byte array in chunks no larger than
  `HRNG_MAX_BYTES_PER_REQ`.
- `random_int_async` fills one raw `uint32_t`.
- `random_float_async` derives one uniformly distributed `float` in `[0, 1)`
  from 24 entropy bits.

The caller obtains and retains an `hrng` endpoint, supplies a request-state
object and output storage, and runs the existing event loop until the completion
callback receives a status after a successful start. Helpers never issue
synchronous request/reply waits.
Provider status codes (`INVALID`, `NOT_READY`, `IO_ERROR`, or `TIMEOUT`) are
preserved; malformed replies use the libsys `PROTOCOL` status.

---

### Usage Pattern

A typical WASM service main loop:

```c
wasmos_sys_event_loop_t g_loop;
wasmos_sys_event_loop_init(&g_loop, g_ep, 1);
wasmos_sys_event_register(&g_loop, MY_IPC_REQ, handle_req, NULL);
wasmos_sys_event_set_default(&g_loop, handle_unknown, NULL);
wasmos_sys_notify_ready(proc_endpoint, g_ep);

for (;;) {
    wasmos_ipc_recv(g_ep);    // block until message
    wasmos_sys_event_loop_poll(&g_loop, 64);  // drain and dispatch
}
```

Intent-based async send:
```c
wasmos_sys_intent_send(&g_loop, dest, src,
    FS_IPC_OPEN_REQ, arg0, arg1, arg2, arg3,
    on_open_response, ctx_ptr, NULL);
// ... poll loop will fire on_open_response when reply arrives
```

---

### Structural Invariants

1. **Intents are one-shot.** The slot is freed before the callback fires.
   A callback that needs to track the response must copy the message or
   manage its own state.

2. **Handlers are registered by type, not by source.** If two services send
   the same message type, both will dispatch to the same handler. Filter by
   `msg.source` inside the handler if needed.

3. **`poll(budget)` is non-blocking.** It uses `ipc_try_recv`. For blocking
   behavior, call `ipc_recv` first (as in the usage pattern above) to ensure
   the loop wakes only when a message is available.

4. **No more than 16 in-flight intents per loop.** Services that issue many
   concurrent requests must either use multiple loops or complete outstanding
   intents before issuing new ones.

5. **`wasmos_sys_notify_ready` must be called exactly once.** The process
   manager's `start` command blocks until notified. Double-calling is harmless
   but sends an extra IPC message.

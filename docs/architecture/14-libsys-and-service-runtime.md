## libsys and IPC Service Runtime

> **Documentation status: Implemented reference.** Everything described here is
> implemented. The coroutine and future layer, which libsys also carries, is
> described in
> [Coroutines, Futures, and Promises](32-coroutines-futures-promises.md).

This document describes the WASM-side service runtime library (`libsys`): the
event loop, intent tracking, message handler registration, and utility
functions used by WASM drivers and services, and its native counterpart.

**Sources**: `src/libsys/wasm/include/wasmos/libsys.h`,
`src/libsys/wasm/include/wasmos/libsys_string.h`, `src/libsys/wasm/*.c`,
`src/shared/libsys` (both runtimes),
`src/libsys/native/include/wasmos/libsys_native.h` and
`src/libsys/native/zig/libsys.zig` (native variant)

---

### Purpose

`libsys` provides a structured event loop on top of the raw IPC host calls. The
blocking helpers and the string helpers are `static inline` functions in the
headers. The event loop and the parts that need state or coroutines
(coroutines, IPC futures, async filesystem operations, name watches, sysfs
owners) are part of the C library: their sources are in `src/libsys/wasm` and,
where both runtimes share one, `src/shared/libsys` (Shared Sources), with the coroutine
runtime in `src/shared/coroutines` (`coroutines_wasm.c` and the core both
runtimes share, `coroutines_core.c`, doc 32 §49.3), and they build into `libc.a`
and into the shared
library `libc.wlp`
([Dynamic Libraries](41-dynamic-libraries.md)), whose file calls run on them
(libc File Calls). A module that links libc, statically or through `libc.wlp`,
has the runtime with it; there is no separate wasm libsys archive or library.
A Zig guest, which links no libc, compiles the same sources itself:
`libsys_sources.wasm_runtime()` names them all.
The async entry shims (`app_async_entry_wasm.c`, `service_async_entry_wasm.c`)
and the Go glue are compiled into each module that uses them. The package
reader (`wasmos/wap_meta.h`, `wap_meta.c`) is built on TinyCBOR and ships in
`libcbor.a` and `libcbor.wlp`. Native `libsys` (`src/libsys/native`) is a
separate library of its own; a native module compiles its event loop from
`src/shared/libsys/event_loop.c` and its coroutine runtime from
`src/shared/coroutines` (`coroutines_native.c`, `coroutines_core.c` and
`coroutines_<arch>.S`).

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
#define WASMOS_SYS_LOOP_EXTRA_ENDPOINTS 7

typedef struct {
    int32_t in_use;
    int32_t request_id;
    void (*on_resolve)(void *user, const wasmos_ipc_message_t *msg);
    void *user;
} wasmos_sys_intent_t;

typedef struct {
    int32_t in_use;
    int32_t msg_type;
    void (*on_message)(void *user, const wasmos_ipc_message_t *msg);
    void *user;
} wasmos_sys_handler_t;

typedef struct {
    int32_t receiver_endpoint;
    int32_t select_id;                                      // select set the poll parks on, -1 without one
    int32_t next_request_id;
    void (*default_on_message)(void *user, const wasmos_ipc_message_t *msg);
    void *default_user;
    wasmos_sys_intent_t  intents [WASMOS_SYS_INTENT_MAX];   // pending send callbacks
    wasmos_sys_handler_t handlers[WASMOS_SYS_HANDLER_MAX];  // persistent type callbacks
    int32_t poll_timeout_ms;                                // 0 = park until a message arrives
    void (*on_timeout)(void *user);                         // runs when a park delivered nothing
    void *timeout_user;
    int32_t intent_destination[WASMOS_SYS_INTENT_MAX];      // where each intent's request went
    int32_t extra_endpoints[WASMOS_SYS_LOOP_EXTRA_ENDPOINTS]; // add_endpoint, up to 7
    int32_t extra_count;
    int32_t take_cursor;                                     // round robin over the endpoints
    wasmos_sys_intent_reject_fn intent_on_reject[WASMOS_SYS_INTENT_MAX]; // run when an intent's peer ends
} wasmos_sys_event_loop_t;
```

The record is caller-owned and its layout is ABI: `src/libc/rust/coroutine.rs`
and `src/libc/zig/coroutine.zig` declare its fields in the same order, and
`src/libc/go/coroutine.go` holds it as an opaque blob of its size, while the
loop that reads it is the C source in libc. A field therefore never moves:
new fields are appended, and every binding grows at the end with it.
`tests/unit/test_wasm_event_loop_layout.c` pins the wasm32 offsets and
`tests/unit/test_go_abi_sizes.c` the size, since a moved field compiles
cleanly on both sides and is read from its old place.

#### Initialization

`wasmos_sys_event_loop_init(loop, receiver_endpoint, request_id_base)`:
- Sets `loop->receiver_endpoint` and `loop->next_request_id`.
- Creates the loop's select set and adds the receiver endpoint to it. When that
  fails, `select_id` stays -1 and `poll` degrades to a non-blocking drain.
- Clears all intent and handler slots, the added endpoints, and the timeout.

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
The native loop (`wasmos_sys_native_event_loop_add_endpoint`: its poll receives
from each in turn, and its park waits on one select set over them and its
doorbells, so an endpoint or doorbell past eight, the receiver included, is
refused with `WASMOS_FULL`) and the AssemblyScript `EventLoop.addEndpoint`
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

A message that matches no intent and no handler goes to the default handler,
and without one it is dropped with no trace: a new opcode reaches a service
only once it is registered on the loop that receives it. A service's default
handler logs what it gets (type and source), so a lost message is visible. It
never answers one with an error reply: the stray may itself be a reply or an
error from a peer whose default handler answers the same way, and the two
then bounce error replies between them for as long as both run.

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
- Sends an IPC message with an auto-assigned request ID, drawn from the
  loop's counter and always positive: the id after `INT32_MAX` is 1, and a
  counter seeded at 0 or below hands out 1 (`wasmos_sys_intent_cancel` refuses
  ids of 0 and below).
- Registers `on_resolve` to fire when a reply with that `request_id` arrives
  from `dest_ep`.
- Returns `WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL` if the intent table is full (16
  in-flight intents maximum), or the send's status when the send fails.
- The callback fires exactly once; the slot is freed before calling `on_resolve`.

`wasmos_sys_intent_send_with_request_id(...)`:
- Same as above but uses a caller-supplied `request_id`.
- The id must be positive (`WASMOS_ERR_LIBSYS_BAD_ARGS`) and not already pending
  (`WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID`).

`wasmos_sys_intent_cancel(loop, request_id)`:
- Drops the local tracking. The request is not recalled: a late reply matches no
  intent and goes to the type handler or the default handler.

`wasmos_sys_intent_on_reject(loop, request_id, on_reject)`:
- Gives a pending intent a reject callback, `on_reject(user, status)`. It runs
  instead of `on_resolve`, with `WASMOS_PEER_GONE`, when a `WASMOS_IPC_HANGUP`
  names the endpoint the request was sent to; the slot is freed first.
- Returns 0, `WASMOS_ERR_LIBSYS_BAD_ARGS` (a NULL loop or an id of 0 or below),
  or `WASMOS_NOENT` for an id that is not pending.
- An intent without one is released by the hangup with no callback. The kernel
  sends that hangup only if the source endpoint awaits the destination
  (`ipc_peer_await`, doc 09 "Peer Hangup") or has already been answered by it;
  the IPC-future bridge registers the await on every send (doc 32 §51).

#### Polling

`wasmos_sys_event_loop_poll(loop, budget)`:
- Runs the pre-park hooks, then **parks** on the loop's select set for the
  first message (`wasmos_ipc_select_wait_recv`), returning at once when one of
  the loop's endpoints already has one or a doorbell is raised. The park is
  bounded by the earliest timer or a positive `poll_timeout_ms`, whichever is
  sooner, taken after the hooks ran, so a timer a hook arms bounds the park;
  with a timer already due it does not park, and with one due before the
  hooks it runs no hook.
- After the wait and before any dispatch, runs every expired timer and takes
  every doorbell, running the callback of each raised one (doc 32 §51).
- When the park delivers nothing, returns 0; `on_timeout` runs only when the
  wait timed out on `poll_timeout_ms`.
- Takes the rest of the budget only from what is already queued, without parking.
- For each received message:
  1. A `WASMOS_IPC_HEALTH_REQ` liveness probe is answered with
     `WASMOS_IPC_HEALTH_RESP` (same `request_id`, from the endpoint probed) and
     goes no further. The native loop and the AssemblyScript `EventLoop` do the
     same, so the answer means "this loop is turning" for every service on
     one; a supervisor probes the endpoint a unit names in its READY
     (`PROC_READY_FLAG_LIVENESS`).
  2. A `WASMOS_IPC_HANGUP` releases every pending intent whose request went to
     the endpoint named in `msg.arg0`, running each one's reject callback with
     `WASMOS_PEER_GONE`, runs every hangup hook, and then continues to step 3:
     the loop never discards a hangup.
  3. Checks the intent table: if `msg.request_id` matches a pending intent and
     `msg.source` is the endpoint that intent's request was sent to, fires the
     one-shot callback and removes the entry.
  4. Otherwise checks the handler table by `msg.type`.
  5. Falls through to the default handler if no type match.
- Returns the number of messages processed.

`budget = 0` is treated as `budget = 1`. Without a select set the whole poll is a
non-blocking drain, and a bare `while (1) poll()` spins. An endpoint whose
receive fails is passed over for that take, and the poll goes on with the
loop's other endpoints; it returns the count of messages it dispatched. A NULL
loop is refused with `WASMOS_ERR_LIBSYS_BAD_ARGS`, by `poll` and `drain` alike.

`wasmos_sys_event_loop_drain(loop, budget)` runs the expired timers, takes the
doorbells, and delivers the same way but only what is already queued, and never
parks. It is for a caller that owns its own outer
wait (a select set over several endpoints, a periodic tick) and only needs the
loop's queue handled after waking. Zig (`EventLoop.drain`), Rust
(`EventLoop::drain`) and Go (`EventLoop.Drain`) bind it like `poll`, and the
AssemblyScript `EventLoop.drain` ports it (0 from a nested call, as its
`poll`).

---

### Blocking Helpers

`wasmos_sys_ipc_recv_matching(reply_endpoint, request_id, *out_reply)`:
- Loops on a blocking receive and **consumes and discards** every message whose
  `request_id` does not match. It belongs on a private reply endpoint, never on a
  service endpoint, where it would drop incoming requests.
- Returns 0 when the matching reply arrives, or the receive's own negative code.
- It does not check the sender, so an id must be unique per reply endpoint.

`wasmos_sys_ipc_await_reply(endpoint, request_id, out, on_other, user, who, retries)`:
- The same wait, but `on_other` gets first refusal on every other message, and a
  message it does not take is reported as an `[ipc-discard]` line: the first
  `WASMOS_IPC_DISCARD_REPORT_MAX` (8) in full, then every 64th.
- Returns `WASMOS_ERR_LIBSYS_NO_REPLY` once `retries` other messages have passed
  without the reply; `retries <= 0` waits forever.

---

### libc File Calls

libc's POSIX file calls (`open`, `read`, `write`, `close`, `lseek`, `stat`,
`readlink`, `listdir`, ...; `src/libc/src/unistd.c`) and the `FILE` streams over
them are requests of libc's synchronous fs client, which the libsys fs layer
holds (`wasmos_sys_wasm_fs_call`, `wasmos_sys_wasm_fs_call_write`;
`wasmos/libsys.h`, "The synchronous fs client"). The Rust, Go and Zig ports'
synchronous file calls (`wasmos::fs`, `src/libc/rust/wasmos.rs`; `fs`,
`src/libc/go/wasmos.go`; `wasmos.fs`, `src/libc/zig/wasmos.zig`) are requests
of the same client, so a process holds one synchronous fs channel whichever of
them it uses. A Go module without libc compiles the layer from the SDK's
`share/wasmos/go/c` (the TinyGo target names `fs_wasm.c` and `event_loop.c`
among its extra files); a Zig guest compiles `libsys_sources.wasm_fs()` with
the runtime and `c_alloc_shim.c`:

- An endpoint the layer creates on first use, and a `wasmos_sys_event_loop_t`
  over it with its own select set: libc's private loop. The endpoint is the
  layer's alone: its loop receives only its fs channel's messages and the
  kernel's hangups. A file call never receives from an endpoint of the
  caller's, so no message meant for the caller is taken by it.
- Each request is a request of the libsys fs layer (`wasmos/libsys.h`, "The
  libsys fs layer"; doc 33 §"First User: fs-manager") on the fs channel of
  libc's private loop, which the layer opens at the loop's first file call;
  nothing goes to fs-manager's message queue, so a full queue refuses nothing.
  The completion's packed code is the call's result, and `WASMOS_ERR_FS_BUSY`
  is final. Results land straight in the caller's buffer: small ones inline or
  in a slice of the channel's result buffer, large ones through the loop's
  attached I/O buffers.
- The call waits for the request's future by polling the loop, which parks
  on the loop's select set until something arrives. A call is a request and
  its wait, one at a time; a call that needs several requests (a `read` or
  `write` over `WASMOS_SYS_FS_IO_MAX`) makes them in turn.
- Each call names fs-manager's endpoint (`wasmos_fs_endpoint`) when it starts.
  fs-manager's end hangs up the channel and rejects the request in flight with
  `WASMOS_PEER_GONE`; an fs-manager already gone is `WASMOS_PEER_GONE` with
  nothing sent; a channel that ended, or one to an endpoint fs-manager no
  longer has (a restart), is replaced by one to the current endpoint at the
  next call.
- Without fs-manager, or when the client's endpoint or select set cannot be
  created, the call fails with `WASMOS_ERR_FS_NOT_READY`. Every failure is a packed code
  (`unistd.h`, "How failure is reported").

The caller's thread does not run while a file call waits, so a program whose
own loop must keep serving -- a service, the shell -- uses the libsys fs
layer on its own loop instead (`wasmos_sys_wasm_fs_*_async`, doc 32 §51), which
opens that loop a channel of its own, and makes no libc file call.

The AssemblyScript `File`/`fs` binding (`src/libc/assemblyscript/wasmos.ts`)
is a port of the same synchronous client, since `asc` links no C: an endpoint
and an AS `EventLoop` (`eventloop.ts`) of its own, and on that loop one fs
channel with libc's params, opened by the AS channel client (`chan.ts`, a port
of the loop-form client; doc 33 §"Futures and the Library"). A call submits
one request and polls its loop until the request ends; the result targets,
the two I/O buffers, the codes (`fsLastError()`, `WASMOS_ERR_FS_BUSY` final)
and the new channel after fs-manager's end or restart are the C layer's. An
AssemblyScript module links no libc, so this is its one fs channel.

---

### Service Lifecycle Utilities

`wasmos_sys_notify_ready(proc_endpoint, source_endpoint)`:
- Sends `PROC_IPC_NOTIFY_READY (0x20C)` to the process manager and blocks until it
  is acknowledged. The ack arrives on a private endpoint created on first use, so
  `source_endpoint` is unused. The wait matches by request id and discards
  anything else it receives, so on the service endpoint it would drop a
  client's first request that races in after registration; the private
  endpoint receives nothing but the ack.
- `wasmos_sys_notify_ready_nowait(proc_endpoint)` does not wait. It is for a
  long-lived service that the process manager's own reads depend on, such as a
  filesystem backend: waiting there can close a cycle. A one-shot service that
  exits after READY needs the waiting form.
- The kernel marks a WARP guest READY by itself at its first blocking
  single-endpoint receive (`ipc_select_one`, `ipc_recv_messages`;
  `src/kernel/warp/link_ipc.cpp`), unless its package requires an explicit
  READY. A wait on a select set -- the event loop's park -- does not, so an
  app or service driven by an event loop, or any unit a supervisor waits on,
  sends READY itself.
- READY means the service's endpoint is live and accepts requests. It is sent
  as early as that is true, before any dependency is resolved; it is never a
  milestone of the system or of the service's peers. A supervisor waits for it
  within a deadline and kills a unit that does not send it.

`wasmos_sys_svc_watch_*` and `wasmos_sys_svc_await_start` -- name watches
([Process Model and IPC](09-process-and-ipc.md), "Name Watches"):
- A watched name is at most 16 characters (the packed `SVC_IPC_LOOKUP_REQ`).
- A watch set binds to one event loop and installs its `SVC_IPC_NAME_EVENT`
  handler there; each watch follows one name, subscribing first and looking up
  second, and reports every bind to a different endpoint through `on_bind`.
- A watch outlives its provider: on `WASMOS_IPC_HANGUP` from it the client
  drops the peer and calls `wasmos_sys_svc_watch_forget`, because a restarted
  provider may come back on a reused endpoint id, and the next bind rebinds it.
- The process manager's end while a watch's subscribe or lookup is pending
  fails the watch with `WASMOS_PEER_GONE` (the intents' reject callbacks).
- `wasmos_sys_svc_await_start` is the one-shot form, a future that resolves
  with the endpoint or rejects with `WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT`
  (or the watch's failure).
  Deadlines are enforced by `wasmos_sys_svc_watch_set_expire`, which the
  owner calls from its loop: a loop has one timeout hook, and it is the
  owner's.
- One source, `src/shared/libsys/svc_watch.c`, implements both the WASM
  functions and the native `wasmos_sys_native_svc_watch_*` ones (Shared
  Sources); `libsys.zig` (`svcWatch*`, `svcAwaitStart`) binds the native ones
  with the same contract.

`wasmos_sys_sysfs_owner_*` -- the owner side of the sysfs protocol
([sysfs](40-sysfs.md), "Ownership"):
- The owner binds to an event loop whose endpoint serves nothing but the
  owner, finds sysfs through the `sysfs` class (subscribe first, enumerate
  second), and registers its whole tree again whenever a sysfs appears.
- Registrations go one request at a time, in the order they were made, one
  subtree per REGISTER; the rest wait in a queue held in a transfer buffer the
  owner owns, so the helper needs no allocator.
- A render or stream request is served only from a buffer the requesting
  sysfs itself lent: READ|WRITE for a render, READ for a stream request.
  Anything else is refused `WASMOS_ERR_SYSFS_BAD_REQUEST` unread.
- Init, add and unregister return packed codes (`WASMOS_ERR_LIBSYS_BAD_ARGS`,
  `WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL`, `WASMOS_NOMEM`, a send's status).
- One source, `src/shared/libsys/sysfs_owner.c`, implements both the WASM
  functions and the native `wasmos_sys_native_sysfs_owner_*` ones (Shared
  Sources). Stream serving (`wasmos_sys_sysfs_owner_serve_streams`,
  `wasmos_sys_sysfs_stream_answer`) is WASM-only; the native helper serves
  LEAF renders, as doc 40 states. `libsys.zig` (`sysfsOwner*`) binds the
  native functions.

`wasmos_sys_svc_lookup_retry(proc_endpoint, reply_endpoint, name, request_id_base, attempts)`:
- Sends `SVC_IPC_LOOKUP_REQ (0x221)` for the named service, up to
  `attempts` times (at least once) with `sched_yield()` between attempts;
  `WASMOS_ERR_LIBSYS_NOT_REGISTERED` when none answers.
- Superseded by name watches for new code: its bound is a yield count, so how
  long it waits depends on CPU speed, and a provider that registers late or
  restarts is missed. The remaining callers are tracked in #216.

---

### String and Encoding Utilities

`wasmos_sys_ipc_pack_name16(name, out_args[4])`:
- Packs up to 16 characters of a null-terminated string into four `int32_t`
  values (4 bytes per word, little-endian byte order within each word). A longer
  name is truncated; a 16-character name carries no terminator.
- Used to encode service names in IPC messages where the name fits in four
  argument fields.

`wasmos_sys_ipc_unpack_name16(arg0, arg1, arg2, arg3, out, out_len)`:
- Reverses the above packing.

Bounded copies into a fixed buffer use libc's `str_copy_bytes` and
`str_copy` (`src/libc/include/string.h`; the kernel has the same pair in
`src/kernel/include/string.h`, kept identical). `str_copy_bytes` is
all-or-nothing: a source that does not fit (`src_len >= dst_len`) is refused
and `dst` is left untouched, which is the form for a name, key or path whose
truncation would name something else. `str_copy` truncates and always
terminates. A component does not carry a private copy loop of either.

`libsys_string.h` holds NULL-tolerant string helpers:
- `wasmos_sys_strlen`, `wasmos_sys_strcmp`, `wasmos_sys_strcasecmp`,
  `wasmos_sys_streq`: a NULL operand counts as the empty string.
- `wasmos_sys_str_append(dst, dst_len, src)`: bounded append.
- `wasmos_sys_is_space`, `_is_alpha`, `_is_digit`, `_is_alnum`, `_to_lower`,
  `_to_upper`, `_to_lower_ascii`: classification and case on a `char`.
- `wasmos_sys_trim_left`, `wasmos_sys_trim_right`, `wasmos_sys_trim`:
  pointer-advance, in-place, and combined whitespace trimming. The rule parser
  and config readers use them.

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
  g_dm_mount_loop     ← mount replies
  g_dm_sv_loop        ← supervisor events
  g_dm_spawn_loop     ← replies and events of the drivers it spawns
```

Each loop has its own endpoint, handlers, and request-id base. A service with
several loops owns the outer wait and drains each loop after waking. It never
calls `poll` on one loop and then on another: `poll` parks while its own loop
is empty, so the second loop's messages wait behind the first loop's park. A service
whose endpoints can share one set of handlers adds them to a single loop instead
(Several Endpoints).

---

### Native Variant

The native C runtime (`src/libsys/native/*.c`, `libsys_native.h`) provides the same
event loop, intents, handlers, IPC futures, name watches and the sysfs owner
helper for native ELF
services (compositor, font service, network stack). It works on the native driver
API (`wasmos_driver_api_t`) rather than WASM imports.
`src/libsys/native/zig/libsys.zig` binds it for Zig. The event loop is the WASM
loop's source, `src/shared/libsys/event_loop.c` (Shared Sources), so intents,
handlers, dispatch, timers and hooks behave the same in both runtimes: request
ids are 1..`INT32_MAX`, a refused timer or hook is
`WASMOS_ERR_LIBSYS_BAD_ARGS`, a failing receive is passed over, and a NULL loop
or an `api` without `ipc_recv` and `sched_current_pid` is refused with
`WASMOS_ERR_LIBSYS_BAD_ARGS`.

The native loop differs in how it waits: its poll never parks. A native service
sleeps in its idle hook, in `wasmos_sys_native_event_loop_park`, which waits on a
select set over the loop's endpoints and doorbells, bounded by the earliest
timer (doc 32 §50). Its capacities are its own: 24 handlers
(`WASMOS_SYS_NATIVE_HANDLER_MAX`), and an endpoint or doorbell is admitted only
while park's one select set has room for it (`WASMOS_FULL` past
`WASMOS_SYS_NATIVE_LOOP_SELECT_EPS`, 8, the receiver included). Its IPC futures
keep the WASM bridge's contract (doc 32 §50): a reply-status callback may answer
`WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT`, and every send awaits its destination, so
an `api` without `ipc_peer_await` is refused with `WASMOS_ERR_LIBSYS_BAD_ARGS`
and nothing is sent.

The Zig binding's event-loop functions are `eventLoopInit`, `eventRegister`,
`eventSetDefault`, `intentSend`, `intentSendWithRequestId`, `intentCancel`,
`eventLoopPoll`, `eventLoopPark`, `eventLoopAddDoorbell`, `eventLoopAddTimer`,
`eventLoopCancelTimer` and the hook add/remove pairs; `svcLookupRetry` and `svcLookupEndpointRetry` look a service up
with retry.

---

### Shared Sources

A part of libsys whose logic does not depend on the runtime is one source in
`src/shared/libsys`, compiled once per runtime: into `libc.a` and `libc.wlp`
for WASM, into each native module that uses it for native. The coroutine
runtime's define selects the runtime -- `WASMOS_COROUTINES_RUNTIME_WASM` or
`WASMOS_COROUTINES_RUNTIME_NATIVE`, exactly one, as for `coroutines_core.c`
([Coroutines, Futures, and Promises](32-coroutines-futures-promises.md) §49.3)
-- because a shared source settles futures of the coroutine core built for the
same runtime. `scripts/buildgen/libsys_sources.py` names the sources and
re-exports the defines.

| Source | WASM entry points | Native entry points |
|---|---|---|
| `event_loop.c` | `wasmos_sys_event_loop_*`, `wasmos_sys_event_*`, `wasmos_sys_intent_*` | `wasmos_sys_native_event_loop_*`, `wasmos_sys_native_event_*`, `wasmos_sys_native_intent_*` |
| `svc_watch.c` | `wasmos_sys_svc_watch_*`, `wasmos_sys_svc_await_start` | `wasmos_sys_native_svc_watch_*`, `wasmos_sys_native_svc_await_start` |
| `sysfs_owner.c` | `wasmos_sys_sysfs_owner_*`, `wasmos_sys_sysfs_stream_answer` | `wasmos_sys_native_sysfs_owner_*` |

A feature only one runtime offers stays in the shared source behind that
runtime's define: `sysfs_owner.c`'s stream serving is WASM-only. In
`event_loop.c` the runtime sections hold how a loop waits -- the WASM loop's
select set, made at init, on which `poll` parks; the native loop's `park`, which
rebuilds its set when an endpoint or doorbell was added -- and each runtime's
public functions; everything else is one shared body. Its capacities stay in
the glue, since the record layouts fix them: `TRANSPORT_LOOP_INTENT_MAX`,
`_HANDLER_MAX`, `_EXTRA_ENDPOINTS` and `_DOORBELLS`.

A shared source is written against a transport surface, which an internal glue
header maps onto the runtime: `transport_wasm.h` onto the WASM event loop
(`wasmos/libsys.h`), the IPC and transfer-buffer host calls and
`wasmos_sched_ticks`; `transport_native.h` onto the native event loop and the
driver API table it borrows. The surface is static inline functions over runtime-typed ids and
buffer views:

| Name | WASM | Native |
|---|---|---|
| `transport_loop_t`, `transport_msg_t` | `wasmos_sys_event_loop_t`, `wasmos_ipc_message_t` | `wasmos_sys_native_event_loop_t`, `nd_ipc_message_t` |
| `transport_word_t`, `_endpoint_t`, `_request_t`, `_buffer_t` | `int32_t` | `uint32_t` |
| `transport_ready(loop)` | a non-NULL loop | a loop whose `api` has the transfer-buffer entries |
| `transport_endpoint_valid(ep)` | `ep >= 0` | `ep != WASMOS_SYS_NATIVE_ENDPOINT_NONE` |
| `transport_ticks(loop)` | `wasmos_sched_ticks` | `api->sched_ticks`, 0 without one |
| `transport_intent_send`, `_cancel`, `_on_reject`, `transport_event_register` | `wasmos_sys_intent_*`, `wasmos_sys_event_register` | `wasmos_sys_native_intent_*`, `wasmos_sys_native_event_register` |
| `transport_pack_name16(name, words)` | `wasmos_ipc_pack_name16` | `wasmos_sys_ipc_pack_name16_native` |
| `transport_xfer_stage(loop, bytes, size, &id)` | `wasmos_xfer_stage` | `api->xfer_buffer_acquire`, then a copy through the mapping |
| `transport_xfer_release(loop, id)` | `wasmos_xfer_buffer_release` | `api->xfer_buffer_release` |
| `TRANSPORT_ENDPOINT_NONE` | -1 | `WASMOS_SYS_NATIVE_ENDPOINT_NONE` |
| `transport_serve_ready(loop)` | a non-NULL loop | `api` also has the borrow, lent-buffer mapping, `ipc_send` and `sched_current_pid` entries |
| `transport_xfer_t`; `transport_xfer_acquire(loop, size, &xfer)` | the id; `wasmos_xfer_buffer_acquire` | the id and its mapping; `api->xfer_buffer_acquire` |
| `transport_xfer_read`, `_write`, `_copy` (owned buffer, offset) | `wasmos_xfer_buffer_read` / `_write`, a stack chunk between two buffers | a copy through the mapping |
| `transport_xfer_lend_read(loop, grantee, id)` | `wasmos_xfer_buffer_borrow(..., READ)` | `api->xfer_buffer_borrow(..., READ)` |
| `transport_lent_t`; `transport_lent_open(loop, id, lender, writable, &lent)` | `wasmos_ipc_endpoint_owner`, then `wasmos_xfer_buffer_lent_by` | `api->xfer_buffer_lent_borrow`, then `api->xfer_buffer_map_borrowed` |
| `transport_lent_size`, `_read`, `_write`, `_close` | the transfer capacity; the read/write host calls; nothing to close | the mapping's size; a bounded copy; `api->xfer_buffer_unmap_borrowed` |
| `transport_reply(loop, to, type, request_id, arg0, arg1)` | `wasmos_ipc_send` | `api->ipc_send` as `api->sched_current_pid()` |
| `transport_loop_can_send`, `_can_receive`, `_has_clock` (the event loop's) | a non-NULL loop | `api` has `ipc_send`; `ipc_recv` and `sched_current_pid`; `sched_ticks` |
| `transport_loop_context(loop)` | 0 | `api->sched_current_pid()` |
| `transport_loop_send(loop, ctx, msg)` | `wasmos_ipc_send` | `api->ipc_send` |
| `transport_loop_try_recv(loop, ctx, ep, &msg)` | `wasmos_ipc_try_recv_messages`, true for one message | `api->ipc_recv`, true for 0 |
| `transport_loop_doorbell_take(loop, ctx, ep)` | `wasmos_ipc_notification_take` | `api->ipc_notification_take` |

A buffer a peer lent is opened only when that peer -- the process owning the
request's source endpoint -- lent it with the rights asked for; a process's own
buffers and buffers a third process lent it are not, since buffer ids are not
secret ([DMA Transfers](12-dma-transfers.md)).

An intent's request id 0 is "no request" in both runtimes. The public records
keep the layouts each runtime's header fixes; where they differ -- a WASM watch
marks "unbound" and "no buffer" with -1 in `endpoint` and `buffer_id`, a native
one with its `bound` and `has_buffer` flags; a WASM sysfs owner marks a held
buffer by a non-negative id and a request in flight by a non-zero
`sent_request`, a native one with its `has_*` and `in_flight` flags and keeps
the queue's and the lookup's mappings -- the shared source maps both onto
one set of accessors in a record section of its own, and defines each
runtime's public functions as wrappers over its shared ones. Native ring 3 is
freestanding, and a Zig guest compiles the WASM build against its compat
`<string.h>` without libc: a shared source uses only `strlen`, `memcpy` and
`memset`. A Zig guest has them from its C shim; a native module that compiles a
shared source compiles `src/libc/src/string.c` and `mem.c` as well.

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
Statuses are the packed `hrng` domain. A provider's code (`INVALID`, `NOT_READY`,
`IO_ERROR`, or `TIMEOUT`) is preserved; a malformed reply is
`WASMOS_ERR_HRNG_PROTOCOL`. The provider's end while a chunk is outstanding
completes the request with `WASMOS_PEER_GONE`.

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
    wasmos_sys_event_loop_poll(&g_loop, 64);  // park, then drain and dispatch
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

3. **`poll(budget)` parks; `drain(budget)` does not.** A loop over `poll` sleeps
   until a message arrives. A preceding `ipc_recv` is wrong: it takes the message
   the loop would have dispatched.

4. **No more than 16 in-flight intents per loop.** Services that issue many
   concurrent requests must either use multiple loops or complete outstanding
   intents before issuing new ones.

5. **`wasmos_sys_notify_ready` must be called exactly once.** The process
   manager holds the reply to a service or driver spawn until it is notified.
   Double-calling is harmless but costs an extra round trip.

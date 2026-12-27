# Completion Channels

> **Documentation status: partly implemented** (changes 1 and 2 below); the
> channel itself is designed, not implemented. The file keeps the path `docs/architecture/33-completion-ports.md`,
> so links and issue #203 still resolve. Its subject is **completion channels**:
> a client↔service channel in libsys over shared-memory rings. There is no
> kernel completion object.
>
> **Implemented, and built on here:**
> - the SPSC ring (`src/drivers/include/wasmos/ringbuf.h`);
> - transfer buffers, borrows and the frame-pinning copies
>   ([DMA Transfers](12-dma-transfers.md); #848, #1063);
> - owed kernel messages and context watches (doc 09);
> - the libsys event loops and the IPC-future bridge
>   ([Coroutines, Futures, and Promises](32-coroutines-futures-promises.md)
>   §50–§51);
> - notify grants ([Process Model and IPC](09-process-and-ipc.md), "Notify
>   Grants: Peer Doorbells"), the event loops' doorbells, timers, hangup
>   hooks and pre-park hooks (§"Event-Loop Support"), and the net-stack TX
>   doorbell (§"Socket TX Doorbells and #1062").
>
> **Delivered in four changes, each stacked on the one before:**
> 1. ring hardening (#1083) and reserved revoked WASM windows (#1084):
>    implemented;
> 2. notify grants, the event-loop extensions and the net-stack TX doorbell
>    (#1062): implemented;
> 3. `BUFFER_BORROW_OFFER` (§"Opening a channel"), the channel library,
>    fs-manager serving channels, and the libsys, libc and language-port file
>    layers moving to channels: designed, not implemented;
> 4. the services and utilities that send fs-manager requests directly moving
>    to channels: designed, not implemented.
>
> **Prerequisites, merged:** #137 (the in-kernel process manager reserves each
> reply as an owed message, so a full client queue cannot drop it) and WASM
> atomic read-modify-write (#329).

## Purpose and Scope

A message endpoint holds `IPC_QUEUE_DEPTH` (32) messages, and a send to a full
one is refused with `WASMOS_FULL`. A refused request has no event for room, so
the sender yields and retries (#1062). A refused reply is lost unless the server
keeps it and tries again: fs-manager retries a bounded number of times with
yields between tries, and the process manager sends once (#137).

A **completion channel** takes a client's request traffic to one service off the
service's IPC queue entirely:

- **Rings.** The client owns a submission ring, a completion ring and a result
  buffer, and lends all three to the service.
- **Records.** Request records go into the submission ring. For each one, the
  service writes the result payload into the client's result buffer and a small
  completion record into the completion ring.
- **Doorbells.** Each side rings the other's doorbell, a notify grant, which
  coalesces and is never refused.
- **The kernel's part:** setup (borrow, map, the open notice), the doorbells,
  and the frame-pinning copy that writes results.
- **No refusals.** Nothing on the channel's path touches an IPC queue, so
  nothing on it is refused.

| Traffic | Mechanism |
|---|---|
| A doorbell: "look at our shared memory" | notify grant (doc 09) |
| A client's request stream to a service it uses repeatedly | completion channel |
| A one-off request (a startup lookup) | plain IPC and an IPC future, unchanged |
| Events, one-way messages | message endpoints, unchanged |

The model is Linux io_uring rather than Windows IOCP. An IOCP is a kernel object
the kernel posts packets to. io_uring is a submission ring and a completion ring
in shared memory, where the kernel signals. In WASMOS the I/O provider is a
user-space service, so the rings are client-owned memory shared with that
service, and the kernel only signals.

Out of scope: stream replies; a cancel record to the service; delegating a
channel to a third process.

## The Channel

### Buffers and ownership

At open the client acquires three transfer buffers and lends each to the
service:

| Buffer | Content | Producer → consumer | Lent rights |
|---|---|---|---|
| submission ring (**SQ**) | variable-length request records | client → service | READ \| WRITE |
| completion ring (**CQ**) | fixed-size completion slots: a 32-byte header (with four reply words) plus `inline_bytes` of inline result | service → client | READ \| WRITE |
| **result buffer** (optional) | result payloads, one slice per outstanding request | service → client | WRITE |

A request may instead direct its result into a buffer the application lent to
the service itself (§"Result targets").

Each ring is a `wasmos_ringbuf_t` region. In each ring, each party writes one
header index: the producer `write`, the consumer `read`, as on a socket ring
(doc 22). Because the client owns all three buffers:

- the client sizes them;
- when the client ends, the kernel revokes the borrows;
- the service holds nothing a client can pin.

The ring header's `flags` word is not used. Since WASM atomic read-modify-write
landed (#1094) a guest could OR it, but close and failure already travel
in-band or as a hangup, and an in-band record carries the token and order
that a flag bit cannot.

### Sizes are per channel

The client chooses every size when it opens a channel, in a
`wasmos_sys_chan_params_t`:

- `sq_bytes`: the SQ data capacity, a power of two;
- `cq_entries`: the number of completion slots, a power of two;
- `inline_bytes`: inline result space per completion slot, a multiple of 4.
  The library default is 256; 0 makes a status-only channel. A slot is
  `32 + inline_bytes` bytes;
- `max_request`: the largest request payload;
- `result_bytes`: the result buffer size, for results larger than
  `inline_bytes`. 0 means no shared result buffer, so such results go into an
  application buffer (§"Result targets");
- `result_chunk`: the slicing policy. 0 means variable slices: each submit states
  its own result capacity, and the library carves it first-fit from the result
  buffer. A non-zero value means fixed chunks: `result_bytes / result_chunk`
  slices of that size, and a submit's result capacity may not exceed it.

A field left 0 takes the library default, `WASMOS_CHAN_DEFAULT_*` in
`wasmos/chan.h` (the libsys channel header, shared by the WASM and native
builds). A protocol's client library overrides the defaults for its protocol.
For example, libc's file calls set their own in libc's channel setup, sized to
the largest read they serve without a separate buffer.

The service states what it accepts in a `wasmos_sys_chan_limits_t`, passed when
it starts serving: the most of each size, and the most channels. An open over
a limit fails with `BAD_OPEN`, and the service writes its limits into the open
descriptor so the client can reopen within them.

**Outstanding requests** are bounded by:

- `cq_entries - 1`, since each outstanding request reserves one CQ slot and one
  is kept for the close acknowledgement (§"Closing");
- for requests whose result does not fit inline, the result-buffer space the
  client's slice allocator has free (with fixed chunks, the number of free
  chunks).

**Memory trade-off.** CQ memory is `cq_entries × (32 + inline_bytes)` plus the
64-byte header:

| Channel | CQ memory |
|---|---|
| 64 entries, 256 inline bytes (the default) | 18 KiB |
| 64 entries, status-only (`inline_bytes = 0`) | 2 KiB |

Inline space is paid for every slot, whether a request uses it or not. A
channel whose results are mostly large uses a small `inline_bytes` and a
result buffer or attached buffers instead.

SQ space is not a bound: a full SQ is a local wait.

### Records

**SQ record.** One ring record (`wasmos_ringbuf_write_record`: a 4-byte length
prefix, then the bytes, published whole). The bytes start with this header:

```c
/* abi: wasm32 and native, 28 bytes, little-endian, no padding. */
typedef struct {
    uint32_t token;            /* the client's; non-zero */
    uint32_t opcode;           /* the service protocol's request opcode (abi/opcodes.yaml) */
    uint32_t length;           /* payload bytes after this header; <= max_request */
    uint32_t result_target;    /* WASMOS_CHAN_RESULT_INLINE (0), _SLICE (1), _ATTACHED (2) */
    uint32_t result_max;       /* the declared maximum result size; 0: no result payload */
    uint32_t result_buffer_id; /* _ATTACHED: the application buffer; else 0 */
    uint32_t result_offset;    /* _SLICE / _ATTACHED: where the result goes; _INLINE: 0 */
} wasmos_chan_request_t;
```

The payload is the protocol's, with no limit of four words. It holds values,
not pointers. Bulk input, or output larger than a slice, lives in a separate
client-owned transfer buffer named by id, offset and size. The service checks
such a buffer with `xfer_buffer_lent_by` / `xfer_buffer_lent_borrow` against the
channel's client context, as for a plain-IPC request.

**CQ slot.** Fixed size and raw, with no length prefix. The CQ keeps the
ringbuf header and its validation (shadow indices, clamping, #1083), but its
`capacity` is `cq_entries` and its indices count slots, not bytes. Slot `i`
lies at `header + (i mod cq_entries) × (32 + inline_bytes)`, so a slot is
never split at the wrap. The slot accessors live in the channel library.

```c
/* abi: 32 bytes, followed in the slot by inline_bytes of inline result. */
typedef struct {
    uint32_t token;          /* the request's, echoed */
    uint32_t opcode;         /* the request's, echoed */
    int32_t status;          /* 0, or a negative packed error code */
    uint32_t result_length;  /* bytes written (inline, or at the request's range);
                              * <= result_max */
    uint32_t reply[4];       /* the protocol's reply words */
} wasmos_chan_completion_t;
```

**Reply words.** Every completion carries the four words that the
protocol's IPC response carries in `arg0`–`arg3`, wherever the result payload
went. A protocol keeps the reply-word meaning it has today, so values such as
a READDIR cursor are not lost when the listing goes to a slice or an attached
range. They live in the slot header, never in the inline bytes, so
`inline_bytes` stays payload only. For the fs protocol, see §"First User:
fs-manager", "Completion encoding".

### Result targets

A small result rides inline in its completion slot. A larger one is a
transfer-buffer item: the service writes the payload into a range of a
client-owned buffer that the request names, then publishes the completion
slot.

**The target is chosen at submit, by the declared maximum.** Every submit
declares the largest result it accepts (`result_max`):

- **`result_max <= inline_bytes`:** the target is `INLINE`. No slice is
  reserved, and the service writes the result into the completion slot.
- **`result_max > inline_bytes`:** the target is `SLICE`, a slice the library
  reserves in the channel's result buffer. Or it is `ATTACHED`, a range of an
  attached application buffer, when the submit names one.

The choice cannot wait until the service knows the actual size. Nothing on the
channel is refused because every outstanding request has its completion slot
and its result space reserved before the request goes out. A service that
could ask for result space after the fact would need the client to have some
free, and might not get it.

**Size enforcement.**
- **Service.** It never truncates. A result larger than `result_max` is not
  written; the request completes with `WASMOS_ERR_CHAN_RESULT_TOO_LARGE` and
  `result_length = 0`. The caller may resubmit with a larger maximum.
- **Client.** It checks `result_length <= result_max`, and for an `INLINE`
  completion also `result_length <= inline_bytes`. A larger value is
  `WASMOS_ERR_CHAN_PROTOCOL` and fails the channel.

The rest of this section covers the `SLICE` and `ATTACHED` targets.

**Mechanism in the library, policy in the application.** The library alone
does the security-relevant part:

- it lends the target buffers;
- it gives each request a range and holds that range until the request's
  completion arrives, also after a deadline or cancel;
- it checks the reported length.

The application chooses only sizes and where results go.

There are two kinds of out-of-line target, and a request above `inline_bytes`
names one of them:

1. **The channel's result buffer** (`SLICE`). The library lends it at open
   (WRITE) and carves it per the channel's `result_chunk` policy. It is the
   default for results above `inline_bytes`.
2. **An application buffer** (`ATTACHED`, `result_buffer_id` = its id). The application
   lends one of its own buffers to the service once and keeps it lent for as
   long as it uses it:
   - it registers the buffer with
     `wasmos_sys_chan_attach_buffer(chan, buffer_id, size)`, which lends it to
     the service's endpoint with `BUFFER_BORROW_WRITE`, unless it is already
     lent, and records its extent;
   - it unregisters with `wasmos_sys_chan_detach_buffer(chan, buffer_id)`,
     which returns a future. The future resolves once no outstanding request
     still holds a range of the buffer.

   A submit then passes `wasmos_sys_chan_target_t {buffer_id, offset,
   capacity}` in place of a result capacity. Large results, such as file
   reads, land directly in the application's memory, with no copy through the
   shared result buffer.

**Client-side validation (the library).**
- **Submit.** The library refuses (`WASMOS_ERR_CHAN_NOT_ATTACHED` or
  `WASMOS_ERR_CHAN_NO_CAPACITY`):
  - a target buffer that is not attached;
  - a range not inside the attached extent (64-bit arithmetic, no overflow);
  - a range that overlaps a range an outstanding request holds in the same
    buffer.

  Held ranges live in a per-buffer interval list, growable.
- **Completion.** It checks `result_length <= result_max`, which is the
  capacity of that request's range. A larger value is `WASMOS_ERR_CHAN_PROTOCOL` and fails the channel.
- **Release.** The range is released only when the completion has been
  consumed:
  - for the channel's result buffer, when the caller calls
    `wasmos_sys_chan_release_result`;
  - for an application buffer, when the completion is delivered.

**Service-side validation, for every `SLICE` or `ATTACHED` request.** In
these, `result_max` is the range's capacity. A buffer id in a request is a
claim, so the library checks it before writing:
1. Is the target `xfer_buffer_lent_borrow(buffer_id, client_context,
   BUFFER_BORROW_WRITE)`? The check is against this channel's client context,
   so a client cannot name a buffer some other client lent the service (the
   confused deputy). This is the check plain-IPC fs requests make today.
   - The WASM host call is keyed by lender context (`abi/hostcalls.yaml`,
     `xfer_buffer_lent_borrow`).
   - The native hook is keyed by lender ENDPOINT (`wasmos_native_driver.h:348`,
     `native_driver.c:1373-1387`). ABI 20 therefore appends
     `xfer_buffer_lent_borrow_context(buffer_id, lender_context, flags)`, which
     calls the same `xfer_buffer_check_lent` core. A channel is keyed by
     context, and an endpoint of the client may be gone while its borrows still
     stand.
2. For a `SLICE`, does `result_offset + result_max` (64-bit) fit within
   `result_bytes` as cached at open? For an `ATTACHED` range there is no
   separate size check. The write itself refuses past the object with
   `WASMOS_ERR_XFER_BUFFER_RANGE`, and the request completes with that code.
3. It writes at most `result_max` bytes at `result_offset`:
   - a WASM service with `xfer_buffer_write(buffer_id, result_offset, src,
     n)`. The call runs through `xfer_buffer_copy_in`, which checks the WRITE
     right and the object's extent (`xfer_buffer_check_copy_range`) and holds
     the frames it writes for the duration of the copy (#848, #1063), so the
     service needs no window;
   - a native service through its borrowed mapping, `memcpy` of `n` bytes
     into the range. On a revoke that mapping writes zero frames (doc 12, "CPU
     windows").

   The kernel bounds the write to the object. The library bounds it to the
   request's range: `n <= result_max` is checked before the call, and
   `result_length` reports `n`.
4. **Failure.** If the check or the write fails (the buffer was released, the
   borrow revoked, out of range), the request completes with that status and
   `result_length = 0`.

Buffer ids are never reused (`g_next_buffer_id`, `xfer_buffer.c:95`), so a
check made per request cannot be fooled by a recycled id.

**Teardown.**
- **Cancel or deadline.** A range stays held until its completion arrives,
  because the service may still be writing into it.
- **Close or failure.** Every range, inline slot, chunk and slice stays held
  until the service acknowledges the close, or until the service ends
  (§"Closing"). Only then does the library:
  - release the channel's own buffers;
  - unborrow the application buffers it lent itself;
  - forget the ranges it held in buffers the application lent.

  So a range in an application buffer that stays lent is never handed back to
  the application while the service could still write into it.
- **A late completion.** After the service has dropped a channel,
  `wasmos_sys_chan_complete` on it writes nothing and returns
  `WASMOS_ERR_CHAN_CLOSED`. A service that completes asynchronously (fs-manager,
  from backend replies) holds the request handle, which names its channel by
  `{index, generation}`, not by pointer. Dropping a channel bumps the
  generation, so a stale handle resolves to nothing.

### Validation

Neither side trusts the other's half of a buffer (doc 09, "Vring Bulk
Transport").

**Shadow indices.** Each side keeps its own index of each ring privately (a
consumer its `read`, a producer its `write`) and never reads it back from shared
memory. It stores the index only to publish it. Each scan reads the peer's
index once and checks it against the previous value and the cached capacity:

- consumer: `0 <= peer_write - my_read <= capacity`, and `peer_write` has not
  moved backwards past `my_read`;
- producer: `0 <= my_write - peer_read <= capacity`.

On the CQ, indices count slots, so the checks use `cq_entries` as the capacity. A check that fails is
corruption, never an empty or full ring. This is the #1083 hardening of
`ringbuf.h`, done in the core so net-stack and `net.h` get it too:

- spans derived from a peer index are clamped and reported;
- shadow indices live in the handle;
- `read_record` returns distinct results for empty and corrupt.

A client that rewinds the SQ `read`, or any index, therefore cannot make the
service replay requests. The service never re-reads its own `read`.

**Copy out, then check.** A consumer copies a whole record, or CQ entry, from
the ring into private memory, then validates and parses only that copy. It
never fetches a field from shared memory twice.

**SQ record checks (service), in this order:**
- prefix `>= 28` and `== 28 + length`;
- a record with opcode `WASMOS_CHAN_CLOSE` and token 0 is the close record
  (§"Closing"), checked before the token rule;
- `result_target` is one of the three values. `INLINE` requires
  `result_max <= inline_bytes` and `result_buffer_id == result_offset == 0`.
  `SLICE` and `ATTACHED` require `result_max > inline_bytes`;
- `length <= max_request`;
- `token != 0`;
- the result target passes §"Result targets" (service side);
- the opcode is one the service serves.

A record that fails one of these is completed with status
`WASMOS_ERR_CHAN_BAD_REQUEST` when its token and the CQ reservation allow it.
Otherwise it fails the channel.

**CQ entry checks (client), in this order:**
- token 0 with opcode `WASMOS_CHAN_CLOSE` is the close acknowledgement, valid
  only after the client sent the close (§"Closing"); it is checked before the
  token rule;
- the token is outstanding;
- the opcode equals the request's;
- `result_length <= result_max` of that request, and `<= inline_bytes` for an
  `INLINE` completion.

Any failure is a protocol violation: the client fails the channel. A completion
is never matched to a "nearest" token.

**Attach.** `wasmos_ringbuf_attach` checks the magic, version, header size, a
power-of-two capacity that fits the region, and that the capacity equals the
size the open descriptor states. The capacity is cached at attach and never
re-read. Both sides also check each region against the REAL object size, in
64 bits. The client uses the size it acquired. The service uses
`xfer_buffer_borrow_size(borrow_id)`:
`64 + sq_bytes` for the SQ, and `64 + cq_entries × (32 + inline_bytes)` for the
CQ, whose slot array is not covered by the byte-ring check.

**`xfer_buffer_borrow_size(borrow_id)` is new, for WASM and native.**
- **Why new.** The existing native `xfer_buffer_borrowed_size` is keyed by
  MAPPING: it answers 0 unless the caller has that borrow mapped
  (`native_driver.c:864-876`). The open check runs before mapping (step 3,
  then step 4).
- **Contract.** The new call is keyed by the BORROW. It returns the object's
  size for a borrow the caller holds, or a named negative code:
  `WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW` (not the caller's, or ended) or
  `INVALID_CONTEXT`.
- **Where.** It is added in C6: the host call (`abi/hostcalls.yaml`,
  `skills/wasmos-add-hostcall`), the native ABI-20 hook and the ring-3 syscall
  (`abi/syscalls.yaml`).
- **Consequence.** A new host call changes the AOT ABI tag, so every package
  is repacked. That is a build-wide rebuild, not a compatibility break: the
  `.wap` format refuses a stale tag (doc on AOT ABI tags).
- **Rejected.** A probe read at the last byte is a workaround for a missing
  query, and it cannot tell a short object from a revoked borrow.

**Shared primitives.** The CQ (slot-indexed) and `NO_RING` batching reuse the
#1083 hardening through index-level primitives that C3 exports from
`ringbuf.h`:
- `wasmos_ringbuf_avail(rb, unit)` and `wasmos_ringbuf_space(rb, unit)`:
  validated and clamped, in units of the capacity;
- `wasmos_ringbuf_produce(rb, n)`: advances the private `write` shadow
  without publishing;
- `wasmos_ringbuf_publish(rb)`: one release store of the shadow;
- `wasmos_ringbuf_consume(rb, n)`, with its own `publish_read`.

The channel library calls these and implements no index arithmetic of its
own.

**After the peer is gone.**
- A native service's revoked mapping reads zeros.
- A WASM service's revoked window does the same once #1084 is fixed. The fix
  is part of this change (§"Revoked WASM windows").

A zero magic, or a header that no longer attaches, is a dead channel, not a
record.

### Tokens

The client chooses tokens: non-zero, unique among the channel's outstanding
requests, drawn from a per-channel counter that skips outstanding values. The
service treats a token as opaque, echoes it, and keeps no state that depends
on tokens being unique or ordered. A token, its CQ reservation and its result
slice stay held until the client has consumed its completion, also after a
deadline or a cancel. So no late completion lands in space reserved for
another request, or matches a reused token.

### Out-of-order completion

**Contract.**
- **Service.** A service may complete requests in any order: a fast stat may
  complete before an earlier slow read. It keeps no ordering state.
- **Client.** A client matches each completion only by its token. It never
  assumes CQ order equals SQ order, or that a completion implies anything about
  requests submitted before it.
- **Exception.** A protocol that needs ordering between two requests must not
  submit the second until the first completes.

Every resource a request holds is therefore released in whatever order
completions arrive:

- **CQ slots.** Slots have a fixed size and are not tied to particular
  requests. The completion for any request goes into the next free slot, so
  the CQ reservation is a count (outstanding ≤ `cq_entries - 1`), taken at submit
  and given back when a completion is consumed, in any order.
- **Fixed chunks.** The free chunks are a bitmap of chunk indices
  (`result_bytes / result_chunk` bits, allocated at open). Allocation takes
  any clear bit, and release clears that request's bit. Both are independent
  of order, and there is no fragmentation.
- **Variable slices.** Free space is a free list of `{offset, size}` holes,
  sorted by offset, in a growable `list_t`. Allocation is first-fit and splits
  the hole it uses. Release inserts the slice in offset order and merges it
  with its free neighbours on both sides. A hole left by an early completion
  is reused at once, whatever is still outstanding around it. The allocator is
  deliberately not a bump or ring allocator that frees only from the tail:
  there, one slow request would pin all result space behind it.
  - **Fragmentation.** With merging on release, free space is never split by
    a request that has finished, only by requests still outstanding. At most,
    `n` outstanding slices leave `n + 1` holes, and all free space merges back
    into one hole when the channel is idle. The worst case is many small slices
    interleaved with one long-held slice. Applications with mixed sizes and
    long-held requests should choose fixed chunks, or attach a buffer for the
    large results.
  - **No single hole fits.** Total free space can suffice while no single
    hole does. The allocator then answers `WASMOS_ERR_CHAN_NO_CAPACITY`, and
    the submit does not fail: it waits in the client's local backlog with its
    future pending, as an SQ-full submit does. Every completion that frees a
    slice retries the slice queue in submission order, and nothing yields or
    spins. The slice queue is FIFO (§"Backlog"), so a large submit is not
    starved by later small ones. The caller sees
    `NO_CAPACITY` only for a request that can never fit: `result_max` above
    `result_bytes`, or above the fixed chunk size.
- **Attached ranges.** Each is an entry in its buffer's interval list. It is
  removed when its own completion is delivered, independently of every other
  range.
- **Tokens.** A token is freed when its completion is consumed. The counter
  skips tokens still outstanding, so a token freed early may be reused while
  older ones are still outstanding.

### Batched submission

A client may submit several requests and ring once.

- **API.** The library offers two forms:
  - `wasmos_sys_chan_submit(..., flags)` with `WASMOS_SYS_CHAN_NO_RING`,
    followed by `wasmos_sys_chan_flush(chan)`;
  - `wasmos_sys_chan_submit_batch(chan, reqs, n, futures)`, which is N
    `NO_RING` submits followed by one flush.

  The flag is the primitive. It lets code that submits from several places
  (coroutines, a readdir prefetch, stdio) share one ring without building an
  array. The array form is a convenience for callers that already hold one.
  `flags = 0` rings at once, as a single submit does.
- **Admission, one request at a time, in order.** A request is admitted when
  its SQ record fits, a CQ slot is free, and its result space (a slice, chunk
  or attached range) can be reserved. It reserves only its own resources, and
  only when admitted. A request that is not admitted waits in the backlog
  (§"Backlog") with its future pending and nothing reserved. So when only k of
  n fit, the rest are admitted as completions, or SQ room, free space. A batch
  never holds space it cannot use, and nothing yields or spins.

- **Publication.** A `NO_RING` submit writes its record into the SQ and
  advances the client's private `write` shadow only. `flush` publishes the
  shadow with one release store and rings once.
- **The loop flushes before it parks.** Each channel registers a pre-park
  hook on its event loop (§"Event-loop support"), which flushes it. A
  forgotten flush therefore cannot strand admitted requests: they go out
  before the client can wait for them. A library wait outside a loop
  (`wasmos_sys_chan_await`) flushes first as well.
- **Ordering.** A batch implies no order. The out-of-order contract holds
  inside a batch as everywhere else, and a protocol that needs order waits for
  the first completion before submitting the second.
- **Service side.**
  - On a wake the service takes its doorbell, then drains every pending SQ
    record across all its channels, as far as its pacing allows.
  - Completions, whether made during the scan or from continuations, write
    their CQ slot and advance the channel's private CQ `write` shadow.
  - At the end of the scan the library publishes each channel's CQ index once,
    and rings each client with new completions once.
  - Asynchronous completions made between scans are published by the
    service's end-of-turn flush (the pre-park hook, or the loop-less
    `wasmos_sys_chan_service_poll`).

  The result: one ring per client per scan, not per completion.

### Backlog

Requests that cannot be admitted yet wait in two FIFO queues, one per
resource class:

- **The slice queue** holds requests that need result-buffer space (`SLICE`)
  and could not get it.
- **The general queue** holds every other waiting request: `INLINE` and
  `ATTACHED` ones.

**States and what each holds.** Every request is in exactly one state:

| State | Where | Holds |
|---|---|---|
| `WAIT_SLICE` | the slice queue (only a `SLICE` request) | nothing |
| `WAIT` | the general queue (`INLINE` and `ATTACHED` requests) | nothing |
| `ADMITTED` | in the SQ, or awaiting its completion | its CQ slot, its token, and its slice or attached range |
| `DONE` | completion consumed | its slice until `release_result`; nothing else |

**A DONE slice outlives close.** A close or hangup does not take the
result buffer away from slices the application still holds:
- the channel's result buffer is unborrowed from the service at the close
  acknowledgement or hangup, so the service can no longer write;
- the buffer is RELEASED only when the last `DONE` slice is released
  (`wasmos_sys_chan_release_result`), so a slice stays readable until its
  holder lets go;
- the channel record stays in a closed state until then, and its other
  resources are freed at once.

**Rules.**
- A request goes to the queue of its class: `SLICE` requests to the slice
  queue, all others to the general queue. Within a queue, order is FIFO, and
  a new submit goes behind any request already waiting in its own queue.
- Admission is all-or-nothing. Moving from a `WAIT*` state to `ADMITTED`
  takes the CQ slot, the SQ space and, for `SLICE`, the slice, in one step.
  No waiting request ever holds a resource.
- Each freeing event (a completion consumed, SQ room, a slice released)
  first admits from the head of the general queue while it can, then from the
  head of the slice queue.
- A request that needs no result space never waits behind one that does.
- **Every exit releases what the state holds.** A deadline, cancel, close or
  hangup on a `WAIT*` request only removes it. On an `ADMITTED` request it
  fails the future at once, but the slot, token and slice or range stay held
  until the completion or the close acknowledgement arrives. They are then
  released, because the service may still be writing.

**Why two queues.** A single FIFO across all resource kinds can deadlock
dependent requests. Example: a pipe read that holds a slice waits for a write
that is stuck behind a large read waiting for slice space; that slice space
frees only when the pipe read completes. With per-class queues the write
(inline) is admitted past the waiting large read.

**What remains.** Dependent requests can still exhaust CQ slots, which every
request needs. That bound is `cq_entries - 1`, sized by the application, as
with any fixed-depth queue.

**Teardown.** Close, the service's hangup, and a backlogged request's own
deadline or cancel fail and remove `WAIT*` requests (`CLOSED`, `PEER_GONE`,
`TIMEOUT`, `CANCELLED`). They hold nothing, so nothing else is released.

### Nothing is refused

- **CQ `read` before SQ `write`, and the service reads in the same order.** A
  completion's slot counts as free for a new admission only after the client
  has published its CQ `read` with a release store. `flush` publishes CQ
  `read` first and SQ `write` second. The service does the mirror:
  - it loads CQ `read` (acquire) only AFTER it has acquired the SQ `write`
    that made a request visible;
  - before it treats the CQ as full, for a completion made in a scan or
    between scans, it loads CQ `read` again.

  Every request it sees was admitted against a CQ `read` that is at least as
  new as the one the service then reads, so a correct client is never failed
  for a "full CQ".
- **CQ.** The client admits a submission only while it holds a free CQ entry
  and a result slice for it. Every outstanding request therefore has a reserved
  CQ entry and a reserved result range. A service that finds the CQ full is
  facing a client that broke the rule, and it fails the channel; it never
  blocks.
- **SQ.** A submission that does not fit stays in the client's local backlog,
  with its future pending. The client arms the SQ's wait for room
  (`wasmos_ringbuf_arm_space`, the #1060 protocol, doc 22). The service answers
  it (`wasmos_ringbuf_space_waiter`) by ringing the client after each drain
  that freed space.
- **The service paces itself.** It takes SQ records only as fast as it can
  serve them, and leaves the rest in the SQ: that is the client's backpressure.
  When it has capacity again, the library rings the service's own doorbell, so
  the next wait returns at once and the scan resumes. The bit taken at the last
  wake does not have to be rung again by the client.

### Doorbells

Each side owns one notification endpoint for all its channels and grants the
peer a ring (doc 09).

- The client rings once per flush. The service rings each client once per
  scan in which it published completions, or after a drain that answers an
  armed SQ wait.
- A consumer waits, takes the bit (`ipc_notification_take`), then scans all
  its channels.
- **Many clients, one service doorbell.** A wake scans every open channel:
  O(open channels), the net-stack model. A client ringing in a loop costs the
  service scans, never memory. Per-grant badges are the later option.

### Opening a channel

The open must not be refusable either, or the channel would only move #1062.
So it is not a message the client sends. It rides a borrow.

**`BUFFER_BORROW_OFFER`** is a new borrow flag (`0x4`). It asks the kernel to
tell the grantee about the borrow with a message that can never be refused:
`WASMOS_IPC_BORROW_OFFER` (`0xff06`, `kind: notify`, `sender: kernel`), with:

- `arg0` = the buffer id;
- `arg1` = the grantee's borrow id;
- `arg2` = the lender's context;
- `arg3` = the rights.

Like a hangup it is an owed message (doc 09, "Peer Hangup"): never refused,
never lost for memory, queued behind everything sent before it. `ipc_send_from`
refuses the type from guests, like `WASMOS_IPC_HANGUP`.

**The grantee must be a live MESSAGE endpoint.** `ipc_owed_deliver` frees a
record whose destination is not a MESSAGE endpoint (`ipc_owed_deliver`), so an
offer aimed anywhere else would vanish. An `OFFER` borrow naming a
notification endpoint, or an endpoint that is gone, is refused before anything
is created, with `WASMOS_ERR_XFER_BUFFER_OFFER_TARGET`, a new code in the
`xfer_buffer` domain. The record carries `destination_owner` = the grantee's
context at reservation (`ipc_owed_reserve` records it). An offer whose endpoint
has changed owner by delivery time is therefore dropped, not handed to a
stranger.

**The lender's end.** The grantee must hear when the lender ends, although the
lender never sent it a message. The offer path therefore ensures a context
watch on `(lender context, grantee endpoint)`.
- **One per pair.** The existing `ipc_context_watch`
  allocates a record on every call. The offer path uses a deduplicating
  variant, `ipc_context_watch_once`, which scans first and allocates only on a
  miss. Like `ipc_peer_await`, it checks and inserts in one
  `g_endpoint_table_lock` section, and the check covers BOTH sides:
  - the grantee endpoint exists;
  - the lender context still owns at least one endpoint.

  `ipc_endpoints_release_owner` frees every endpoint of a context and takes
  its watches in one pass under that same lock. So a watch is either inserted
  before that pass, which then delivers it, or refused after it because the
  lender owns no endpoint. A lender that opens a channel always owns its
  client doorbell, so the second check never refuses a live client. A refused
  watch refuses the borrow (`WASMOS_NOENT`). The owner check is
  `idtable_count_for_owner(&g_endpoint_table, lender) > 0`, a walk of the
  store under the table lock, the same walk the endpoint quota check already
  makes.
- **Owner and pruning.** The record carries `destination_owner` = the
  grantee's context. `ipc_endpoints_release_owner` already moves a watch to
  delivery when the WATCHED context ends (`ipc_endpoints_release_owner`, the
  `g_context_watches` pass). It also discards
  a watch whose `destination_owner` is the context being released, as it does
  for `g_peer_awaits` in the same function, so a service's end frees every
  watch its clients' offers created. Existing watches carry
  `destination_owner` 0 and are unaffected.

**Sequence, and no new lock edge.** `xfer_buffer_borrow` runs under
`g_xfer_lock` (`xfer_buffer.c:1255-1259`). `docs/LOCK_HIERARCHY.md` has no edge
between that lock and the IPC locks, and the offer adds none: nothing IPC is
called with `g_xfer_lock` held. The borrow host call, the native hook and the
ring-3 syscall all call one kernel function, `xfer_buffer_borrow_offer`, in the
IPC/xfer glue. It runs:

1. `ipc_offer_reserve(grantee_endpoint, lender_context, &offer)`, holding no
   xfer lock. It checks the MESSAGE type and takes the bound (below). Then it
   allocates the owed record and runs `ipc_context_watch_once`. If either
   fails, the bound is given back and the borrow is refused (`WASMOS_NOMEM`
   or `WASMOS_FULL`).
2. `xfer_buffer_borrow(...)` under `g_xfer_lock`, as for any borrow. On
   failure: `ipc_offer_cancel(offer)`, and the borrow's code is returned.
3. With no lock held: `ipc_owed_post(offer, buffer_id, borrow_id,
   lender_context, rights)`.

If the lender unborrows between steps 2 and 3, the offer names a borrow that is
gone. The grantee's `xfer_buffer_lent_borrow` check then fails and it drops
the offer.

**A lender released during the call.** Process release runs
`ipc_endpoints_release_owner` before `xfer_buffer_drop_context`
(`process_release` in `process.c`). If a release can overlap the lender's
borrow call (C6 establishes whether a process on another CPU can be released
while inside a syscall), the interleavings are:
- the borrow fails because the object is gone: the offer is cancelled;
- the borrow succeeds and `drop_context` revokes it later: the service may
  receive the lender's hangup BEFORE the offer, set the channel up, and then
  have its windows revoked.

The service covers the second case in two ways. After setup it re-checks the
offer's borrow (`xfer_buffer_lent_borrow` on `arg1`). And every scan, which
runs on any client's doorbell, drops a channel whose header no longer
attaches (a revoked window reads zeros). A dying lender therefore leaves at
most one channel, alive until the service's next wake. The `LOCK_HIERARCHY.md` edit records exactly this: the offer
reserves and posts outside `g_xfer_lock`; no xfer→IPC edge exists.

**What bounds offers.** No existing quota does.
- **Transfer buffers have no per-context quota.** `xfer_buffer.c` keeps
  objects and borrows in unbounded linked lists (`g_objects`/`g_borrows`,
  `xfer_buffer.c:92-93,130-133`). The only limit is
  `XFER_TRANSFER_MAX_SIZE` (16 MiB) per object (doc 12:487); there is no limit
  on the number of objects or borrows per context.
- **The native per-owner quota is for the other side.**
  `ND_BORROW_PER_OWNER_MAX` (`native_driver.c:305`) limits a native
  BORROWER's mappings, not a lender's borrows.
- **One borrow per (object, borrower) does not bound offers.** That rule
  (`xfer_buffer.c:820-822`) still lets a lender unborrow and borrow again in a
  loop. Each pass would leave an offer queued, so an offer needs a bound of its
  own.

**The bound: an in-flight count per (lender context, grantee endpoint).**
- **Storage.** Each message endpoint keeps a growable `list_t` of `{lender
  context, offers_in_flight}` under its own `ep->lock`. An entry exists only
  while its count is non-zero.
- **Counting.** `ipc_offer_reserve` increments the lender's count, under
  `ep->lock`, only while it is below `IPC_OFFERS_OWED_MAX` (32). Otherwise it
  refuses with `WASMOS_FULL`. The count rises at RESERVATION, before the
  record is posted or on any list. So two CPUs reserving at 31 serialise on
  `ep->lock`, and exactly one passes.
- **Settling.** The count falls when the offer enters the ring (at
  `ipc_owed_deliver` or `ipc_endpoint_dequeue_locked`'s move from the pending
  list), when the offer is cancelled (`ipc_owed_cancel`), and when the record
  is discarded because the endpoint is gone. These are the settle points #137
  adds for reserved replies. The offer uses them with its own counter and its
  own key. #137 counts per destination endpoint, because there the destination
  is the flooding client. An offer's destination is the service, which all
  clients share, so a per-destination count would let one client block every
  other client's opens.
- **Teardown.** `ipc_endpoint_teardown` frees the endpoint's
  `{lender, count}` list together with its pending records. A settle that
  finds no entry, because the endpoint went away, is a no-op.
- **In the ring.** An offer already in the ring has left the count. It
  occupies a queue slot like any message, counted against the service
  endpoint's `IPC_QUEUE_DEPTH`.
- **Totals.** A lender holds at most 32 offer records per grantee endpoint,
  plus one watch record per pair. In total that is bounded by the live
  endpoints it lends to: the bound #137 states for hangups ("bounded by the
  live contacts").
- **Who hits it.** An application opens a channel once per service and
  library. A refusal at 32 unanswered opens to one service is a fault, and the
  open fails with that code. It is never retried.

The missing per-context transfer-buffer quota is a separate gap, filed as its
own issue and not fixed here.

**Other borrow paths.**
- `OFFER` is accepted only by a borrow. The flag checks at
  `native_driver.c:920` (`native_xfer_buffer_borrow`) and `link.cpp:778` admit
  it there.
- The only reborrow path is the WASM host call (`link.cpp:808`). Native and
  ring 3 have no reborrow. A reborrow with `OFFER` is refused with
  `WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS`; a relay that wants to offer must own
  the buffer.
- The core's `valid_flags` stays `READ | WRITE`. The glue strips `OFFER`
  before calling the core.

**The open descriptor**, in a client-owned buffer lent with
`READ | WRITE | OFFER`:

```c
/* abi: 80 bytes. The client fills the request half. The service fills the
 * response half, storing `status` last with a release store. */
typedef struct {
    uint32_t magic;            /* WASMOS_CHAN_OPEN_MAGIC */
    uint16_t version;          /* 1 */
    uint16_t bytes;            /* 80 */
    uint32_t protocol;         /* the service protocol carried */
    uint32_t sq_buffer_id;     /* lent READ|WRITE */
    uint32_t cq_buffer_id;     /* lent READ|WRITE */
    uint32_t result_buffer_id; /* lent WRITE */
    uint32_t sq_bytes;         /* SQ data capacity */
    uint32_t cq_entries;
    uint32_t inline_bytes;     /* inline result space per CQ slot */
    uint32_t max_request;
    uint32_t result_bytes;
    uint32_t client_doorbell;  /* the client's notification endpoint */
    /* response */
    int32_t status;            /* WASMOS_ERR_CHAN_PENDING until answered */
    uint32_t service_doorbell;
    uint32_t limit_sq_bytes;   /* the service's limits, written on BAD_OPEN */
    uint32_t limit_cq_entries;
    uint32_t limit_inline_bytes;
    uint32_t limit_max_request;
    uint32_t limit_result_bytes;
    uint32_t limit_channels;   /* channels per client context the service accepts */
} wasmos_chan_open_t;
```

**Client, in order:**

1. Create its doorbell endpoint (once per process) and grant the service a ring
   (`ipc_notify_grant(doorbell, service_endpoint)`).
2. Acquire the SQ, CQ and result buffers, initialise both rings, and lend all
   three.
3. Register `ipc_peer_await(loop_endpoint, service_endpoint)`, so the service's
   end reaches it as a hangup.
4. Write the descriptor, `status = PENDING`, and lend it with `OFFER`.
5. Wait on its doorbell, under its own deadline if it set one, until `status`
   is no longer `PENDING`.

**Service** (libsys `wasmos_sys_chan_serve`), on a `WASMOS_IPC_BORROW_OFFER`:

1. Copy the whole descriptor into private memory once (`xfer_buffer_read`, or
   one copy out of a mapping). Then check the copy, never the shared bytes:
   magic, version, size and protocol.
2. Check that `arg1`, the offer's borrow, is still the lender's
   (`xfer_buffer_lent_borrow` against `arg2`). Check each named buffer the same
   way, with the required rights. Check `client_doorbell` is owned by the
   lender.
3. Check the sizes against its limits and against each other:
   - `32 + max_request <= sq_bytes` (prefix, header, payload), so every legal
     request fits the SQ and the backlog cannot stall on one that never
     will;
   - the CQ object is at least `64 + cq_entries × (32 + inline_bytes)` bytes,
     computed in 64 bits;
   - the SQ object is at least `64 + sq_bytes`.
4. Map the SQ and CQ, and attach both rings. The service needs no window for
   the result buffer.
5. Grant `client_doorbell` a ring on its own doorbell.
6. Write `service_doorbell`, then `status = 0` into the shared descriptor
   (its only writes to it), and ring the client.

On any failure it writes the `chan` code (and, on `BAD_OPEN`, all its limits,
`limit_result_bytes` and `limit_channels` included), rings, and keeps nothing.

A channel's identity at the service is `(client context, channel)`. The
channel part is the service's own index, which it never sends; a client
context may have several channels, up to `limit_channels`. A hangup for a
context drops all of that context's channels. Per-client state a protocol
keeps (fs-manager's cwd, `fsmgr_client_get(context)`) stays keyed by context.
The open returns no channel id, and `CLOSE` travels in-band.

**After a failed open** the client revokes the service's grant (unless another
channel to that service is open), releases all four buffers, and fails the
open's future with the descriptor's code. An open that the service never
answers ends by the client's deadline, or by hangup if the service ends. A
service that ignores offers is a broken service, not a full queue.

### Closing

Closing takes two steps, so that no range is reused while the service could
still write into it.

1. **The client** writes an SQ record with opcode `WASMOS_CHAN_CLOSE` (token 0,
   no payload; a constant in `wasmos/chan.h`, not an IPC opcode), flushes and
   rings. It fails every outstanding future with `WASMOS_ERR_CHAN_CLOSED` at
   once, but keeps every reservation. Backlogged requests are failed and
   removed (they hold nothing). The CQ always keeps one slot free for
   the acknowledgement: outstanding requests are at most `cq_entries - 1`.
2. **The service**, on reading the close record:
   - drops the channel (bumping its generation, so a later `complete` on it
     writes nothing);
   - writes one completion with token 0 and opcode `WASMOS_CHAN_CLOSE` into
     the reserved slot, publishes it, and rings;
   - then unmaps.

   A WASM or native service writes results synchronously inside `complete`, so
   once the channel is dropped no write to its targets is in progress or can
   start.
3. **The client**, on that acknowledgement, or on the service's hangup:
   - releases the channel's buffers and unborrows the application buffers it
     lent itself;
   - forgets its ranges in buffers the application lent.

   `wasmos_sys_chan_close` returns a future that resolves then. If it is given
   a deadline and the service never answers, the library releases its own
   buffers (the revocation stops further writes there). Ranges in buffers the
   application lent itself stay held until the application unborrows them.

A dead header is a close without the acknowledgement. The service revokes its
grant only when no other channel of that client remains; otherwise it leaves
the grant until the client ends.

### Failure

| Event | Result |
|---|---|
| **The service ends** | The client's `ipc_peer_await` delivers `WASMOS_IPC_HANGUP`. The channel library's hangup hook fails every outstanding and backlogged request on channels to that service with `WASMOS_PEER_GONE` and releases their buffers. |
| **The client ends** | Its borrows are revoked. The service's mappings read zeros (native; WASM after #1084). The offer's context watch delivers `WASMOS_IPC_HANGUP` (`arg0 = IPC_ENDPOINT_NONE`, `arg1` = the client context). The service drops every channel of that context. The kernel drops both directions' grants. |
| **The service detects a violation** | It stops reading the channel, writes nothing more, and unmaps. The client's requests end by deadline, or by its own close. |
| **The client detects a violation** | It fails every outstanding request with `WASMOS_ERR_CHAN_PROTOCOL` and closes. |
| **A buffer a request names is released** | The service's access fails per doc 12, and it completes the request with that error. |

### Deadlines and cancellation

Both are client-side, on the event loop's timer list (§"Event-loop support").

- A submit's `timeout_ms` arms a timer. On expiry the future rejects with
  `WASMOS_TIMEOUT`.
- `wasmos_sys_chan_cancel` rejects the future with `WASMOS_ERR_CHAN_CANCELLED`.
- A backlogged request is simply removed: it reserved nothing.
- For an admitted request, the token, its CQ entry and its result slice stay
  held until the service's completion arrives and is discarded. A service that never
  completes keeps that capacity until the client closes.
- No cancel record goes to the service. One can be added later without
  changing the reservation rule.

## Revoked WASM Windows (#1084)

A channel's service keeps its ring windows' offsets between events. Today a
revoked WASM window is marked invalid (`warp_xfer_window_detach_locked`,
`link.cpp`). Its pages are re-committed as fresh zero linear memory, and
`warp_overlay_map_overlaps` skips invalid entries, so the next window the
process maps can land at the same offset. A service holding the old offset
would then read and write another client's ring.

**Fix.** A revoked window keeps its entry, in a `revoked` state. Its pages stay
committed as zero-filled linear memory, and the overlap check counts the entry.
The range is reserved until the process unmaps the window
(`xfer_buffer_unmap_borrow`), which frees the entry. This matches the native
contract (doc 12, "CPU windows": the service keeps a valid pointer that reads
zeros, never frames handed out again). Doc 12 and doc 06 ("Pinned VA Arena")
state it for WASM too.

The service library unmaps a channel's windows when it drops the channel.
`TODO(#1068)` (the unmap/re-commit race with member growth) is unchanged by
this fix and stays tracked there.

## Event-Loop Support

The channel needs four things of the event loops. Both loops have them, as
does every language mirror (doc 32 §50/§51).

**Doorbell slots.** A doorbell must be taken (read and cleared), then answered
by a callback; it must never be received.
- **WASM loop.**
  - `wasmos_sys_event_loop_add_doorbell(loop, endpoint, cb, user)` adds the
    endpoint to the loop's select set and to a `doorbells[]` array, separate
    from the message rotation.
  - EVERY `poll()` takes every registered doorbell and calls the callback of
    each non-zero one, whether or not the turn also received a message.
    `ipc_select_wait_recv` returns a queued message whenever there is one
    (`abi/hostcalls.yaml`, `ipc_select_wait_recv`). A loop that took doorbells
    only on a wake without a message would therefore never take them under
    steady message traffic. The cost is one `ipc_notification_take` per
    doorbell (at most two) per turn.
  - `on_timeout` runs only when the wait itself returned `WASMOS_TIMEOUT` on
    `poll_timeout_ms`; a doorbell or timer wake never runs it.
- **Native loop.** Its poll never parks. Services park in their own idle hook.
  - The native loop has the same `doorbells[]`, taken on every `poll()`.
  - `wasmos_sys_native_event_loop_park(loop, timeout_ms)` is for idle hooks to
    call. It keeps a select set over the receiver, the extra endpoints and the
    doorbells, rebuilt with `ipc_select_destroy` + `ipc_select_listen` when the
    loop's `endpoint_generation` changes; `add_endpoint` and `add_doorbell`
    bump it. The park waits on that set with the earliest timer as its
    timeout.
  - net-stack's hand-written select set adds its TX doorbell directly.

**Hangup hooks.** `wasmos_sys_event_register` keeps one handler per type, and a
second registration of the type replaces the first (`libsys.h`).
`wasmos_sys_event_loop_add_hangup_hook(loop, hook)` takes a caller-owned record
(callback, user, `next`) on an intrusive list with no size limit;
`wasmos_sys_event_loop_remove_hangup_hook` takes it off. Dispatch runs every
hook on a `WASMOS_IPC_HANGUP`, after the intents and before the app's handler.
The channel library hooks there, and the app's handler is untouched.

**Timer list.** One `poll_timeout_ms`/`on_timeout` per loop cannot serve
request deadlines, the open's deadline and the app at once.
`wasmos_sys_event_loop_add_timer(loop, timer, deadline_ms, cb, user)` takes a
caller-owned record on a deadline-sorted intrusive list, `deadline_ms`
milliseconds from now; `wasmos_sys_event_loop_cancel_timer` unlinks it.
- **Clock.** `sched_ticks`, compared with a wrap-safe signed difference.
- **Park timeout.** The earliest timer, or `poll_timeout_ms` if that is
  sooner.
- **Expiry.** Expired timers run after the wait, before dispatch.
- **`poll_timeout_ms` and `on_timeout`.** `poll_timeout_ms` bounds a park as
  any timer does. `on_timeout` runs only when the park timed out on
  `poll_timeout_ms` itself and the poll delivered no message. A park that ends
  on an earlier timer, a doorbell wake, or any other wake that delivers
  nothing never runs it.

**Pre-park hooks.** `wasmos_sys_event_loop_add_park_hook(loop, hook)` takes a
caller-owned record on an intrusive list;
`wasmos_sys_event_loop_remove_park_hook` takes it off. The loop runs every hook
immediately before it parks, and at the start of a native `park` that is to
wait. The park's bound is taken after the hooks ran, so a timer a hook arms
bounds that park, and one already due means no park; the native park also
builds its select set after them, so an endpoint or doorbell a hook adds is
watched by that park. A hook may remove itself, never another hook. The channel library
registers one per channel, to flush unflushed submissions on the client side
and unpublished completions on the service side (§"Batched submission").

All four exist in both loops and in every language mirror.

**#1085 (growable limits) is not needed by this change.** A process has one
client doorbell for all its channels, and one service doorbell if it serves
any. A loop needs at most two doorbell slots and two select-set entries. The
doorbells share the select set's 8 entries (`IPC_SELECT_EPS_MAX`) with the
receiver and the extra endpoints, so both fit only while a loop has at most
five extra endpoints. With six, a second doorbell does not fit; with seven,
none does. The WASM loop refuses it at once: `add_doorbell` returns
`ipc_select_add`'s refusal. The native loop accepts it, and the refusal shows
at the next `park`: that park destroys its old set before `ipc_select_listen`
refuses the larger one, so it and every later park fail (#1115).
`doorbells[]` is a fixed array of 2 until #1085 makes the loop's arrays
growable. Channel requests use the channel's own token table, which is growable
per channel, not the loop's 16 intents.

## Futures and the Library

- **Client:**
  - `wasmos_sys_chan_open(loop, chan, service_endpoint, protocol, params,
    timeout_ms)` returns a future.
  - `wasmos_sys_chan_submit(chan, future, opcode, payload, length,
    result_max, timeout_ms)` returns a future. The library picks the target
    from `result_max`: inline up to `inline_bytes`, otherwise a slice of the
    channel's result buffer. The completion resolves the future with a record
    holding the result: the inline bytes, copied out of the slot before the
    slot is released, or the slice. It also carries `result_length`. A
    negative status rejects it.
  - `wasmos_sys_chan_submit_to(chan, future, opcode, payload, length,
    const wasmos_sys_chan_target_t* target, timeout_ms)` returns a future. The
    result goes to a range of an attached application buffer; the target's
    capacity is the declared `result_max`. If that capacity is at most
    `inline_bytes`, the library sends the request as `INLINE` and copies the
    inline result into the range itself on completion, because the service
    refuses `ATTACHED` at or below `inline_bytes`.
  - `wasmos_sys_chan_attach_buffer(chan, buffer_id, size)` and
    `wasmos_sys_chan_detach_buffer(chan, buffer_id)` register and unregister
    application buffers (§"Result targets"). Detach returns a future.
  - `wasmos_sys_chan_release_result(chan, op)` returns the slice once the
    caller has read it.
  - `wasmos_sys_chan_cancel` and `wasmos_sys_chan_close`.
  - `wasmos_sys_chan_submit(..., flags)`, `wasmos_sys_chan_submit_batch`,
    `wasmos_sys_chan_flush`: see §"Batched submission".
- **Service, loop-less core.** This is what fs-manager uses: it runs its own
  select loop (`g_main_select`, `fs_manager.c:3285-3349`), not
  `wasmos_sys_event_loop`.
  - `wasmos_sys_chan_service_init(svc, limits, handler, user)` creates the
    doorbell. The caller adds `svc->doorbell` to its own select set.
  - `wasmos_sys_chan_service_on_message(svc, msg)` takes the caller's
    `WASMOS_IPC_BORROW_OFFER` and `WASMOS_IPC_HANGUP` messages. It returns
    whether it consumed the message; a hangup is never consumed, so the
    caller's own hangup handling still runs.
  - `wasmos_sys_chan_service_poll(svc)`, called once per loop turn, after
    receiving: it takes the doorbell, scans, and flushes completions.
- **Service, loop form.** `wasmos_sys_chan_serve(loop, limits, handler)`
  wraps the core: it uses a doorbell slot, a handler for the offer type, a
  hangup hook and a pre-park hook.
- **Completion.**
  - The handler gets each validated request as a service-side request handle,
    `wasmos_sys_chan_req_t*`. It holds the channel's `{index, generation}`, the
    token, opcode, result target, buffer id, offset and `result_max`, all
    copied from the validated record.
  - `wasmos_sys_chan_complete(svc, req, status, result, length)` writes the
    result per the handle's target and the CQ slot, echoing the handle's
    opcode and token, then frees the handle. It may be called later, from a
    continuation. Nothing is looked up by token, so a client that reuses a
    token while it is in flight confuses only its own futures. The service
    keeps no state that depends on tokens being unique.
  - Handles come from a service-wide growable pool, so a handle outlives its
    channel's drop until its request ends. Each channel counts its handles in
    flight, at most `cq_entries`; a client with more in flight has broken the
    CQ rule, and its channel fails. A handle is freed only by `complete`, so a
    service calls `complete` on every path that ends a request, failure paths
    included.
  - On a dropped channel (a stale generation) `complete` writes nothing,
    frees the handle, and returns `WASMOS_ERR_CHAN_CLOSED`.
- **Code sharing.** One C source holds the codec, the validation, the
  token/reservation/slice accounting and the ring handling. It is compiled into
  both `src/libsys/wasm` and `src/libsys/native`, and reaches the kernel
  through a small ops table: borrow, map, write result, notify, take. The
  event-loop integration is separate per runtime, because the two loops differ
  (§"Event-loop support"). The WASM and native libsys are kept in sync in the
  same change set (AGENTS.md). Rust, Zig and Go bind the C records, and
  AssemblyScript ports them.
- **Plain IPC stays** for one-off requests, replies to plain requests,
  subscriptions and events.

### Mapping cost

- **WASM service:** two windows per channel (SQ, CQ), in the window arena
  (doc 06, "Pinned VA Arena"): page-granular linear-memory address space above
  the formal size, inside the 2 GiB linear-memory cap. A ring of capacity C
  needs `64 + C` bytes, so a 2 KiB ring takes one page. The result buffer
  takes no window. After #1084 a revoked window holds its range until the
  library unmaps it at drop, so a dead client's pages return at the next
  scan.
- **Native service:** one mapping per borrow (`xfer_buffer_map_borrowed`, native
  ABI 19), plus one for the result buffer.
  A native service's mappings are capped at `ND_BORROW_PER_OWNER_MAX` (64,
  `native_driver.c:305`), which bounds the VA window index. At three mappings
  per channel (SQ, CQ, result buffer) that is about 21 channels, fewer with
  other borrows; attached application buffers add one each.
  No native service serves channels yet (fs-manager is WASM), so the cap does
  not bind yet. Making the native mapping window growable is filed as its own
  issue, which must be fixed before a native service serves channels.
- **Client:** it maps its SQ and CQ (`xfer_buffer_map`, in its arena when WASM).
  It reads results through a map of the result buffer, or with
  `xfer_buffer_read`.

## The Process Manager

The process manager runs in the kernel and serves no channel. Its clients send
it few requests each (lookups, subscriptions, spawns), which is the one-off
case. Its replies are reserved since #137, the prerequisite fix, so a full
client queue no longer drops one. A request *to* it can still meet a full queue
(`WASMOS_FULL`), and that stays a plain-IPC matter outside this design.

## Errors

A new `chan` domain in `abi/errors.yaml` (the next free id, 50 at the time of
writing). Shared conditions keep their transport codes: `WASMOS_PEER_GONE`,
`WASMOS_TIMEOUT`, `WASMOS_NOMEM`, and the `XFER_BUFFER` codes for a bad buffer.

| Code | Meaning |
|---|---|
| `PENDING` | the open descriptor's status before the service answers; never returned by a call |
| `BAD_OPEN` | the descriptor is short, of an unknown version, or names sizes over the service's limits (written into the descriptor) |
| `BAD_RING` | a ring does not attach, or its capacity is not the size the descriptor states |
| `NOT_LENT` | a buffer or doorbell the descriptor names is not the lender's, or is lent without the rights required |
| `WRONG_PROTOCOL` | the service does not serve the protocol named |
| `BAD_REQUEST` | the service's completion status for an SQ record that failed validation but could still be answered |
| `PROTOCOL` | the peer broke the channel protocol: an index out of range, a record that cannot be answered, an unknown or duplicate token, a mismatched opcode, a result length over its slice; the channel is failed |
| `CLOSED` | the request was outstanding when its channel closed |
| `CANCELLED` | the client cancelled the request |
| `NO_CAPACITY` | a submit whose payload exceeds `max_request`, whose `result_max` exceeds `inline_bytes` on a channel with no result buffer and no attached target, or exceeds `result_bytes` (or the fixed chunk), or whose target range lies outside the attached buffer's extent; a merely busy channel is a wait, not this |
| `CLOSED` (service) | `wasmos_sys_chan_complete` on a channel the service has already dropped; nothing was written |
| `RESULT_TOO_LARGE` | the service's completion status for a result larger than the request's declared `result_max`; nothing was written |
| `NOT_ATTACHED` | a submit names an application buffer not attached to the channel, or a range overlapping one an outstanding request holds |

One code is added outside the `chan` domain: `WASMOS_ERR_XFER_BUFFER_OFFER_TARGET`
(`xfer_buffer` domain). An `OFFER` borrow whose grantee is not a live MESSAGE
endpoint gets it.

## Socket TX Doorbells and #1062

The client's TX doorbell to net-stack is a ring of net-stack's TX doorbell
endpoint (doc 09, "Use: net-stack TX doorbells"), not a message a full queue
refuses.
- `wasmos_net_tcp_t.tx_doorbell` holds the endpoint the open or accept reply
  names; `NET_IPC_TX_NOTIFY` is retired and the client keeps no owed
  doorbell.
- The TX-space wait (doc 22; `space_wanted`/`space_answered`) is unchanged.
  Its precondition, that net-stack hears of every byte, now always holds.
- net-stack's wakeups to the client stay messages. Dropping one at a full
  client queue is safe, because a full queue already wakes its owner.

| `#1062` site | Resolved |
|---|---|
| `wasmos_tls_net__wait` (`tls_net.h`) | by the notify grant |
| `wasmos_net_tcp_send` (`net.h`) | by the notify grant |
| `park()` (`examples/c/libtls_client`) | by the notify grant |
| `load_trust()`: the PM lookup, then `KEYRING_IPC_CA_ROOTS_REQ` | not by this change. The keyring request moves when the keyring serves a channel (a later migration); the PM lookup stays plain IPC. `TODO(#1062)` stays at this site until then. |

## First User: fs-manager

libc's file calls are the first channel client and fs-manager the first
service. This is the traffic the design exists for:
- today libc resends on `WASMOS_FULL` (`WASMOS_SYS_FS_SEND_RETRY_LIMIT`), and so
  does `cli_file_resend_full`;
- fs-manager retries refused replies (`reply_to_client`), and can still lose
  one.

**How libc uses it:**
- **Decided:** the whole libsys fs operation layer (`wasmos_sys_wasm_fs_*`)
  moves to the channel in this change. Every fs client moves with it: libc,
  cli_file, keyring, logger, trust, and the Rust, Go, Zig and AssemblyScript
  libc ports, which speak FS IPC directly. The resend and retry-on-FULL/BUSY
  code (`WASMOS_SYS_FS_SEND_RETRY_LIMIT`, `cli_file_resend_full`, the ports'
  own resends) is deleted outright, not kept as a second path.
- libc opens its fs channel at the process's first file call, with libc's
  own params.
- The fs protocol's request descriptors become SQ payloads, under the same
  `FS_IPC_*` opcodes.
- **Inline:** stat results, readdir entries and small reads (up to
  `inline_bytes`, 256 by default), with no slice.
- **Larger, non-attached results:** variable slices of the result buffer,
  which libc keeps small.
- **Large reads** go to an application buffer: libc's own stdio buffer, or the
  read's destination buffer, attached once. fs-manager copies them there from
  its staging buffer (§"How fs-manager serves it"). Zero-copy from the
  backend comes with the fs-manager → backend channel follow-up.
- **Write data** travels in the payload up to `max_request`, and in a named
  buffer beyond that. fs-manager stages both.
- **BUSY is gone.** A channel client never receives a capacity `FS_BUSY` (§"Backends and `FS_BUSY`", §"Taking requests"), so
  the BUSY resend in every language port goes with the FULL resend.
- **Batching.** libc does not batch explicitly in this change; every call
  submits and waits. Calls issued from several coroutines in one loop turn
  still share a flush if they pass `NO_RING`. Vectored I/O
  (`readv`/`writev`) and readdir prefetch are the first explicit batch users,
  filed as follow-ups.

**Completion encoding for the fs protocol.** Each fs request's completion
carries in `reply[0..3]` exactly what its IPC response carries in
`arg0..arg3` today (`abi/opcodes.yaml`, the `FS_IPC_*` docs), and
`result_length` gives the bytes placed in the result target.

| Opcode | `reply[]` | Result target |
|---|---|---|
| OPEN | `[0]` fd | none |
| READ (fd) | `[0]` bytes read | inline, slice or attached range |
| WRITE (fd) | `[0]` bytes written | none |
| SEEK | `[0]` new position | none |
| CLOSE | none | none |
| STAT | `[0]` size, `[1]` mode (type bits included) | none |
| READDIR | `[1]` bytes, `[2]` entries, `[3]` next cursor (0 when complete) | inline, slice or attached range |
| path read (READ_PATH) | `[0]` bytes | inline, slice or attached range |
| CHDIR | `[1]` resolved path length | inline, slice or attached range (the resolved path) |
| READLINK | `[0]` target length | inline, slice or attached range (the target) |
| every other `FS_IPC_*` | its response words, unchanged | per its own response |

`status` is the response's packed code (0 on success), as `FS_IPC_ERROR`
carries it today. C12 adds this table to the `FS_IPC_*` docs in
`abi/opcodes.yaml`, so the IPC response and the channel completion are one
contract.

**How fs-manager serves it:**
- **The loop-less core.** fs-manager adds the doorbell to `g_main_select`. Its
  dispatch passes offers and hangups to `wasmos_sys_chan_service_on_message`.
  Each turn calls `wasmos_sys_chan_service_poll` after `fsmgr_reply_drain`
  and `fsmgr_request_drain`, immediately before the park
  (`fs_manager.c:3340`). Completions made by those drains are therefore
  published, and the clients rung, before fs-manager sleeps.
- **Why not convert its loop.** Converting fs-manager's loop to
  `wasmos_sys_event_loop` was rejected: it would rewrite its deadline,
  release-retry and sysfs polling (`fs_manager.c:3285-3349`) in the same PR,
  for no channel benefit.

**Data paths: every channel transfer goes through a staging buffer, and the
backends are unchanged.**
- **Today, plain IPC:** the backend reaches the CLIENT's buffer through a
  reborrow of the client's grant, always from offset 0:
  - fd READ and WRITE through the FORWARD path (`fs_manager.c:3195-3232`,
    `type_uses_client_buffer`);
  - READDIR and path reads through the pending steps (`wasmos_driver_abi.h`,
    `FS_IPC_READDIR_REQ`'s backend leg).

  That cannot reach a CQ slot, a slice at an offset, an attached range at an
  offset, or a WRITE payload carried in the SQ. One-borrow-per-object also
  stops two concurrent reborrows of one buffer to the same backend.
- **Channel requests:** fs-manager uses its own staging buffers, lent to the
  backend READ | WRITE. The backend receives a staging buffer id and borrow id
  in exactly the argument words that carry the client's reborrow today. The
  backends accept a buffer fs-manager owns: READDIR's `lent_by` check passes
  for fs-manager's own borrow.
  - *READ, READDIR, path read:* the backend fills staging. fs-manager copies
    `min(reported length, count)` bytes into the target: the CQ slot (inline),
    or a slice or attached range with `xfer_buffer_write`, from a window it
    keeps over each staging buffer.
  - *WRITE:* fs-manager copies the payload into staging before forwarding. The
    payload comes from the SQ record (up to `max_request`), or from a client
    buffer the request names, read with `xfer_buffer_read` after the
    `xfer_buffer_lent_borrow` check against the channel's client context.
- **No oversized read.** fs-manager sends the backend `count = min(result_max,
  staging size)`, never the client's raw count. The backend therefore never
  reads, or advances the fd offset, past what the target can take, and a
  short count is an ordinary short read. A backend that reports more than
  `count` is a backend fault: the request completes with
  `WASMOS_ERR_CHAN_RESULT_TOO_LARGE`, and nothing past `count` is copied.
  READDIR is already bounded by its `out_cap`.
- **Cost.** Today WFS and FAT DMA straight into the client's buffer through
  the reborrow. With staging, each channel read or write on `/wasmos` and
  `/boot` is DMA into staging plus a CPU copy of up to 2 MiB, by a WASM
  service, through `xfer_buffer_write`. Small and inline results lose little.
  Large sequential reads pay a full extra pass over their data.
  The fs-manager → backend channel follow-up (filed in C1) restores zero copy:
  the backend writes the request's target itself.
- **Why staging rather than an offset in the backend contract:** an offset
  needs a backend request descriptor, because `FS_IPC_READ_REQ` already uses
  all four argument words (fd, cap, buffer, borrow). That changes all five
  backends (`fs_fat.c`, `fs_wfs.c`, `fs_init.c`, `fs_tmpfs.zig`,
  `fs_sysfs.zig`), and it still meets one-borrow-per-object. The zero-copy path
  belongs to the "fs-manager → backend channels" follow-up.

**fs-manager's heap.** fs-manager has its own bump heap from `__heap_base`
that never frees (`fs_manager.c:95-127`). libc's `malloc` also starts at
`__heap_base` (`stdlib.c:58-68`), and `list_t` allocates through `malloc`
(`container_alloc_libc.c`). Growable tables inside fs-manager would therefore
collide with the bump heap. The first step of the fs-manager work (C12a)
moves every bump allocation to `malloc`/`free` and deletes the bump heap.

**Reply sinks.** Every answer fs-manager produces goes to a reply sink, not to
`(source endpoint, request_id)`:

```c
typedef struct {
    uint8_t kind;           /* FSMGR_SINK_IPC or FSMGR_SINK_CHAN */
    uint8_t orphaned;       /* the client ended; deliver nothing */
    uint32_t context;       /* the client's context, for both kinds */
    uint32_t endpoint;      /* IPC: the requester's endpoint */
    uint32_t request_id;    /* IPC: echoed */
    wasmos_sys_chan_req_ref_t req; /* CHAN: {index, generation} of the request handle */
} fsmgr_reply_sink_t;
```

- **Every answer goes through the sink.** `reply_to_client`, `send_fs_error`,
  `pending_abort` and every relay step take a sink. That includes the errors
  sent before any pending record exists (`fs_manager.c:783`, `:1505`,
  `:2281`). For a channel sink the answer is
  `wasmos_sys_chan_complete(svc, req, …)` with the reply words, for an IPC
  sink the existing send.
- **"Client ended" is the sink's state.** It is never inferred from an
  endpoint below 0. `fsmgr_relay_done`'s `client < 0` test (`fs_manager.c:2716`)
  becomes `sink.orphaned`, so a channel OPEN's fd is not closed again.
- **Exactly one end per record.** A pending record ends exactly once, at its
  final answer or its abort, and that is the only place the request handle is
  freed (`complete`). Nothing else completes a record.
- **Orphaning.** The existing `fsmgr_pending_orphan_client(endpoint)` covers IPC
  clients. A new `fsmgr_pending_orphan_context(context)` runs on a context-watch
  hangup (`arg0 = IPC_ENDPOINT_NONE`, `arg1` = the context). It only MARKS
  every record whose sink names that context: `orphaned = 1`. When the
  backend's answer later arrives, the record ends normally. Its `complete` finds
  the channel dropped (a generation mismatch) and writes nothing.
- **Handles are references.** A request handle is referenced as `{index,
  generation}` in the library's pool, never as a pointer. A stale reference,
  one whose slot was freed and reused, fails the generation check in
  `complete`, which returns `WASMOS_ERR_CHAN_CLOSED` and touches nothing. A
  late or duplicate answer can therefore never complete another client's
  request.

**Backends and `FS_BUSY`.** Backends refuse with `FS_BUSY` themselves, and
after C14 no client retries. Each cause is either capacity, which must wait
rather than fail, or a real condition, which is a final error:

| Backend site | Cause | Kind | Resolution |
|---|---|---|---|
| FAT `fat_op_alloc` (`fs_fat.c:1009-1012`, `FAT_MAX_INFLIGHT` 8) | op pool full | capacity | FAT queues requests past its pool, FIFO, and starts them as ops free |
| WFS `wasmos_async_start` failures (`wfs_alloc.c:95,273,404,566`, `wfs_read.c:141`, `wfs_write.c`, `wfs_truncate.c`, `wfs_mount.c`, `wfs_ops.c:41`) | no coroutine slot | capacity | WFS queues the request until a slot frees |
| WFS journal (`wfs_journal.c:216`) | a transaction is already open | capacity (serialization) | WFS queues behind the open transaction |
| sysfs `SNAPSHOT_LIMIT` (`fs_sysfs.zig:85`, `:693`) | snapshots in use by readers | real: frees only when other clients close | final error `WASMOS_ERR_SYSFS_SNAPSHOT_LIMIT` (new); never retried |
| sysfs second stream READ (`fs_sysfs.zig:876`) | two READs on one stream | cannot occur: fs-manager serializes per fd | none |
| FAT `fat_dir.c:1298,1319`, tmpfs `fs_tmpfs.zig:719,732` | rename of an open file | real (POSIX `EBUSY`) | final `WASMOS_ERR_FS_BUSY`, documented as final |

- **No retry anywhere.** After this change `FS_BUSY` means "the object is in
  use" and is final. No client and no fs-manager path retries it.
- **Backend queues are bounded** by fs-manager's dispatch bound per backend
  (`FSMGR_BACKEND_INFLIGHT`, a pacing parameter, 32 by default). The queue
  holds at most that many requests minus the backend's own capacity.
- **Why queue in the backend.** Per-backend capacity reported in
  `FSMGR_IPC_BACKEND_INFO` cannot express it: WFS's limit depends on the
  operation (one journal transaction, but parallel reads).

**Taking requests: per-client queues, no head-of-line blocking.**
- **Drain everything.** On every scan fs-manager takes EVERY pending SQ record
  of every channel and copies it into that client's queue inside fs-manager.
  The SQ head never stalls a channel, and the client's two backlog queues keep
  their meaning. The queue is bounded by the client's outstanding requests
  (at most `cq_entries - 1`) times the record size: at most
  `limit_cq_entries × (28 + limit_max_request)` per channel.
- **Dispatch, round-robin across clients.** A queued request is dispatched to
  its backend when all of these hold:
  - its fd has nothing in flight (per-fd order);
  - the client is below `FSMGR_CLIENT_INFLIGHT` (a pacing parameter, 8);
  - the backend is below `FSMGR_BACKEND_INFLIGHT`;
  - staging can be had within the client's charge and the global bound.

  A pending record and staging are allocated at DISPATCH, never while queued.
  Queued requests hold only their copied record.
- **CLOSE bypasses the fd FIFO.** It is dispatched at once, even with a READ
  on its fd in flight, as today: sysfs's `endStream` fails a blocked stream
  read. Requests still queued for that fd fail with `WASMOS_ERR_FS_BAD_FD`.
- **Streams do not starve their own writer.** A sysfs stream READ may block
  without deadline, so it does not count against `FSMGR_CLIENT_INFLIGHT` or
  the client's staging charge. Its staging is capped at 64 KiB (a stream
  answers short reads). It is bounded by the client's open stream fds, one
  READ each, given per-fd order. The client's feeding write is therefore
  always dispatchable.
- **Plain IPC is never paced.** The pending table is growable, and an IPC
  request always gets a record. Pacing applies only to taking channel
  requests, so channel clients keeping the bounds full can never make the
  process manager's module reads (`process_manager_spawn.c:1542`, `:1596`)
  fail with `FS_BUSY`. `FSMGR_PENDING_CAP` and its BUSY answer are deleted.

**The staging pool.**
- **Size.** Each buffer is `min(result_max or the payload, 2 MiB)`, rounded to
  pages; stream reads take at most 64 KiB. 2 MiB is the backends' own
  transfer clamp (`xfer_buffer.c:36`, `fs_wfs.c:499`, `fs_tmpfs.zig:502`,
  `fs_init.c:547`). A larger request is served as a short read or write.
- **Global bound.** All non-stream staging together stays below
  `FSMGR_STAGING_MAX_BYTES` (a pacing parameter, 32 MiB). It counts pinned
  backing and fs-manager's windows over it. A dispatch that would exceed it
  waits in its client queue.
- **Keyed per backend.** A staging buffer is lent to exactly one backend and
  only ever carries that backend's traffic. Stale bytes in it are that
  backend's own earlier output.
- **Reuse and shrink.** An idle buffer of the same backend, at least the
  needed size, is reused. Idle buffers beyond `FSMGR_STAGING_IDLE_BYTES` per
  backend are released, largest first. The pool is a growable `list_t`.
- **Backend end.** Every staging buffer lent to an ended backend is released,
  and its in-flight requests fail through the fail-backend path.
- **Per-client charge that survives the client slot.** The charge
  (`FSMGR_CLIENT_STAGING_BYTES`, 4 MiB) lives in a charge record keyed by
  context, separate from the client slot. `fsmgr_release_client` may free the
  slot while records are in flight; the charge record is freed only when its
  in-flight count reaches 0.

**Order on one descriptor.** The channel promises no order. The fs protocol
serializes fd-relative operations (READ, WRITE, SEEK) per `(client, fd)` at
dispatch, as above. CLOSE goes first and fails the fd's queued requests.
This keeps POSIX offset semantics and sysfs's one-READ-per-stream rule;
everything else runs concurrently and completes in any order.

**Every end path.** A request ends on exactly one of these, and each ends it
once through its sink:
- the backend's answer;
- `pending_abort`;
- fail-backend;
- a mount or unmount step deadline;
- a CLOSE that fails queued fd requests;
- a channel drop, which fails the client's still-QUEUED requests (they hold
  only their copy);
- for IPC clients, the existing paths.

Orphaned records still end on the backend's answer, writing nothing.

## Memory Ordering (SMP)

- **Records and entries.** A producer copies the bytes in, then publishes its
  index with a release store, then rings. A consumer loads the peer's index
  with an acquire load before copying bytes out. This holds on x86_64 (TSO) and
  aarch64 (STLR/LDAR). The consumer's `read` release store, against the
  producer's acquire load, keeps a producer from overwriting unread bytes.
- **Batches.** Every record of a batch (or flush), and every completion of a
  scan, is written before the single release store of the index, and that
  store precedes the single ring. A consumer that acquires the index sees
  every record up to it.
- **CQ `read` before SQ `write`.** `flush` publishes the CQ `read` before the
  SQ `write`. The service acquires SQ `write` before it loads CQ `read`, and
  reloads CQ `read` before declaring the CQ full (§"Nothing is refused").
- **Results.** The service's `xfer_buffer_write`, or its stores through its
  mapping, precede the CQ entry's index release in program order, so a client
  that acquires the index sees the result bytes.
- **Doorbells.** See doc 09, "Notify Grants", "Memory ordering".
- **SQ space wait.** See doc 22 and `ringbuf.h`, "waiting for room".
- **Open descriptor.** The service stores `status` last with a release store,
  and the client loads it with an acquire load.
- **WASM guests.** Guest atomics are sequentially consistent, and fences are
  deleted at link time (doc 06). Channels use loads and stores only, with no
  read-modify-write.

## Design Decisions

- **Rings in client memory, not a kernel completion object.**
  - Rejected: a kernel CQ with kernel operation records, tokens, deadline
    sweeps and a completion endpoint type. That puts per-request state for
    user↔user traffic in the kernel.
  - The ring transport already carries sockets.
- **Results in a lent result buffer, not in the completion ring.**
  - CQ slots have a fixed size (`32 + inline_bytes`), so outstanding requests
    equal `cq_entries` whatever the result sizes.
  - Small results ride inline, so they cost no slice and no second write.
    The inline/out-of-line switch is made at submit from the declared
    maximum, because result space must be reserved before the request goes
    out.
  - The service writes results with the frame-pinning copy, with no window.
  - Rejected: a buffer per request. That costs a borrow, and a syscall pair,
    per request, and runs into the one-borrow-per-object rule (doc 12).
  - Mechanism in the library, policy in the application: the library lends,
    holds and checks every range. The application picks buffer size, fixed or
    variable slices, and whether a request writes into an application buffer it
    attached once (no copy through the shared buffer).
- **Open by borrow offer, not by request message.**
  - Rejected: an open request with bounded timer backoff on `WASMOS_FULL`. It is
    a retry around a primitive's error (AGENTS.md), and it fails for good after
    the last try.
  - Rejected: a public doorbell. A bit cannot say who rang, and the service
    has no way to find the client's descriptor.
  - The offer reuses the owed-message path that hangups already use, so it is
    never refused, and it brings the lender's context watch with it.
- **One doorbell bit per endpoint, scan on wake, grants per context.**
  - Rejected: per-grant badges with a ready list. They only skip the scan.
  - Rejected: an endpoint per channel, which does not fit a select set.
- **Batching: a `NO_RING` flag plus flush, with the array form as a wrapper.**
  - The flag lets independent submitters share one ring without first
    building an array.
  - Admission per request, in FIFO order, means a batch never holds space it
    cannot use.
  - The pre-park flush makes a forgotten flush harmless.
- **Two backlog queues, one per resource class.**
  - A single FIFO deadlocks dependent requests across resource kinds.
  - Per-class FIFO keeps fairness within a class, and lets requests that need
    no result space pass.
- **Reply words in every completion.** The fs protocol (and any protocol)
  keeps its IPC response words, so a READDIR cursor or a STAT mode survives
  whatever the result target.
- **fs-manager staging first, the backend contract later.**
  - It costs DMA plus a copy of up to 2 MiB per read or write on WFS and FAT,
    where today the DMA lands in the client's buffer.
  - It keeps all five backends and their ABI unchanged, and avoids
    one-borrow-per-object contention.
  - Zero copy comes with the fs-manager → backend channels.
- **fs order per descriptor, nothing else.** Serializing fd operations keeps
  POSIX offsets and sysfs streams correct without imposing order on the
  channel.
- **A service-side request handle, not token lookup.** The service's state
  never depends on a client's tokens.
- **A loop-less service core.** Services with their own loop (fs-manager)
  integrate by adding one endpoint and calling one poll; the event-loop form is
  a wrapper over that core.
- **Shadow indices, and copy-then-validate.** The peer can write every byte of
  the shared buffer, its own index included. Only private state and private
  copies are trusted.
- **No cancel record.** Cancellation is local, and the reservations are held
  until the completion arrives.

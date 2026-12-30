# Completion Channels

> **Documentation status: implemented.** Changes 1 to 4 below are
> implemented. The file keeps the path `docs/architecture/33-completion-ports.md`,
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
>    every fs backend serving fs-manager over channels, fs-manager reaching
>    every backend over channels (§"The backend link"), and the process
>    manager's fs requests as owed messages (§"The Process Manager")
>    (PR 3a), then fs-manager serving channels and the libsys, libc and
>    language-port file layers moving to them (PR 3b): implemented;
> 4. the services and utilities that sent fs-manager requests directly moving
>    to channels (#1204, #1216), then fs-manager refusing `FS_IPC_*` over
>    plain IPC from every process but the process manager, with the backend
>    link's ipc channel retired (§"Plain IPC"): implemented.
>
> **Prerequisites, merged:** #137 (the in-kernel process manager reserves each
> reply as an owed message, so a full client queue cannot drop it) and WASM
> atomic read-modify-write (#329).

## Purpose and Scope

A message endpoint holds `IPC_QUEUE_DEPTH` (32) messages, and a send to a full
one is refused with `WASMOS_FULL`. A refused request has no event for room, so
the sender yields and retries (#1062). A refused reply is lost unless the server
keeps it and tries again: fs-manager sends a reply once, and retries a bounded
number of times with yields between tries only to the process manager (#1233,
§"Deadlock freedom on the channel path"); the process manager reserves its
replies (#137).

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

**A failed request carries no result**: a negative `status` comes with
`result_length = 0`, unless the protocol names a status that carries one. The
fs backend protocol names exactly one, `WASMOS_ERR_FS_SYMLINK_REDIRECT`
(§"The backend protocol"). The client library checks `result_length` against
`result_max` whatever the status.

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
     `wasmos_sys_chan_attach_buffer(chan, buffer_id, size, rights)`, which
     lends it to the service's endpoint with `rights` (`BUFFER_BORROW_WRITE`
     for a result target, `BUFFER_BORROW_READ` for request input such as
     write data, or both), unless it is already lent, and records its extent;
   - a buffer the caller holds only as a BORROWER (a relay forwarding its own
     client's buffer, §"First User: fs-manager") is registered with
     `wasmos_sys_chan_attach_lent(chan, buffer_id, lender, upstream_borrow,
     rights)`,
     which REBORROWS that grant to the service (rights ⊆ the upstream
     borrow's) instead of borrowing;
   - it unregisters with `wasmos_sys_chan_detach_buffer(chan, buffer_id)`,
     which returns a future. The future resolves once no outstanding request
     still holds a range of the buffer. The loop-less core detaches with
     `wasmos_sys_chan_detach_now(chan, buffer_id)`, which drops the caller's
     reference at once and, when it was the last and no range is held, undoes
     the borrow or reborrow before it returns; it returns the unborrow's
     status.

   **Each submission holds one reference, and the library owns it.** A submit
   with an `ATTACHED` target takes one reference on that attachment, and the
   library drops it when the request ends, before it reports the end
   (§"Deadlines and cancellation"): the caller never attaches or detaches per
   request. A target names its attachment in one of two ways:
   - `upstream_borrow == 0`: an attachment the caller made with
     `attach_buffer` or `attach_lent` and holds a reference of its own on
     (libc's stdio buffer, attached once);
   - `upstream_borrow != 0`: a buffer the caller holds as a borrower, which
     the submit itself attaches with `attach_lent` semantics (reborrowing on
     the first reference). A relay such as fs-manager forwards its client's
     buffer this way and makes no attach or detach call at all; the
     submission's reference is the only one, so the reborrow is undone when
     the last forwarded request ends.

   **Attachments belong to the service, not to one channel.** The kernel holds
   one borrow per (object, borrower context) (doc 12), so a second channel to
   the same service endpoint cannot lend the same buffer again. Every channel a
   client has open to one service endpoint therefore shares that service's
   attachments. An attach of a buffer already attached there adds a reference
   (its rights must be a subset of the attachment's); each detach removes one,
   and the borrow or reborrow is undone with the last reference, once no range
   is held. A reborrow carries exactly the rights of the request that made
   it, never the rest of its upstream borrow's. The same rule leaves no room
   for a second reborrow while one is held, so a target needing a right the
   held reborrow lacks -- a relay forwarding a WRITE out of its client's
   buffer while a READ into it is outstanding, or the reverse, or meeting a
   record kept after a refused unborrow -- is refused
   `WASMOS_ERR_CHAN_RIGHTS_BUSY` and is admitted once that reborrow is undone.
   The kernel has no way to widen a held borrow within its upstream grant
   (#1177). A reborrowed attachment is keyed by its UPSTREAM borrow, not by
   `buffer_id`: a relay holding grants of one object from two lenders
   (impossible today under one borrow per object, but not assumed) keeps them
   apart, and a client that released and re-lent a buffer under the same id is
   a new upstream borrow, never a stale attachment. An unborrow the kernel
   refuses with `WASMOS_ERR_XFER_BUFFER_DMA_MAPPED` (a downstream DMA window
   still mapped below the grant, `xfer_buffer.c:864-884`) leaves the
   attachment recorded with no references: the next attach of that upstream
   borrow reuses it, and the library tries the unborrow again on every later
   poll while such attachments remain (`wasmos_sys_chan_client_poll`, which
   the loop form runs on every ring of the client's doorbell and every expiry
   of its deadline timer), because a channel that never closes (fs-manager's
   backend channels) would otherwise never retry. The service's end forgets
   every attachment lent to it, since its borrows end with it; a detach
   waiting for such a retry then completes with `WASMOS_PEER_GONE`. An attachment whose upstream
   borrow has ended (the client released its buffer, which revoked the
   reborrow by cascade) is forgotten when its retry finds it gone. A service
   ends its own downstream reborrows of a request's target before it completes
   the request, so that refusal is the exception, and while it lasts the
   relay's client may get its buffer back with the relay's grant still beneath
   it (doc 09, "Buffer-Borrow Mechanism"): a disk transfer still landing in
   the range, which the client's release ends by the same cascade.

   A submit then passes `wasmos_sys_chan_target_t {buffer_id, upstream_borrow,
   offset, capacity, rights, lender}` in place of a result capacity. Large
   results, such as file reads, land directly in the application's memory,
   with no copy through the shared result buffer.

   **The rights say which way the range goes.** A target whose rights include
   `BUFFER_BORROW_WRITE` is a RESULT target, as above. A target with
   `BUFFER_BORROW_READ` alone is an INPUT target: request input the service
   reads, such as a WRITE's data beyond the SQ record (§"Request payloads").
   The library lends an input range to the service whatever its size (never
   the inline copy), sends the request with no result (`INLINE`,
   `result_max = 0`), and holds the range like an `ATTACHED` one: a cancel or
   deadline reports the end only once the service can no longer read it. The
   service finds the buffer in the payload and checks it itself
   (`xfer_buffer_lent_by` READ against the channel's client), as a plain-IPC
   service does.

**Client-side validation (the library).**
- **Submit.** The library refuses:
  - a target buffer that is not attached (`upstream_borrow` 0):
    `WASMOS_ERR_CHAN_NOT_ATTACHED`;
  - a range that overlaps a range an outstanding request holds in the same
    attachment, whichever channel to that service submitted it:
    `WASMOS_ERR_CHAN_NOT_ATTACHED`;
  - a range not inside the attached extent (64-bit arithmetic, no overflow):
    `WASMOS_ERR_CHAN_NO_CAPACITY`;
  - an `upstream_borrow` that is not the grant through which `lender` lent
    the caller `buffer_id` with the target's rights (the kernel's
    `xfer_buffer_lent_borrow`, asked when the attachment record is made):
    `WASMOS_ERR_CHAN_NOT_LENT`. A borrow id alone can name another lender's
    object, so a relay never forwards a (buffer, borrow) pair a client
    named without this confirmation, and nothing is reborrowed or copied
    for a refused one. The record keeps the lender it was confirmed for and
    serves no request naming another: a borrow has one lender;
  - an `upstream_borrow` target needing a right the held reborrow of that
    grant lacks: `WASMOS_ERR_CHAN_RIGHTS_BUSY` (submit it again once the
    reborrow is undone), told apart from `WASMOS_ERR_CHAN_NOT_LENT`, which
    means the lender never lent the right;
  - an `upstream_borrow` target whose reborrow fails: the reborrow's code.
  A `submit_to` downgraded to `INLINE` (capacity at most `inline_bytes`)
  takes no attachment reference and, with `upstream_borrow != 0`, makes no
  reborrow: the library copies the inline result into the range itself.

  Held ranges live in a per-buffer interval list, growable.
- **Completion.** It checks `result_length <= result_max`, which is the
  capacity of that request's range, and that `status` is 0 or negative. A
  larger length, a positive status, an unknown token or a mismatched opcode
  is `WASMOS_ERR_CHAN_PROTOCOL` and fails the channel.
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
   confused deputy). fs-manager makes the same check for a buffer a
   plain-IPC request names.
   - The WASM host call is keyed by lender context (`abi/hostcalls.yaml`,
     `xfer_buffer_lent_borrow`).
   - The native hook is keyed by lender ENDPOINT (`wasmos_native_driver.h:348`,
     `native_driver.c:1373-1387`). Native ABI 21 (20 is the notify grants')
     therefore appends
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

   A service that produces a large result piecewise, or has a device place
   it, writes it into the target itself instead of passing it to `complete`:
   - `wasmos_sys_chan_result_write(svc, ref, at, src, n)` writes `n` bytes at
     offset `at` of the request's result: into the library's private inline
     scratch for an `INLINE` request (copied into the CQ slot at
     `complete`), or with `xfer_buffer_write` at `result_offset + at` for a
     `SLICE` or `ATTACHED` one. It refuses anything past `result_max`;
   - `wasmos_sys_chan_result_target(svc, ref, &t)` reports the target as
     `{kind, buffer_id, borrow_id, offset, capacity}`. `borrow_id` is the
     service's own borrow of the buffer, found by the step-1 check, so a
     filesystem backend can reborrow it to its block server and have the disk
     DMA straight into the range (doc 12, "Disk read straight into the app's
     buffer"). `INLINE` has no buffer;
   - `complete` then reports the bytes written and passes no result.

   A relay's reborrow passes the step-1 check like the relay's own buffer: the
   kernel records the relay as the reborrow's lender (`xfer_buffer.c`,
   `attach_borrow` from `xfer_buffer_reborrow_locked`), so a buffer fs-manager
   reborrows to a backend is "lent by the channel's client" at the backend.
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
  from backend completions) holds a reference to the request handle,
  `wasmos_sys_chan_req_ref_t {index, generation}`, never a pointer. Dropping a
  channel bumps its generation, and freeing a handle bumps the handle's, so a
  stale reference resolves to nothing.
- **A forwarded request.** A relay may have handed a request's target to a
  third party (fs-manager reborrows it to a backend, which writes it
  asynchronously). The close acknowledgement therefore waits for the
  channel's last outstanding handle (§"Closing"), so no forwarded write into a
  range can still start once the client releases it.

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
- **Where.** It ships with `BUFFER_BORROW_OFFER` (change 3): the host call (`abi/hostcalls.yaml`,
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
  - On a wake the service takes its doorbell, then drains pending SQ records
    across all its channels, as far as its pacing allows. The scan is
    round-robin: one record from each channel per pass, passes repeated until
    a pass takes nothing. So no channel's queue, however deep, delays another
    channel's head by more than one record per pass.
  - **The scan cursor persists.** The service keeps its position in the
    channel rotation across scans: a scan starts at the channel after the last
    one that had a record taken, whatever ended the previous scan (a pass that
    took nothing, or a DEFER that stopped taking). A service that admits one
    record per resume therefore alternates between its channels instead of
    serving the first one's queue to the end.
  - **Pacing is per record.** The handler may answer a record
    `WASMOS_SYS_CHAN_DEFER`: the service cannot take it yet. The library then
    leaves that record in the SQ (its private `read` shadow is not advanced),
    discards its private copy and the handle, and stops taking from that
    channel for the rest of the scan. The next scan copies and validates the
    record afresh, so nothing decided from the discarded copy survives. A
    service that defers rings its own doorbell when it has room again
    (`wasmos_sys_chan_service_resume`), as §"Nothing is refused" describes.
  - **The scan is not re-entrant.** A doorbell that arrives while a handler
    runs, also from a nested poll inside the handler, only records that a
    rescan is owed; the scan in progress performs it before it returns.
    `wasmos_sys_chan_service_scan(svc)` scans without taking the doorbell, for
    a loop whose doorbell slot already took it.
  - **A channel dropped during a scan.** A hangup or a close delivered by a
    nested poll inside a handler drops its channel at once (`on_drop` runs);
    the scan in progress skips a dropped channel and never touches its
    mappings again, and a `complete` for one of its handles returns CLOSED.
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

1. Create its doorbell endpoint (once per client core; the loop form has one
   core per event loop, §"Futures and the Library") and grant the service a
   ring (`ipc_notify_grant(doorbell, service_endpoint)`).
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
context may have several channels, up to `limit_channels`. A channel counts
toward it while the service holds its windows: a closed channel whose
acknowledgement waits for a handle (§"Closing") still counts. A hangup for a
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
     writes nothing) and calls the service's `on_drop` callback;
   - once the channel has no request handle outstanding, writes one completion
     with token 0 and opcode `WASMOS_CHAN_CLOSE` into the reserved slot,
     publishes it, and rings;
   - then unmaps, and calls the service's `on_unmap` callback.

   A service writes results only inside `complete` or
   `wasmos_sys_chan_result_write`, both of which refuse a dropped channel. A
   relay that forwarded a request's target (fs-manager to a backend) cannot
   stop the third party's write, so the acknowledgement waits until the
   relay has completed every handle of the channel, each `complete` on the
   dropped channel writing nothing and counting down. When the acknowledgement
   is written, no write to the channel's targets is in progress or can start.
   A forwarded request that never ends (a blocked stream read) delays the
   acknowledgement; the client's close deadline then applies, as below.
3. **The client**, on that acknowledgement, or on the service's hangup:
   - releases the channel's buffers and unborrows the application buffers it
     lent itself;
   - forgets its ranges in buffers the application lent.

   `wasmos_sys_chan_close` returns a future that resolves then. If it is given
   a deadline and the service never answers, the close settles with
   `WASMOS_TIMEOUT` first and the library releases its own buffers (the
   revocation stops further writes there). Requests with an `ATTACHED`
   target are not reported ended by that deadline: their ranges may still be
   written, so they end at the service's hangup (or a late acknowledgement),
   and the `wasmos_sys_chan_t` record must stay live until then. Ranges in
   buffers the application lent itself stay held until the application
   unborrows them.

A dead header is a close without the acknowledgement. The service revokes its
grant only when no other channel of that client remains; otherwise it leaves
the grant until the client ends.

A channel that is dropped for any reason (the close record, a dead header, a
violation, the client's hangup) reaches the service through
`on_drop(svc, chan, context, user)`, called once per channel, after the drop
and before any later `complete` returns `CLOSED`. A service with work queued
on a channel's behalf (fs-manager's backend submissions still waiting in a
backend channel's backlog) cancels it there. The windows of a channel dropped
by anything but the close record are unmapped at the drop; a closed channel's
stay mapped until its acknowledgement. Either way the library reports the
unmap once through `on_unmap(svc, chan, context, user)`, for every channel
`on_open` accepted (an open that fails after `on_open` accepted is reported
dropped and unmapped too). Resources a service sizes by the windows
(fs-manager's window budget) are given back there, not at `on_drop`.

### Failure

| Event | Result |
|---|---|
| **The service ends** | The client's `ipc_peer_await` delivers `WASMOS_IPC_HANGUP`. The channel library's hangup hook first delivers the completions the service published before it ended (they are in the client's own CQ, so the hangup may overtake their doorbell), then fails every request still outstanding or backlogged on channels to that service with `WASMOS_PEER_GONE` and releases their buffers. |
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
- **An attached range is released before the request's end is reported.**
  Whatever ends a request (completion, deadline, cancel, close, hangup), its
  future settles, or its callback runs, only once the service can no longer
  write the range it named in an attached buffer: at its completion, at the
  close acknowledgement, or at the service's hangup. A cancelled or expired
  request with an `ATTACHED` target therefore settles at the first of those,
  not at the cancel; one with an `INLINE` or `SLICE` target, whose result goes
  to library-owned memory, settles at once. A relay that answers its own
  client from the callback thus never hands back a range the service below
  may still write. A close that passes its deadline does not change this
  (§"Closing"): its own callback runs with `WASMOS_TIMEOUT`, and the
  `ATTACHED` requests still end at the service's hangup.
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
watched by that park. A hook may remove itself, never another hook. The
channel library's loop form registers one per client and one per service, to
flush unflushed submissions on the client side and unpublished completions on
the service side (§"Batched submission"). A hook settles no future and takes
no doorbell: a hook that settled a future would still let the loop park with
that future's waiter ready, and a hook that took a raised doorbell would leave
the park nothing to end it. A doorbell raised before the park ends the park at
once, and its slot's callback runs after it.

The channel library's loop form re-arms its deadline timer after each of its
own calls (the future-form open, submit, submit-to and close, and
`*_open_loop_cb`), at each expiry and when it rebinds, so those deadlines
bound every park whether or not a hook ran. A core callback-form submission
on a loop-form channel (`wasmos_sys_chan_submit_cb`,
`wasmos_sys_chan_submit_to_cb`) does not re-arm it: its `timeout_ms` expires
only at the next poll something else causes, so a caller relying on it bounds
the park itself. `TODO(#1210)`: the core's callback submissions re-arm the
loop's deadline timer. WFS runs its owed scan from its serving loop between polls, not
from a hook (§"How each backend serves").

All four exist in both loops and in every language mirror.

**#1085 (growable limits) is not needed by this change.** A loop has one
client doorbell for all the channels opened on it, and one service doorbell if
it serves any. A loop needs at most two doorbell slots and two select-set
entries. The
doorbells share the select set's 8 entries (`IPC_SELECT_EPS_MAX`) with the
receiver and the extra endpoints, so both fit only while a loop has at most
five extra endpoints. With six, a second doorbell does not fit; with seven,
none does. Both loops refuse it at once: the WASM loop's `add_doorbell`
returns `ipc_select_add`'s refusal, and the native loop's returns `WASMOS_FULL`
once the receiver, the added endpoints and the doorbells fill the eight
entries its `park` set holds (#1159).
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
  - `wasmos_sys_chan_attach_buffer(chan, buffer_id, size, rights)`,
    `wasmos_sys_chan_attach_lent(chan, buffer_id, lender, upstream_borrow, rights)` and
    `wasmos_sys_chan_detach_buffer(chan, buffer_id)` register and unregister
    application buffers, counted per service (§"Result targets"). Detach
    returns a future; the loop-less forms are `wasmos_sys_chan_detach_cb`
    (a callback once no range is held) and `wasmos_sys_chan_detach_now`.
  - **One client per event loop.** Each event loop that opens a channel has
    a loop-form client of its own, created by its first open: its doorbell
    in a slot of that loop, a hangup hook on that loop (the core's hangup
    endpoint is the loop's receiver endpoint), a pre-park hook and a
    deadline timer of that loop. A channel belongs to the loop it was opened
    on, and only that loop's client settles its futures: another loop's
    park, hangup or deadline never touches them. A process whose
    synchronous file calls (libc's private loop, doc 14 "libc File Calls",
    which libc and the language ports' synchronous calls share) and whose
    own loop both use files therefore holds two fs channels, two of the
    `limit_channels` fs-manager accepts per context. A client lives as long
    as its process: a select set has no removal, so its doorbell stays in
    its loop's set.
  - **A client's binding is the loop's own tables.** Every loop-form call
    first checks that its loop's doorbell slots still hold the client's
    doorbell. Initialising a loop (`wasmos_sys_event_loop_init`) clears its
    doorbell slots, timers and hooks, whether it re-initialises a loop in
    place or initialises a new loop at the address of one that ended; the
    next loop-form call puts the client's doorbell, hooks and deadline timer
    back. A loop initialised over the same receiver endpoint keeps its client
    and channels. Over another receiver it is a new loop: its first open
    creates a new client, and the old client's channels, which belonged to
    the loop that ended, never settle again. A channel is never used after
    its loop's memory is freed.
  - The loop form's futures settle into caller-owned records (a wait record
    for open, close and detach, a call record for a submission), which stay
    live until the future settles. The native loop's functions are
    `wasmos_sys_native_chan_*` (`libsys_native.h`), with the same shapes.
  - `wasmos_sys_chan_release_result(chan, op)` returns the slice once the
    caller has read it.
  - `wasmos_sys_chan_cancel` and `wasmos_sys_chan_close`.
  - `wasmos_sys_chan_submit(..., flags)`, `wasmos_sys_chan_submit_batch`,
    `wasmos_sys_chan_flush`: see §"Batched submission".
- **Client, loop-less core.** A client with its own select loop (fs-manager,
  as the client of every fs backend) uses the same calls with a completion
  callback in place of a future (`wasmos_sys_chan_submit_cb(chan, cb, user,
  ...)`, `wasmos_sys_chan_submit_to_cb`), and drives the library itself:
  - `wasmos_sys_chan_client_init(cl, hangup_endpoint)` creates the client
    doorbell, which the caller adds to its own select set; `hangup_endpoint`
    is a message endpoint the caller owns and receives on, where the
    service's end arrives as a `WASMOS_IPC_HANGUP` (the native form is
    `wasmos_sys_native_chan_client_init`);
  - `wasmos_sys_chan_client_on_message(cl, msg)` takes the caller's
    `WASMOS_IPC_HANGUP` messages (never consumed);
  - `wasmos_sys_chan_client_poll(cl)`, once per turn and before the park,
    takes the doorbell, consumes completions, runs their callbacks, admits
    backlogged submissions and flushes.

  Each callback runs exactly once per submission: with the completion, or
  with `CLOSED`, `PEER_GONE`, `CANCELLED` or `WASMOS_TIMEOUT` (its deadline
  passed) when the request ends without one. A request whose callback has run never runs it again, whatever arrives
  later. The callback runs after the request's attached range is released
  (§"Deadlines and cancellation"), and after the attachment reference the
  submit took is dropped (§"Result targets": the library owns it), so a last
  reference has already been unborrowed when it runs, or recorded for retry
  if the kernel refused that unborrow with `DMA_MAPPED`.
  `wasmos_sys_chan_cancel` on a loop-less submission is the only way
  its owner ends it early; the owner never frees the callback's `user` before
  the callback has run.
- **Service, loop-less core.** This is what fs-manager uses: it runs its own
  select loop (`g_main_select`, `fs_manager.c:3285-3349`), not
  `wasmos_sys_event_loop`. FAT and fs-init, whose loops are hand-written, use
  it too.
  - `wasmos_sys_chan_service_init(svc, limits, ops, user)` creates the
    doorbell. The caller adds `svc->doorbell` to its own select set. `ops`
    holds the service's callbacks:
    - `on_open(svc, chan, context, user)`: may refuse a channel that passed
      the library's checks, with a status written into the descriptor
      (fs-manager refuses an open over its window budget with
      `WASMOS_NOMEM`), or answer `WASMOS_SYS_CHAN_DEFER`: the library keeps
      the offer unanswered (its private descriptor copy, nothing mapped) and
      calls `on_open` again after `wasmos_sys_chan_service_resume`. A deferred
      offer is dropped by its lender's hangup, and its client's open deadline
      bounds the wait. The kernel's per-(lender, endpoint) offer count ends
      when the offer is received, so the library keeps at most
      `limits.max_deferred_offers` (default 4) deferred offers per lender
      context and answers the next `WASMOS_NOMEM`;
    - `on_request(svc, req, user)`: one validated request; returns 0 (taken)
      or `WASMOS_SYS_CHAN_DEFER` (§"Batched submission", "Pacing is per
      record");
    - `on_drop(svc, chan, context, user)` and
      `on_unmap(svc, chan, context, user)`: §"Closing".
  - `wasmos_sys_chan_service_on_message(svc, msg)` takes the caller's
    `WASMOS_IPC_BORROW_OFFER` and `WASMOS_IPC_HANGUP` messages. It returns 1
    for an offer (consumed) and 0 for a hangup, which is never consumed, so
    the caller's own hangup handling still runs.
  - `wasmos_sys_chan_service_poll(svc)`, called once per loop turn, after
    receiving: it takes the doorbell, scans, and flushes completions.
    `wasmos_sys_chan_service_scan(svc)` is the same without the take.
  - `wasmos_sys_chan_service_resume(svc)` rings the service's own doorbell
    after a deferral, once it has room again.
- **Service, loop form.** `wasmos_sys_chan_serve(loop, svc, limits, ops)`
  (native: `wasmos_sys_native_chan_serve`) wraps the core: it uses a doorbell
  slot, a handler for the offer type, a hangup hook and a pre-park hook. A
  process serves one channel service through it: the offer handler is per
  loop.
- **Completion.**
  - `on_request` gets each validated request as a read-only view,
    `const wasmos_sys_chan_req_t*`, valid for the call: the token, opcode,
    result target, buffer id, borrow id, offset and `result_max`, all copied
    from the validated record, the payload (a pointer into the library's
    private copy), the channel's client context, and `req->ref`, the
    handle's `{index, generation}` reference. A service that answers later
    keeps the reference (and copies whatever payload it still needs), never
    the view.
  - `wasmos_sys_chan_complete(svc, ref, status, reply, result, length)` takes
    the reference, the four reply words and the result. It writes the result
    per the handle's target (or, when `result` is NULL, reports `length`;
    for a `SLICE` or `ATTACHED` target it reports the larger of `length` and
    the bytes `wasmos_sys_chan_result_write` already placed),
    then the CQ slot, echoing the handle's opcode and token, then frees the
    handle. It may be called later, from a continuation. Nothing is looked up
    by token, so a client that reuses a token while it is in flight confuses
    only its own futures. The service keeps no state that depends on tokens
    being unique.
  - Handles come from a service-wide growable pool, so a handle outlives its
    channel's drop until its request ends. Each channel counts its handles in
    flight, at most `cq_entries`; a client with more in flight has broken the
    CQ rule, and its channel fails. A handle is freed only by `complete`, so a
    service calls `complete` on every path that ends a request, failure paths
    included.
  - On a dropped channel (a stale channel generation) `complete` writes
    nothing, frees the handle, and returns `WASMOS_ERR_CHAN_CLOSED`. On a
    stale handle reference (a handle already completed, whose slot may hold
    another request) it touches nothing and returns `WASMOS_ERR_CHAN_CLOSED`.
  - `wasmos_sys_chan_req_live(svc, ref)` answers whether the handle's channel
    is still open, for a service deciding whether to start work it would
    otherwise forward.
- **Code sharing.** One C source holds the codec, the validation, the
  token/reservation/slice accounting and the ring handling. It is compiled into
  both `src/libsys/wasm` and `src/libsys/native`, and reaches the kernel
  through a small ops table: borrow, map, write result, notify, take. The
  event-loop integration is separate per runtime, because the two loops differ
  (§"Event-loop support"). The WASM and native libsys are kept in sync in the
  same change set (AGENTS.md). Rust, Zig and Go bind the C records.
  AssemblyScript, whose `asc` links no C, ports the records and the
  loop-form client (`src/libc/assemblyscript/chan.ts`): one client per AS
  `EventLoop` with its doorbell slot, hangup hook, flush-only pre-park hook
  and deadline timer; open, inline and slice submissions, owned attached
  buffers (result and input targets), deadlines, close and hangup. The
  words that publish its rings (the read, write and space-wanted indices and
  a ring's magic) are read and written with atomic loads and stores, and the
  records and slots they publish with plain accesses ordered by them, so
  every AS module is compiled with the threads feature (§"Memory Ordering
  (SMP)").
  Fixed chunks, lent attachments, the futures form and cancel are not
  ported; no AS client uses them.
- **Zig services serve through the C library.** A WASM Zig guest already
  compiles the runtime's C sources into its module (the WASM coroutine
  runtime, the event loop, the name watch, the sysfs owner, `ipc_future_wasm.c`
  and `service_runtime_wasm.c`, all named by
  `scripts/buildgen/libsys_sources.py`'s `wasm_runtime()` and built with the
  `WASMOS_COROUTINES_RUNTIME_WASM` define its `BUILD.py` passes) and reaches them
  through `extern fn` declarations; `ringbuf_shim.c` /
  `ringbuf.zig` are the same pattern for the ring. The channel library is
  linked the same way: `chan.c` and its WASM glue are listed as sources, and
  `src/libc/zig/chan.zig` declares the service and client calls. There is no
  Zig port, so the validation that guards against a hostile peer exists
  once. tmpfs and sysfs use the loop form on their libsys event loop.
  - **`chan.c` allocates.** It calls `malloc`, `free`, `realloc` and
    `calloc`, which a Zig guest has only if something defines them:
    `libui_shim.c` does for the guests that link it (player). tmpfs, sysfs
    and midi link a shared C shim, `src/libc/zig/c_alloc_shim.c`, compiled
    like `libui_shim.c` and serving those four calls from the module's Zig
    heap (`std.heap.wasm_allocator`, which sysfs already uses) through two
    exported Zig functions in `driver.zig`, which every such module imports,
    so the exports are emitted. It is C rather than Zig so that its
    definitions are module objects, which the linker takes before any
    archive: tmpfs and sysfs link no `-lc`; midi links `-lc`, where a call
    into `stdlib.c` would pull libc's `malloc` too (`scripts/sdk/wasmos-zig`
    warns of exactly this) and the duplicate fails the link rather than
    passing silently. Native Zig services (font_service) have
    `heap_native.c`.
  - **In-tree modules, not libc.wlp consumers.** `wasmos-zig` refuses
    `chan.c`, `chan_wasm.c` and `chan_loop_wasm.c` in a module whose link
    set loads `libc.wlp`,
    which carries the service runtime and the channel library itself. Every
    Zig module this design touches (tmpfs, sysfs, player, midi) compiles the
    runtime sources itself and loads no `libc.wlp`, so none is affected; an
    SDK module that loads `libc.wlp` takes the channel library from it.
- **Native clients and the native kernel ops.** The native kernel ops cannot
  reborrow and cannot copy into an owned buffer by id (both answer
  `WASMOS_UNSUPPORTED`). A native client therefore submits no
  `upstream_borrow` target and no `submit_to` that the library would
  downgrade to `INLINE` (a capacity at most `inline_bytes`); it uses
  `submit_cb` (inline or slice) or an attached range above `inline_bytes`.
  The native clients of this design (font_service, net_stack) need nothing
  more; native services relay nothing. The gap is tracked as its own issue.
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
  - **Windows count against `max_memory`.** A placement raises the formal
    size over the window, and WARP refuses to commit past the module's
    declared maximum (`warp_linmem_place_phys`, `link.cpp`). A WASM service
    therefore declares `max_memory` above its `initial_memory` by at least
    its channel limit times the per-channel window cost,
    `page_round(64 + sq_bytes) + page_round(64 + cq_entries × (32 +
    inline_bytes))`, plus 64 KiB, because the formal size rises to the
    64 KiB page holding the highest window's end (`link.cpp:2523-2526`), plus
    heap for its own growth. A module whose `initial_memory` equals its
    `max_memory` (FAT, WFS and fs-init today) can place no window at all.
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
  - **Client windows count against `max_memory` too.** The library maps each
    channel's SQ, CQ, result buffer and open descriptor (`cw_acquire`), and
    a WASM client's windows raise its formal size as a service's do. Every
    WASM module therefore links with a maximum above its manifest's
    `[link] max_memory` by a fixed channel allowance,
    `WASMOS_SDK_CHAN_MEMORY_ALLOWANCE` (`scripts/sdk/BUILD.py`), which the
    SDK drivers add on top of the declared value (docs/toolchain.md,
    "Linear memory"): two fs channels at libc's params (one for libc's
    private loop, one for the application's loop), 40 KiB each, rounded up
    to whole 64 KiB pages, plus the 64 KiB page the formal size rises to:
    192 KiB. The declared `max_memory` states only the module's own need. A
    client that opens further channels, or larger ones, declares their
    windows itself. The fs layer's large I/O buffers are attached, never
    mapped, and cost no window.

## The Process Manager

The process manager runs in the kernel and serves no channel. Its clients send
it few requests each (lookups, subscriptions, spawns), which is the one-off
case. Its replies are reserved since #137, the prerequisite fix, so a full
client queue no longer drops one. A request *to* it can still meet a full queue
(`WASMOS_FULL`), and that stays a plain-IPC matter outside this design.

**The process manager as fs-manager's client.** It reads every package it
spawns through fs-manager ([Process Model and IPC](09-process-and-ipc.md),
"Deferred Path Reads") and stays on plain IPC, because a kernel-resident
client cannot run the libsys channel library. Its path is made unrefusable
end to end:

- **Its requests are owed messages.** `ipc_kernel_send_owed(msg)`, a
  kernel-only call, allocates an `ipc_owed_t` for the message and delivers it
  as a hangup is delivered: into the ring, the slot past `IPC_QUEUE_DEPTH`
  included, or onto the endpoint's pending list. It is refused only when the
  record cannot be allocated (`WASMOS_NOMEM`) or the destination is not a live
  message endpoint (`IPC_ERR_NOENT`, `IPC_ERR_UNSUPPORTED` for a notification
  endpoint, `IPC_ERR_INVALID` for none), never for a full queue. Every request
  the kernel sends fs-manager uses it but one: the path jobs' STAT, OPEN, READ
  and CLOSE, the orphan table's CLOSEs, and kernel init's
  `FSMGR_IPC_MOUNT_WAIT`. `FSMGR_IPC_CLONE_CWD` is a plain send (below). The records are bounded by the kernel's own
  outstanding requests, which the next point bounds per endpoint.
- **Its reply endpoints (almost) never fill.** The process manager keeps at
  most `IPC_QUEUE_DEPTH` requests outstanding per reply endpoint
  (`fs_reply_endpoint`, `fs_ctrl_endpoint`; `pm_fs_send_gate.h`). A path job
  whose next step finds its endpoint at that bound waits in a FIFO of the
  process manager's own and is sent when an answer frees a place; its step
  deadline covers that wait and starts again when the step is sent. The
  orphan table's CLOSEs go from `fs_reply_endpoint` and hold places there
  too: one is sent only when a place is free and no job waits, and otherwise
  stays unsent until a later pass, so it never passes a waiting job. The other messages that endpoint
  receives are owed (hangups), and an owed message takes a ring slot when
  one is free, the slot past `IPC_QUEUE_DEPTH` included (`ipc_owed_deliver`
  stops at `IPC_QUEUE_SLOTS`), while fs-manager's answer is a plain send,
  refused once the ring holds `IPC_QUEUE_DEPTH` messages (`ipc_send_from`).
  So with a hangup already queued the 32nd answer can find the ring full
  for the moment before the process manager drains it. That answer then
  goes through `reply_to_client`'s bounded retry (8192 yields, #1087), which
  the process manager's next drain ends. If that retry gives up (the
  process manager parked meanwhile in another receive, such as
  `pm_request_broker_spawn_plan`'s, #1152), the answer is lost and its
  place stays taken until fs-manager ends.
- **Strangers' messages answer nothing, but take ring slots (#1151).** Any
  context can send to the process manager's endpoints, and request ids are
  sequential, so the reply and control drains act only on fs-manager's
  messages: a message whose source is not the gate's peer endpoint
  (fs-manager's), other than a kernel hangup, is dropped and frees no place
  (`pm_fs_send_gate_from_peer`). Until the drain takes them, though, a
  stranger's messages fill the ring like any others: a guest that floods
  `fs_reply_endpoint` while the process manager is parked elsewhere makes
  fs-manager's retry give up as above, and every lost answer keeps its
  place. That case, and the hangup case above, are open (#1151, #1087).
- **The gate frees by request id.** A place is freed when an answer from
  fs-manager whose request id matches an outstanding request on that
  endpoint arrives, never per message received: hangups, unmatched (late,
  already-released) messages and other senders' messages free nothing.
- **CLONE_CWD is sent at once or not at all.** The process manager sends
  `FSMGR_IPC_CLONE_CWD_REQ` before it unparks the child
  (`pm_inherit_child_cwd`, `process_manager_spawn.c:1226-1263`), and the
  child's own first request must not overtake it. It is therefore a plain
  send, made only when `fs_ctrl_endpoint` has a free place: when the gate is
  at its bound or the send is refused, it is dropped and the child starts at
  the root, as today when that send fails. It is never queued in the gate's
  FIFO or on an owed list, from which it could arrive after the child ran.
- **A place is freed only by its answer, and every answer comes in bounded
  time.** A path job fails at its step deadline (`PM_FS_REPLY_TIMEOUT_MS`,
  15 s) as today, but the place its request holds stays taken until
  fs-manager answers it, late answers included
  (`process_manager_spawn.c:1649-1665` drains them): freeing it at the
  deadline would let more requests be outstanding than the endpoint holds.
  The answer is bounded because fs-manager puts a deadline on every request
  of the process manager's (user decision D-i):
  - **The deadline.** `FSMGR_PM_REQUEST_TIMEOUT_MS` equals the process
    manager's `PM_FS_REPLY_TIMEOUT_MS` (15 s) and is counted from the turn
    fs-manager takes the request, which is at or after the process manager
    sent it. It covers every backend step of the request, waits in a control
    channel's backlog included, and enters fs-manager's next-deadline
    computation, so its park never outlasts the earliest one. Being equal,
    it changes no outcome: a step that answers within 15 s succeeds as
    today, and a later one fails the job at the process manager's own 15 s
    deadline as today. What it adds is the answer that frees the place, at
    most 15 s plus fs-manager's queueing after the job failed. It is below
    `WASMOS_BLOCK_HOLD_MS` (30 s), so a FAT or WFS waiting out its disk
    driver's restart answers no process-manager request in time, as today;
    a driver restart that reads its own `.wap` from that disk fails and is
    retried by its supervisor as today.
  - **Order at the deadline.** fs-manager first answers the process manager
    `WASMOS_TIMEOUT` and marks the record answered, THEN calls
    `wasmos_sys_chan_cancel` on the submission. The library runs the
    `CANCELLED` callback inside that call for a backlogged request and for
    an admitted `INLINE` or `SLICE` one (only an `ATTACHED` target defers
    it, §"Deadlines and cancellation"), so the record must already be
    answered when the callback runs. Exactly one answer reaches the process
    manager either way.
  - **An answered record's callback changes no client state.** The
    process manager's descriptor table at fs-manager may have changed since
    the deadline (a timed-out CLOSE's slot reused by a new OPEN), so the
    callback of an answered record frees its handle and record and does
    nothing else, with one exception: a late OPEN completion's backend fd is
    discard-closed. It never closes, opens or rewrites a process-manager
    descriptor slot (`fsmgr_relay_done`'s fd bookkeeping runs only for an
    unanswered record; `pending_on_done` ends an answered one before it).
  - **The answer comes before the range is free.** This is the one exception
    to "a relay answers its client only after the range is released"
    (§"Reply sinks"): a READ with a buffer target is answered at the
    deadline although the backend may still write the range until its late
    completion, its channel's close acknowledgement or its hangup. Its record
    stays live, marked answered, until the submission's callback ends it,
    and writes nothing more to the process manager.
  - **The process manager retires the buffer**, as it already does: a path
    job's buffer serves only that job, and a failed answer frees the job
    with its buffer (`pm_path_job_free`, `process_manager_spawn.c:1320-1326`).
    The owner's release revokes fs-manager's grant and the backend's
    reborrow by cascade; a disk transfer still mapped keeps its frames until
    it ends (doc 12). Nothing new is needed for it.
  - **A timed-out OPEN** whose backend completes later has its new fd
    discard-closed by fs-manager (§"Reply sinks", "An OPEN no one will hear
    of").
  - **A timed-out CLOSE** frees the process manager's descriptor slot at
    fs-manager at the deadline, so its slots (`FSMGR_CLIENT_FD_CAP`) cannot
    run out on a hung backend. If the CLOSE had reached the backend, the
    backend's descriptor closes when it completes the CLOSE late (the
    callback changes nothing else), or when the backend ends. If the CLOSE
    was still in the control channel's backlog, the cancel removes it before
    the backend ever sees it, so fs-manager puts a discard CLOSE of that
    backend fd on the backend's induced-CLOSE queue (§"The backend link");
    otherwise the descriptor would stay open for as long as the backend
    lives.
  - **What a hung backend wedges.** Only its own control channel: its
    cancelled submissions keep their CQ slots until it completes them, so
    after 63 of them later requests to it wait in the control backlog and
    time out there. Requests to every other backend, and the process
    manager's places, are unaffected.
- **Every place is freed when fs-manager ends** (its endpoint changes or its
  hangup arrives): no answer can come then.
- **fs-manager never paces it.** Its requests are plain IPC from endpoints its
  process context owns, recognised by that owner (§"The backend link"),
  served at once, given a pending record from a reserve and forwarded on the
  backend's control channel, which carries only its requests, fs-manager's own
  and a bounded number of induced CLOSEs.

## Errors

A `chan` domain in `abi/errors.yaml`, id 54. Shared conditions keep their transport codes: `WASMOS_PEER_GONE`,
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
| `RIGHTS_BUSY` | a target in a lent buffer needs a right the held reborrow of that buffer lacks; admitted once the reborrow is undone |

Codes added or changed outside the `chan` domain:

| Code | Meaning |
|---|---|
| `WASMOS_ERR_XFER_BUFFER_OFFER_TARGET` (new) | an `OFFER` borrow whose grantee is not a live MESSAGE endpoint |
| `WASMOS_ERR_FS_SYMLINK_REDIRECT` (new) | backend → fs-manager only: the walk met a symbolic link; the reply words say how much of the path it consumed and the target is the result (§"The backend protocol") |
| `WASMOS_ERR_FS_INTERNAL` (new) | a backend invariant failed: a task record could not be started, or a journal transaction was already open when one began. Not a capacity condition and never retried |
| `WASMOS_ERR_SYSFS_SNAPSHOT_LIMIT` (new) | the opener already holds as many open snapshots of rendered sysfs leaves as sysfs keeps for one context; final, like `EMFILE` |
| `WASMOS_ERR_FS_CLIENT_INFLIGHT` (deprecated) | returned by nothing; the slot stays (#1062). It was fs-manager's cap on the plain-IPC fs requests of one sender other than the process manager, retired with those requests |
| `WASMOS_ERR_FS_NOT_AUTHORIZED` (widened) | also: an `FS_IPC_*` request sent to fs-manager as plain IPC by any process but the process manager (§"Plain IPC"); final |
| `WASMOS_ERR_FS_MOUNT_PENDING` (new) | a MOUNT was refused because fs-manager is placing another mount (`handle_mount_req` on arrival; `fsmgr_mount_place` after the resolving STAT), or a MOUNT or UNMOUNT because the same sender's earlier one is still resolving its path (`fsmgr_pending_admit`, `FSMGR_CLIENT_RESOLVES`, §"Plain IPC"). Final for that request: nothing retries it; a caller may submit the MOUNT again once the other completes (the device manager spends one of its bounded retries on it, the TODO above its `poll_mount_request_async`; `mount` reports it) |
| `WASMOS_ERR_FS_STREAM_LIMIT` (new) | the client already holds `FSMGR_CLIENT_STREAM_READS` waiting stream READs at fs-manager; final |
| `WASMOS_ERR_FS_BUSY` (redefined) | the object is in use: a rename of an open file, a second READ on a stream that has one in flight, a target range the same client's earlier request still holds (a client bypassing its channel library), a target whose direction the held reborrow of the same client buffer lacks (fs-manager's mapping of `WASMOS_ERR_CHAN_RIGHTS_BUSY`, #1177). Final; nothing retries it |
| `WASMOS_ERR_FS_BACKEND_IPC` (redefined) | the request did not reach the backend or fs-manager (a submission the backend link or the client's channel could not make), or the backend ended or left its class before it completed the request |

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
service. fs-manager is in turn the channel CLIENT of every filesystem backend
(FAT, WFS, fs-init, tmpfs, sysfs), so a file request crosses two channels and
no IPC queue. This is the traffic the design exists for:
- a plain-IPC fs request that finds fs-manager's queue full is refused with
  `WASMOS_FULL`, which has no event for room, so its client can only send it
  again;
- fs-manager's answer to a plain-IPC request (`reply_to_client`) is one send
  to any process but the process manager, lost when the client's endpoint is
  full, and a bounded retry to the process manager, which can still lose one;
- fs-manager's request to a backend is one `wasmos_ipc_send`
  (`pending_send`), which a backend's full queue refuses for good with
  `WASMOS_ERR_FS_BACKEND_IPC`; WFS serves one request at a time, so its
  32-slot endpoint is its whole queue;
- every backend answers into fs-manager's single 32-deep reply endpoint and
  gives up after a bounded retry (fs-init after one try, WFS after 64 yields),
  and the request it answered then waits forever.

**How libc uses it:**
- **Decided:** the whole libsys fs operation layer (`wasmos_sys_wasm_fs_*`)
  moves to the channel in this change. Every fs client moves with it: libc,
  cli_file, keyring (its CHDIR, READDIR and READ_PATH go through that layer),
  logger, trust, and the Rust, Go, Zig and AssemblyScript libc ports, which
  speak FS IPC directly. The resend and retry-on-FULL/BUSY code
  (`WASMOS_SYS_FS_SEND_RETRY_LIMIT`, `cli_file_resend_full`, the ports' own
  resends) is deleted outright, not kept as a second path. No plain-IPC path
  remains in the libsys fs layer.
- The libsys file layer opens an event loop's fs channel at that loop's
  first file call (one channel per loop, §"Futures and the Library"), with
  libc's own params: `sq_bytes` 4096, `cq_entries` 32, `inline_bytes` 256,
  `max_request` 4064, and a 16 KiB variable-slice result buffer. libc's
  synchronous calls, and the language ports' synchronous calls that bind
  libc's synchronous fs client, run on libc's private loop and so use its
  channel; an application's asynchronous file calls use the channel of its
  own loop.
- **A loop's channel is retired** when the loop is a new one at the same
  address (another receiver endpoint), when the channel's client lost the
  loop, or when the call names another fs-manager endpoint (a restart; the
  old channel's requests then end `WASMOS_PEER_GONE`). The channel is retired
  for another endpoint only once the open to that endpoint is taken: a call
  naming an endpoint the kernel no longer has -- the fs-manager before a
  restart, which a client cached -- is refused `WASMOS_PEER_GONE` by that
  open (`WASMOS_NOENT`; kernel object ids are not reused before the id
  space wraps, doc 35) and leaves the loop's channel and its requests as
  they are. The retired channel is
  closed at once, so fs-manager drops its side and its slot of
  `limit_channels`, and its idle I/O buffers are released; the layer frees
  the rest when the channel has ended. A channel retired because its loop
  ended never sees its close acknowledged -- no poll of that loop's client
  runs again (§"Futures and the Library", a client's binding) -- so its rings
  (the reservation of `sq_bytes`, the CQ, the result buffer and the open
  descriptor), any I/O buffer a request of that loop still held, and the
  layer's record stay allocated until the process ends: one channel's worth
  of memory for every loop re-initialised over a new receiver after it made
  a file call. A loop-form channel an application opened itself on such a
  loop costs the same unless the application closes it (the close is
  published at once, so fs-manager drops its side all the same).
- The fs protocol's requests become SQ payloads, under the same `FS_IPC_*`
  opcodes, in the records of §"Request payloads".
- **Inline:** stat results, readdir entries and small reads (up to
  `inline_bytes`, 256 by default), with no slice.
- **Larger, non-attached results:** variable slices of the result buffer, up
  to `WASMOS_SYS_FS_SLICE_MAX` (4 KiB) each.
- **Large reads** go to the loop's read buffer: a transfer buffer the layer
  acquires (it is never mapped), attached once with WRITE, sized at its first
  large use as a power of two from 64 KiB to 2 MiB and grown only while idle.
  The backend writes the result there itself, a disk DMAs straight into it
  where the disk path allows (§"Zero copy: the client's target, reborrowed"),
  and the layer copies it into the read's destination at the completion. One
  request holds the buffer at a time: a READ or READDIR that finds it held,
  or finds none to be had (the acquire or the attachment refused), takes at
  most a slice; any other request waits for it, and fails with the refusal's
  code when it cannot be had. A buffer given back is released only once
  fs-manager's borrow of it is undone: an unborrow the kernel refuses while
  the buffer is DMA mapped is retried at the client's later polls, and the
  buffer is released then.
- **Write data** travels in the payload up to `max_request` less the 16-byte
  record, and beyond that from the loop's write buffer, attached once with
  READ, which the layer fills from the write's source; the backend reads it
  from there. A write that finds the buffer held goes in the payload,
  shortened to what it carries.
- **BUSY is gone.** A channel client never receives a capacity `FS_BUSY`
  (§"Backends and `FS_BUSY`"), so the BUSY resend in every language port goes
  with the FULL resend. The `FS_BUSY` a channel client can receive is final:
  the object is in use (a rename of an open file, a second READ on a stream),
  or its target needs a direction the held reborrow of the same buffer lacks
  (a READ into and a WRITE out of one lent buffer in flight together;
  fs-manager refuses rather than widening the reborrow, #1177). The file
  layer reports it as the call's failure.
- **No deadline on fd I/O.** The file layers set no deadline on fd READ and
  WRITE: one ends by its completion, by the fd's CLOSE, by the channel's close,
  or by fs-manager's hangup. A backend waiting out its disk driver's restart
  answers within `WASMOS_BLOCK_HOLD_MS`, with the data or with
  `WASMOS_ERR_BLOCK_DEV_GONE`.
- **Callbacks and cancel.** A loop with no coroutine runtime uses the
  layer's callback form (`wasmos_sys_wasm_fs_request_send_cb`,
  `wasmos_sys_wasm_fs_path_send_cb`, `wasmos_sys_wasm_fs_write_cb`): the
  request's callback runs once, from a poll of its loop or from its cancel,
  never inside its own send; a send the layer refuses returns its code and
  runs none. Callbacks do not nest: a send or cancel made from a callback
  runs no other request's callback but the cancelled one's, and the rest run
  after that callback returns. A send made outside every callback that
  replaces the loop's channel -- for another fs-manager endpoint, another
  receiver at the loop, or a channel client that lost the loop -- ends the
  requests waiting on the old channel before it returns, and their callbacks run
  there, as may those of requests a cancel's returned I/O buffer ends; a
  client sharing its loop sets its own state before sending. A client
  that gives up on a request -- the stall scans of the workbench's scans and
  appreg's install, which keep their own deadlines -- ends it with
  `wasmos_sys_wasm_fs_request_cancel`: one waiting for its channel is
  removed, one on the channel is cancelled there through the channel
  library's op the layer keeps for it (`wasmos_sys_chan_cancel`). Either
  settles `WASMOS_ERR_CHAN_CANCELLED` before the cancel returns, and the
  record, its destination and its source are the caller's again. A
  callback-form request that already ended but whose callback has not run
  has it run inside the cancel, with the code it ended with; a late
  completion reaches only the loop's I/O buffer the request held, which the
  layer gives back when fs-manager can no longer touch it. The layer keeps
  no deadline of its own.
- **Batching.** libc does not batch explicitly in this change; every call
  submits and waits. Calls issued from several coroutines in one loop turn
  still share a flush if they pass `NO_RING`. Vectored I/O
  (`readv`/`writev`) and readdir prefetch are the first explicit batch users,
  filed as follow-ups.

### Completion encoding

Each fs request's completion carries in `reply[0..3]` exactly what its IPC
response carries in `arg0..arg3` today (`abi/opcodes.yaml`, the `FS_IPC_*`
docs), and `result_length` gives the bytes placed in the result target. The
same encoding holds on both hops: a backend completes fs-manager's request with
the words fs-manager then completes the client's with.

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
carries it today. Three rules apply on a channel where IPC differs:
- **A READ reads `result_max` bytes at most.** The request names no count of
  its own; the declared maximum is the count, so no backend reads or advances
  an fd past what the target holds. A backend clamps further to its transfer
  limit (2 MiB) and answers a short read.
- **A result over `result_max` is `WASMOS_ERR_CHAN_RESULT_TOO_LARGE`.** A
  CHDIR whose resolved path does not fit is refused BEFORE the working
  directory changes, so the cwd and the answer never disagree. READLINK
  answers `RESULT_TOO_LARGE` on a channel where plain IPC answers
  `WASMOS_ERR_FS_SPAN_TOO_SMALL`.
- **READ_PATH returns at most `result_max` bytes** of the file; a longer file
  is truncated, with `reply[0]` the bytes returned, as on IPC where it is at
  most one buffer.

A READDIR is as on IPC: one whose `result_max` holds not even the next
entry's line completes `WASMOS_ERR_FS_SPAN_TOO_SMALL`, and a client listing
into a buffer of fixed size ends the listing there with the lines it holds
(doc 18, READDIR).

The `FS_IPC_*` docs in `abi/opcodes.yaml` carry this table, so the IPC
response and the channel completion are one contract.

### Request payloads

Every fs request on a channel, from a client to fs-manager and from
fs-manager to a backend, is one of these records, declared in
`wasmos_driver_abi.h` beside `wasmos_fs_readdir_desc_t` (the home of the fs
wire records; `abi/` has no record IDL), little-endian, 4-byte aligned, with
`_Static_assert`ed sizes and mirrors in Zig (`driver.zig`), Rust, Go and
AssemblyScript pinned by their ABI size tests. One encoding serves both hops;
the table says where a field differs.

```c
/* OPEN, STAT, UNLINK, MKDIR, RMDIR, RENAME, SYMLINK, CHDIR, READLINK,
 * READ_PATH. Followed by path_len bytes of path; RENAME and SYMLINK add a NUL
 * and second_len bytes (the destination, or the link's target). */
typedef struct {
    uint32_t path_len;       /* 0 < path_len < FSMGR_PATH_MAX; CHDIR: 0 = the root */
    uint32_t flags;          /* OPEN: O_*; STAT: FS_PATH_NOFOLLOW; else 0 */
    uint32_t second_len;     /* RENAME, SYMLINK; else 0 */
    uint32_t opener_context; /* client hop: 0. Backend hop, OPEN: the client's
                              * context, 0 for fs-manager's own opens */
} wasmos_fs_path_req_t;      /* 16 bytes */

/* READ, SEEK, CLOSE. */
typedef struct {
    uint32_t fd;             /* client hop: the client's fd; backend hop: the backend's */
    uint32_t arg1;           /* SEEK: FS_IPC_SEEK_REQ's arg1; else 0 */
    uint32_t arg2;           /* SEEK: FS_IPC_SEEK_REQ's arg2; else 0 */
    uint32_t reserved;       /* 0 */
} wasmos_fs_fd_req_t;        /* 16 bytes; a READ's count is the request's result_max */

/* WRITE. Followed by `length` bytes when data_buffer_id is 0. */
typedef struct {
    uint32_t fd;
    uint32_t length;         /* bytes to write */
    uint32_t data_buffer_id; /* 0: the bytes follow; else a buffer lent READ to
                              * the receiver by its client (fs-manager's
                              * reborrow on the backend hop) */
    uint32_t data_offset;    /* where the bytes start in it */
} wasmos_fs_write_req_t;     /* 16 bytes */

/* READDIR. Client hop: path_len 0, the working directory is listed.
 * Backend hop: followed by the mount-relative path. */
typedef struct {
    uint32_t cursor;
    uint32_t path_len;
} wasmos_fs_readdir_req_t;   /* 8 bytes */
```

Backend-only requests: `FSMGR_IPC_BACKEND_INFO_REQ` carries no payload and
returns the mount name, then the source id, as its result, with today's reply
words; `WASMOS_IPC_SHUTDOWN_REQ` carries `{uint32_t reason}`, and only
`WASMOS_SHUTDOWN_REASON_UNMOUNT` travels on a channel (halt and reboot come
from the process manager as plain IPC, unchanged). A WRITE's payload is inline
while `16 + length <= max_request`, and names a buffer beyond that. Paths, a
RENAME's two included, always travel inline: `16 + 2 × (FSMGR_PATH_MAX - 1) +
1 <= 4064`. fs-manager serves only `FS_IPC_*` requests on a channel; an
`FSMGR_IPC_*` opcode (mount administration, which answers a MOUNT made while
another mount is placed with a final `WASMOS_ERR_FS_MOUNT_PENDING`) completes
`WASMOS_ERR_CHAN_BAD_REQUEST` and stays plain IPC.

### The backend link

**Channels.** fs-manager holds, per backend:

| Channel | Carries | Paced by fs-manager |
|---|---|---|
| **control** | the process manager's `FS_IPC_*` requests (its path jobs' STAT, OPEN, READ and CLOSE, its orphan CLOSEs), and fs-manager's own: mount-point MKDIRs, BACKEND_INFO, the UNMOUNT quiesce, and at most 16 induced CLOSEs (below) | no |
| **data** | channel clients' requests, and the resolving STATs of the plain-IPC MOUNT and UNMOUNT requests (§"Plain IPC") | channel clients' yes (§"Taking requests"); the resolving STATs per context at intake, one at a time for each process but the process manager (`FSMGR_CLIENT_RESOLVES`, §"Plain IPC") |
| **stream** (sysfs only) | every fd READ on a sysfs descriptor, from any client | per-context cap at intake (§"Taking requests") |

- **The process manager is recognised by its context.** A request comes
  from the process manager when its source endpoint's owner
  (`wasmos_ipc_endpoint_owner(source)`) is the owner of `g_proc_endpoint`, the
  test `handle_clone_cwd_req` already makes (`fsmgr_link_is_process_manager`). It
  cannot be forged: a send naming a source endpoint the sender does not own
  is refused (`ipc.c:853-871`). The process manager's endpoints belong to its
  process context (`process_manager.cpp:340`), not to the kernel's, so
  "kernel-owned" is not a test a guest can make. The process manager is the
  only kernel-resident `FS_IPC_*` sender (`process_manager_spawn.c:1399,
  1474, 1544, 1598`); kernel init sends only `FSMGR_IPC_MOUNT_WAIT_REQ`,
  which fs-manager answers itself and never forwards.
- **Why the process manager has a channel of its own.** An SQ is FIFO and a
  backend takes one record per channel per pass. On a channel shared with
  other senders its request would wait behind every record queued ahead of
  it there (up to 63); on its own channel it waits for at most one record of
  each other channel per pass. Putting its requests at the head of a shared
  channel's backlog would not help: the backlog is only what does not fit the
  SQ, and the SQ itself is FIFO. fs-manager's own requests share the channel
  because they are few, bounded and needed for the same progress (the mount
  steps gate MOUNT_WAIT).
- **Induced CLOSEs are capped on the control channel.** The release CLOSEs
  fs-manager sends for an ended client (up to `FSMGR_CLIENT_FD_CAP`, 32, per
  context) and its discard CLOSEs are caused by other processes, so their
  number is not fs-manager's to bound. At most 16 of them
  (`FSMGR_RELEASE_CLOSES_MAX`, kept) are in flight on a backend's control
  channel; the rest wait in a growable per-backend queue of induced CLOSEs
  (a `list_t`, holding release CLOSEs of ended clients, discard CLOSEs of
  live ones and of the process manager's timed-out CLOSEs cancelled from the
  backlog alike; the per-client-slot release list does not hold the latter
  two) and go as those complete, so the process manager's request never
  queues behind more than 16 of them.
- **Params.** Control and data: `sq_bytes` 16 KiB, `cq_entries` 64,
  `inline_bytes` 256 (at least fs-manager's `limit_inline_bytes`, so an inline
  client result is inline on both hops), `max_request` 4064, and a result
  buffer of 64 KiB in 1 KiB fixed chunks for the results fs-manager itself
  consumes (symbolic-link targets, BACKEND_INFO). Stream: `sq_bytes` 4 KiB,
  `cq_entries` 64, `inline_bytes` 256, no result buffer.
- **Stream channels are a pool.** A sysfs stream READ may wait for input
  without end (a `tty` read waits for a key), and each holds a CQ slot. So a
  stream READ never shares a channel with a request that must complete, and
  fs-manager opens another stream channel when every open one is full, up to
  16 stream channels (1008 waiting stream READs system-wide). Past that a
  stream READ waits in fs-manager, behind the earlier ones, until one ends. A
  stream channel left idle with others open is closed.
- **One doorbell.** fs-manager has one client doorbell for every backend
  channel and grants each backend a ring. Its select set holds the service,
  reply and sysfs-owner endpoints, the service doorbell and the client
  doorbell: 5 of `IPC_SELECT_EPS_MAX`'s 8, whatever the number of backends
  (`FS_BACKEND_CAP` 16). No endpoint exists per backend, and #1085 is not
  needed.
- **Opening.** fs-manager learns of backends from its `fs.backend` class
  subscription and the lookup that follows it (`fs_manager.c:1418-1449`),
  so one backend endpoint can be seen twice: in the lookup's result and as
  a class ADD. It opens a backend's channels exactly once per backend
  endpoint, at the first sighting of either kind; a later sighting of an
  endpoint whose channels are opening or open is ignored (the backend's
  entry, keyed by endpoint, is updated in place as `backend_register`
  already does). A second set of opens would exceed the holder's reserve
  and the per-lender deferred cap, be refused `WASMOS_NOMEM`, and mark the
  backend failed; opening on ADD alone would miss every backend registered
  before the subscription. At that sighting fs-manager registers
  `ipc_peer_await(g_reply_endpoint, backend)` and opens the control channel
  by borrow offer. BACKEND_INFO is the control channel's first request; its
  answer opens the data channel, and a backend is used only once both are
  open. The stream pool opens
  on the first sysfs stream READ.
- **An open that fails.** An open has no deadline: the backend defers it
  until `fs.vfs` binds, and scheduling latency (TCG under load) must not stop
  a boot. An open still unanswered after 10 s is logged once, naming the
  backend, and keeps waiting; the backend's hangup ends it. An open that is
  refused (`WASMOS_NOMEM`: the backend could not place the windows its
  `max_memory` is sized for) or fails marks that backend failed: fs-manager
  logs the backend and the status, closes any of its channels that did
  open, never publishes its mount, answers a MOUNT waiting for it, and every
  `FSMGR_IPC_MOUNT_WAIT` for that mount, `WASMOS_ERR_FS_NO_BACKEND`, and
  routes nothing to it. It is tried again only when the backend appears at
  a new endpoint (a restart's class ADD). fs-manager does not retry a refused open: the causes are a
  misconfigured or broken backend, which a retry would only hide.
- **Nothing on the link is refusable.** Requests travel in SQs, answers in
  CQs, both doorbells are grants, the opens are borrow offers and the
  hangups owed messages. fs-manager sends a backend no message and receives
  none from it but hangups, so it needs no release endpoint and no retry
  timer (its bound on induced CLOSEs in flight stays, for fairness, not for
  refusal), and no backend retries an answer
  (where `fat_send_reply` tries 8192 times, `wfs_reply` 64, `driver.send`
  4096 and fs-init once on IPC). `g_reply_endpoint` serves the process
  manager's startup answers and the backends' hangups. The
  plain IPC that touches a backend and is not the link is unchanged: the
  process manager's halt/reboot `WASMOS_IPC_SHUTDOWN_REQ`, block traffic,
  class registration, and sysfs's owner protocol with fs-manager
  (`fs_manager_sysfs.c`), which stays plain IPC.

**What a backend believes, and from whom.** A backend's channel endpoint is
found through the public `fs.backend` class, so any process can offer it a
channel, as any process can send it IPC today. The backend therefore trusts a
channel by its client context, and identifies fs-manager as the context that
holds the service name `fs.vfs`, resolved through the process manager
asynchronously, never by a synchronous call (user decision: not "the first
BACKEND_INFO wins"):
- **The resolution follows the name, not one answer.** The supervisor starts
  fs-manager, fs-tmpfs and fs-init together, and start order is not a
  correctness property (`supervisor.c:1061-1072`), so a one-shot lookup can
  answer "no such name" before fs-manager has registered, and offers would
  then wait forever. Each backend therefore SUBSCRIBES to the name and then
  LOOKS IT UP: a subscription does not replay a binding that already exists
  (`abi/opcodes.yaml`, `SVC_IPC_SUBSCRIBE_NAME_REQ`), so subscribe first and
  look up second, as kernel init does (`kernel_init_runtime.c:222-266`);
  whichever names a live endpoint first binds, and a later event that names
  a different endpoint rebinds. The libsys service watch
  (`wasmos_sys_svc_watch_*`) does exactly that where the backend has a libsys
  loop (WFS, tmpfs, sysfs; sysfs's `nameSlot` lookup moves to it); FAT and
  fs-init send `SVC_IPC_SUBSCRIBE_NAME_REQ` and then `SVC_IPC_LOOKUP_REQ`
  themselves, answered on their control or reply endpoint (fs-init's select
  set holds its service endpoint, its doorbell and its reply endpoint). The
  lookup is sent only after `SVC_IPC_SUBSCRIBE_NAME_RESP` accepted the
  subscription, and again after every re-subscription, as kernel init
  (`kernel_init_runtime.c:546-566`) and the libsys watch
  (`svc_watch_on_subscribed` in `src/shared/libsys/svc_watch.c`) do. A
  request the process manager refuses (its endpoint full) is sent again on
  the backend's next turn, which the
  next offer, event or answer to arrive provides; a watch that fails is
  restarted from its `on_fail` on a loop timer, not inline. The holder's
  hangup clears the owner only when it names the current holder's context
  (a former holder's late hangup changes nothing), and the resolution that
  follows subscribes and looks up again. The bound endpoint's owner
  (`wasmos_ipc_endpoint_owner`) is the trusted context.
- **A name bound to a dead endpoint.** Names are never removed
  (`libsys.h:609-612`): a watch or lookup made while fs-manager is dead
  returns its old, dead endpoint, whose owner query fails. The backend treats
  that as unbound and stays so until the next binding event, when the new
  fs-manager registers.
- **No busy-spin while unbound.** FAT and fs-init receive in their select
  loops as always: a deferred offer is held in the library and re-run by
  `service_resume` when the binding event (itself a message) arrives, and an
  offer or event wakes the loop by arriving.
- **When it starts.** Before the serving loop, after every synchronous call
  that discards foreign messages on the endpoint its answers arrive on. WFS's
  synchronous calls on `g_reply_endpoint` are `wfs_lookup_block_server`
  (`fs_wfs.c:951`, from `:1337`) and `wfs_volume_claim`'s lookup (`:1098`,
  from `:1372`), both before `register_class`, which waits on a private reply
  endpoint of its own (`wasmos_svc_register_class_flags`, `ipc.h:264-307`) and
  discards nothing on `g_reply_endpoint`. So WFS's watch may start before or
  after `register_class`, after those two lookups. The volume release at
  SHUTDOWN (`wfs_volume_claim(0)`, `:1193`) looks the volume manager up
  synchronously on `g_reply_endpoint`, and may discard an event, only when
  its endpoint was never resolved at mount (`fs_wfs.c:1089-1116`); the claim
  itself is a `wasmos_sys_ipc_send_retry`. It runs only when WFS is about to
  end. FAT and fs-init start theirs before registering their class.
- **A BACKEND_INFO before the name binds.** fs-manager's IPC BACKEND_INFO is
  usually already queued when a backend's serving loop starts, before the
  name binds. A backend holds every BACKEND_INFO, IPC or channel, that
  arrives while the name is unbound, and answers it when the name binds,
  judging then whether it came from the holder (naming the mount owner and
  signalling ready) or not. Answering it at once as "from nobody" would leave
  the mount without an owner and ready unsignalled, and the device manager's
  `PROC_IPC_SPAWN_PATH_SYNC` (`device_manager.c:1018`) would time out.
- **Admission** (`on_open`). The context holding `fs.vfs` is admitted up to
  the backend's owner reserve: 3 channels (control, data and one spare),
  sysfs 19 (16 stream channels more). Every other context shares a pool of 2
  channels (the test probe, diagnostics), refused `WASMOS_NOMEM` past it.
  The pool serves only BACKEND_INFO, answered and naming nobody, and
  refusals: every other request from a context that does not hold `fs.vfs`
  completes `WASMOS_ERR_FS_NOT_AUTHORIZED`, and one that arrives while
  `fs.vfs` is unbound waits in its SQ (`WASMOS_SYS_CHAN_DEFER`) and is judged
  when the name binds (`fsbt_may_serve`, user decision D-j, #690). A pool
  channel is freed when its client closes it or ends; a hangup naming that
  client cannot be forged, since the kernel refuses `WASMOS_IPC_HANGUP` from a
  guest (doc 09, "Peer Hangup"). An
  offer that arrives while the name is unbound, or that finds the reserve
  still held by a former holder's channels not yet dropped, is deferred
  (`on_open` answers `WASMOS_SYS_CHAN_DEFER`) and admitted when the name binds
  or the old channels drop. A backend keeps at most 4 deferred offers per
  lender context and answers a fifth `WASMOS_NOMEM`: the kernel's
  per-(lender, endpoint) offer count ends when an offer is received, so a
  deferred offer is the backend's to bound. The backend's `max_memory` is
  sized for its reserve plus the pool (§"Memory budget").
- **The opener.** OPEN's `opener_context` is believed only on a channel whose
  client context holds `fs.vfs`; on any other channel it reads as 0.
- **The mount owner** is the client context of the channel on which the
  backend answered BACKEND_INFO from the `fs.vfs` holder (as today the
  endpoint that pulled it: `fs_tmpfs.zig:777`, `fs_fat.c:329`,
  `fs_wfs.c:881`, `fs_sysfs.zig:1659`). A BACKEND_INFO from another context
  is answered and names nobody. The UNMOUNT `WASMOS_IPC_SHUTDOWN_REQ` is
  honoured only on the mount owner's channels (as today only from that
  endpoint: `fs_tmpfs.zig:822`, `fs_fat.c:794`, `fs_wfs.c:1185`). On any
  other channel it completes `WASMOS_ERR_FS_NOT_AUTHORIZED` and changes
  nothing.

**How each backend serves.** Every backend paces itself per record
(`WASMOS_SYS_CHAN_DEFER`, §"Batched submission"), so its SQs are its queue and
it never answers a capacity `FS_BUSY`:
- **FAT** (hand-written select over four endpoints, one active op, a pool of
  `FAT_MAX_INFLIGHT` 8 op contexts counting the active op and the queued
  ones) uses the loop-less core: the doorbell joins its select set (5 of 8),
  each turn polls the service, and a record that finds the pool full is
  deferred and resumed when an op frees. The process manager's halt/reboot
  SHUTDOWN still queues its quiesce op behind every op already taken.
- **WFS** serves one request at a time and keeps receiving while it serves.
  Its service endpoint joins its libsys event loop (`g_loop`, today the reply
  endpoint only, `wasmos_sys_event_loop_add_endpoint`), with its doorbell in
  a doorbell slot (`wasmos_sys_event_loop_add_doorbell`) whose callback only
  records that a scan is owed; every poll takes the doorbell, nested polls
  included, and the doorbell bit and the endpoint's messages stay level
  until taken. The serving loop runs the owed scan and the held messages
  between polls (`wfs_serve_owed(); poll();`), never from a pre-park hook, so
  polls nest only inside a request. The request runs inside `wfs_ops_run`,
  whose nested polls of `g_loop` also deliver offers, hangups, the process
  manager's SHUTDOWN and the volume answers. Request messages that arrive
  mid-request (FS IPC, SHUTDOWN) are held in a growable FIFO, answered
  `WASMOS_NOMEM` when it cannot grow, and served in order after that request
  ends; a channel record found while messages are held is deferred. Offers
  and hangups go to the library at once. UNMOUNT leaves the loop with no
  timer. Nothing receives on the service endpoint outside the loop.
- **fs-init** (a blocking receive on one endpoint, fully synchronous) parks
  on a select set of its service endpoint, its doorbell and its reply
  endpoint (the `fs.vfs` subscription's answers and events) and uses the
  loop-less core; every request completes inside `on_request`.

- **tmpfs** and **sysfs** (Zig, the libsys async runner) use the loop form
  through `chan.zig`. tmpfs completes every request inside the handler. sysfs
  keeps its jobs: a deferred request (a render, a listing, a lookup, an owner
  stream's OPEN, READ or WRITE) holds its handle reference in its job and
  completes from the job's end.

**Bring-up serves the channel from the first turn.** An offer is an owed
message that the kernel sends once; a backend that receives it and drops it
has lost the channel, and fs-manager's open waits until its deadline. So no
backend receives on its service endpoint outside the loop that serves offers,
and BACKEND_INFO is answered on whichever path it arrives, IPC or channel,
from the first turn:
- WFS (`fs_wfs.c:1437-1446`) and fs-init (`fs_init.c:423-440`) answer the
  first BACKEND_INFO in a receive loop that discards every other message;
  both loops are replaced by the serving loop. Ready is signalled after the
  first BACKEND_INFO answered to the `fs.vfs` holder, not after the first
  from anyone, so no consumer observes the backend ready before fs-manager has
  registered its mount (the invariant of `fs_init.c:419-421`);
- FAT already serves its service endpoint from its main loop; an offer is
  served there whether or not the volume is advertised yet, and a
  BACKEND_INFO before it is advertised is answered
  `WASMOS_ERR_FS_NOT_READY` on the channel as on IPC (`fs_fat.c:980-990`);
- tmpfs and sysfs receive only in the libsys runner.

**Backend restart.** A backend's end reaches fs-manager as the hangup
`ipc_peer_await` registered, and its class REMOVE as an event. Whichever comes
first fails the backend's channels: on the hangup the library delivers the
completions the backend published before it ended and runs every other
outstanding and backlogged callback with `PEER_GONE`, on the REMOVE fs-manager
closes the channels, which runs them with `CLOSED`. The library never runs a
callback twice, so each request ends exactly once, through its record, with
`WASMOS_ERR_FS_BACKEND_IPC` (mount and unmount steps as `fsmgr_pending_fail`
handles them today). The backend's borrows, fs-manager's reborrows to it
included, were revoked by its teardown; the library forgets those
attachments. A disk transfer the backend armed into a client's range may
outlive it: the teardown cannot unborrow a grant with a DMA window below it,
and the frames stay held until the disk driver's transfer ends (doc 12,
"DMA holds frames"). The client may therefore see `FS_BACKEND_IPC` while its
range is still being written; the bytes are the file's, and nothing outside
the range the backend armed is touched. The same holds when fs-manager itself
ends: its reborrows to the backends are revoked by the cascade of its own
teardown, the clients see fs-manager's hangup, and a disk transfer already
armed into a client's range still lands until it ends.

A backend that holds a request while its disk driver restarts
(FAT, WFS: `WASMOS_BLOCK_HOLD_MS`) simply completes it late, or with
`BLOCK_DEV_GONE`; fs-manager holds the record and waits for nothing.

**fs-manager's restart.** Each backend hears of fs-manager's end through the
offer's context watch and drops its channels; sysfs also ends fs-manager's
streams and closes its descriptors (`handleFsHangup`). The new fs-manager opens
new channels on the class enumeration; its offers are admitted once the
backend has resolved the new `fs.vfs` holder and the old holder's channels
have dropped.

### The backend protocol

A backend channel's open descriptor names `CHAN_PROTOCOL_FS` (`0x46530001`,
`abi/constants.yaml` `chan_protocol`); the library refuses an offer naming
any other protocol `WASMOS_ERR_CHAN_WRONG_PROTOCOL`. fs-manager sends a backend the request as it will be
served: the path is the
mount-relative path, the fd the backend's own, OPEN's `opener_context` the
client's context (sysfs uses it for owner streams). The opcodes are the
`FS_IPC_*` backend legs, `FSMGR_IPC_BACKEND_INFO_REQ` and the UNMOUNT
`WASMOS_IPC_SHUTDOWN_REQ`.

- **Targets.** A READ, a READDIR, or the READ step of a READ_PATH names the
  CLIENT's result target (§"Zero copy"): `INLINE` when the client's is (the
  backend writes the bytes into fs-manager's CQ slot and fs-manager passes
  them to `complete`, at most `inline_bytes`), otherwise `ATTACHED` with the
  client's buffer id and offset. A client range at or below the backend
  channel's `inline_bytes` goes `INLINE` and the library copies it into the
  range (`submit_to`, §"Futures and the Library").
- **Symbolic links.** A path request declares `result_max = FSMGR_PATH_MAX`
  in fs-manager's own result buffer, so a walk that meets a link can return
  its target: the request completes with `WASMOS_ERR_FS_SYMLINK_REDIRECT`,
  the reply words as `FS_IPC_SYMLINK_REDIRECT` carries them today (`[0]` the
  path bytes consumed, `[1]` the target's length), and the target as its
  result. That status is the one that carries a result (§"Records").
  fs-manager splices the target and resends, at most `FSMGR_SYMLINK_HOPS`
  times, as today.
- **BACKEND_INFO** returns the mount name and source id into fs-manager's
  result buffer, so no buffer is lent for it.
- **Write data.** A WRITE's inline bytes are copied into the backend SQ
  record; a WRITE naming a client buffer names it again, reborrowed READ to the
  backend, with the client's offset. The backend checks it with
  `xfer_buffer_lent_borrow(data_buffer_id, fs-manager's context, READ)` and
  reads it at `data_offset`. fs-manager copies no file data in either
  direction.

### Zero copy: the client's target, reborrowed

**The verdict: the backend writes the client's target, with today's
primitives.**
- **The grant fs-manager holds.** A channel client lends fs-manager its result
  buffer (WRITE, at open) and attaches its application buffers (WRITE for
  results, READ for write data). The process manager, the one plain-IPC
  client of `FS_IPC_*` (§"Plain IPC"), lends fs-manager the buffer its
  request names. fs-manager is their borrower, checked
  per request with `xfer_buffer_lent_borrow(buffer_id, client context,
  rights)`, which also yields fs-manager's borrow id.
- **The reborrow.** A borrower may sub-grant downstream with rights ⊆ its own
  (doc 12, "The object / owner / borrow model"; `xfer_buffer_reborrow_locked`).
  fs-manager names the client's buffer as the backend request's target with
  `upstream_borrow` = fs-manager's borrow (§"Result targets"), and the
  library's submit reborrows it to the backend with the rights the client
  lent fs-manager.
- **The backend's check passes for it.** The kernel records the reborrower
  as the reborrow's lender (`attach_borrow(object, up->borrow_id,
  up->borrower_context_id, ...)`), so the backend's channel library finds the
  buffer `lent_borrow(buffer_id, fs-manager's context, WRITE)`, the check it
  makes for any `ATTACHED` target, and the borrow id it returns is the
  backend's own. The backend writes the range with `xfer_buffer_write`
  (`wasmos_sys_chan_result_write`), or reborrows that borrow to its block
  server and has the disk DMA into `offset + done`, as FAT
  (`fat_read_direct_arm`) and WFS (`wfs_block_direct_arm`) do for an IPC
  client's buffer today.
- **One reborrow per (buffer, backend), counted.** A borrower holds one
  borrow per object (doc 12; `borrow_find_for` refuses `ALREADY_BORROWED`),
  and a client's result buffer is the target of every one of its concurrent
  requests. fs-manager therefore never reborrows per request: the library's
  per-service attachment is counted (§"Result targets"), and the reference
  each forwarded request holds is the library's, taken at its submit (the
  first one reborrows) and dropped when it ends, synchronously and BEFORE the
  submission's callback runs (the last one unborrows). fs-manager answers its
  client only from that callback, so a client that releases its buffer on the
  answer finds no grant of fs-manager's beneath it, as `pending_end`
  guarantees today; fs-manager itself makes no attach or detach call. A
  backend's control, data and stream channels share that one reborrow, and
  the process manager's buffers take the same path, so its reads are zero
  copy too.
- **fs-manager copies no file data.** The only result bytes it touches are an
  inline result, the at most `inline_bytes` that the CQ slot of each hop
  carries.

**What one grant reaches.** A reborrow covers the whole object, as every
borrow does: the kernel grants objects, not ranges. A backend can therefore
write anywhere in a client's result buffer, not only in the request's
range; the library bounds each write to the range, and the kernel to the
object. That is the trust a backend holds today, when it writes an IPC
client's whole buffer; it reaches only buffers that client lent fs-manager,
and only while a request of that client is in flight to it.

**Where one-borrow-per-object still stops a direct transfer.** The rule binds
again below the backend. Two backends on two partitions of one disk, each
reading into one client's result buffer at once, both reborrow it to the
partition manager (`partition_manager.zig`, `forward`): the second reborrow is
refused `ALREADY_BORROWED` at the backend, when it arms its direct read,
because the partition manager already holds a grant of that object. Two stream
reads by one process through one stream owner would collide the same way.
Within FAT and within WFS only one request runs at a time and its block
reborrow ends with it, so the collision needs two backends. The design does
not work around the refusal; each consumer already has a path for a
destination it cannot reach directly:
- **a backend's disk read** whose direct arm is refused stages through the
  backend's block buffer and `xfer_buffer_write`s into the target. Both
  backends do so today (`fat_read_direct_arm`, `fat_file.c:474-489`;
  `wfs_block_direct_arm`, `wfs_block.c:461-469`). A different failure is not
  handled the same way: once FAT has armed its direct read, a block server that
  refuses the transfer-buffer destination (a DMA mapping past its budget) or
  transfers nothing fails the READ with `WASMOS_ERR_FS_IO` (the TODO at
  `fat_file.c:580-586`), where WFS disarms and stages
  (`WFS_READ_PC_DIRECT_DONE`). That is a bug, fixed with its regression test
  in this change;
- **an owner stream** (sysfs → `vt`) never reborrows the reader's buffer
  downstream: sysfs lends the owner a data buffer of its own, at most 4 KiB
  per stream request (a stream answers short reads), and writes the owner's
  bytes into the target, inline or with `xfer_buffer_write`. The owner
  protocol (`wasmos_sysfs_stream_request_t`, data at offset 0) is unchanged.
  This is the only copy left on a file path: at most 4 KiB per stream request,
  in sysfs.

A borrow scoped to a byte range, of which one context could hold several per
object, would remove both limits; it changes the kernel's borrow contract
(doc 12) and is filed as its own issue.

### How fs-manager serves channels

- **The loop-less core.** fs-manager adds its service doorbell to
  `g_main_select`. Its dispatch passes offers and hangups to
  `wasmos_sys_chan_service_on_message`, and hangups also to
  `wasmos_sys_chan_client_on_message`. Each turn polls the client side
  (`wasmos_sys_chan_client_poll`: backend completions end records) and then
  the service side (`wasmos_sys_chan_service_poll`), after
  `fsmgr_request_drain` and immediately before the park (`fs_manager.c:3340`).
  Completions made by those polls are published, and every peer rung, before
  fs-manager sleeps.
- **Why not convert its loop.** Converting fs-manager's loop to
  `wasmos_sys_event_loop` was rejected: it would rewrite its deadline and
  sysfs polling (`fs_manager.c:3285-3349`) in the same PR, for no channel
  benefit.

**Taking requests: the SQ is the client's queue.** fs-manager takes a record
off a client's SQ only when it can forward it; otherwise it defers the record
(`WASMOS_SYS_CHAN_DEFER`), which stays in the SQ, and nothing about it is held
in fs-manager. Records are taken round-robin across channels, one per channel
per pass. The record at the head of a client's SQ is taken when:
- it is a CLOSE: always, past every bound below. The backend ends the fd's
  in-flight READ, as sysfs's `endStream` does for a waiting stream read;
- it is a READ on a sysfs descriptor (a stream READ): always. It goes to the
  stream pool and counts against no in-flight bound below. A context holds
  at most `FSMGR_CLIENT_STREAM_READS` (16) stream READs in fs-manager; past
  that the READ completes at once
  with the final `WASMOS_ERR_FS_STREAM_LIMIT`. A context may hold
  `FSMGR_CLIENT_FD_CAP` (32) descriptors and a stream owner such as `vt` keeps
  one waiting read per descriptor, while the number of contexts is not
  bounded, so without the cap a few contexts could take the whole pool of
  1008 waiting reads;
- otherwise, the client's context has fewer than `FSMGR_CLIENT_INFLIGHT` (8)
  counted requests in flight, AND, for READ, WRITE and SEEK on a descriptor
  that is not sysfs's, that descriptor has nothing in flight;
- and fs-manager can allocate its pending record (and the context's pacing
  state). A failed allocation defers the record while another record is
  live, and fs-manager resumes the channel when a record is freed: every
  record ends through one path (`pending_end`), a request answered without
  taking its record included. With no record live nothing would be freed to
  resume it, so the request completes at once with `WASMOS_NOMEM`, final, as a
  plain-IPC request whose record cannot be allocated.

"Always" applies at the head: a CLOSE or a stream READ queued behind a
deferred head waits for that head, and the head waits only for the context's
own counted requests, every one of which completes (a backend answers within
`WASMOS_BLOCK_HOLD_MS`; stream READs, the only requests that may never
complete, count against no bound and are never waited for). A deferred channel
is scanned again when the client's in-flight count falls or its descriptor's
request ends (`wasmos_sys_chan_service_resume`). A taken request is submitted
on the backend's data channel, where it may wait in that channel's backlog
behind other clients' requests, at most `FSMGR_CLIENT_INFLIGHT` of each.

**Streams are classified by backend.** fs-manager cannot tell a stream
descriptor from a snapshot one: sysfs's OPEN answer says nothing. Every READ on
a descriptor whose backend reports `FS_TYPE_SYSFS` is treated as one that may
wait. sysfs's other requests (OPEN, STAT, READDIR, WRITE, a snapshot's CLOSE)
take the data or control channel and complete within the owner deadline.

**Order on one descriptor, across both hops.** The channel promises no order.
fs-manager forwards a READ, WRITE or SEEK on a descriptor only once the
previous one on that `(context, client fd)` has completed from the backend, so
the backend never holds two of them, and POSIX offset semantics hold across
the two hops without the backend ordering anything. sysfs descriptors are not
ordered: a `tty` opened read-write must let a WRITE pass a READ that waits for
a key. sysfs refuses a second READ on a stream that has one in flight with a
final `WASMOS_ERR_FS_BUSY`. Two READs on one snapshot descriptor (a rendered
leaf) may ride two pool channels and are not ordered either: concurrent READs
on one sysfs descriptor have no defined order or offsets. The libsys file
layer issues one READ per descriptor at a time, each call waiting for its
answer, so libc never sends them. Everything else runs concurrently and
completes in any order.

**Plain IPC.** An `FS_IPC_*` request (the fs opcode range below fs-manager's
own, `0x400` to `0x41f`) is served as plain IPC to the process manager alone;
every other client sends it on a completion channel. A request on
fs-manager's service endpoint is taken when it reaches the head of that
queue; no bound of the channel clients applies to it, and the data channel
never holds it.
- **The process manager's requests are never paced.** It is recognised by
  its source endpoint's owner (§"The backend link"), never by what a request
  names. Its requests get a record from the growable pending table, which has
  no fixed size and never answers `FS_BUSY`, and are forwarded on the
  backend's control channel, or the stream pool, at once.
- **Every other sender is refused.** An `FS_IPC_*` request on the service
  endpoint from any other context is answered once, with the final
  `WASMOS_ERR_FS_NOT_AUTHORIZED` (`fsmgr_pending_ipc_admit`): one send, no
  retry, before any client state, record or backend is touched, so a flood of
  them costs fs-manager a receive and a send each and reaches no backend.
  Context ids, buffer ids or grants the request names change nothing.
- **fs-manager's own protocol stays plain IPC.** `FSMGR_IPC_*` (mount
  administration, `QUERY_MOUNTS`, `LIST_OPEN`, `MOUNT_WAIT`, `CLONE_CWD`) is
  served from anyone, each under its own rule: `CLONE_CWD` from the process
  manager alone, a MOUNT while another is placed answered
  `WASMOS_ERR_FS_MOUNT_PENDING`, and every buffer it names checked against
  the sender's own loan (#1172). The resolving STATs of MOUNT and UNMOUNT
  ride the backend's data channel, so the control channel keeps carrying
  only the process manager's requests, fs-manager's own and the bounded
  induced CLOSEs; the UNMOUNT quiesce is fs-manager's own, on the control
  channel. A channel client's `FSMGR_IPC_*` record completes
  `WASMOS_ERR_CHAN_BAD_REQUEST`. A context other than the process manager
  holds at most one resolving STAT, of a MOUNT or an UNMOUNT, at a time
  (`FSMGR_CLIENT_RESOLVES`); its next MOUNT or UNMOUNT is answered
  `WASMOS_ERR_FS_MOUNT_PENDING` until that lookup ends. The bound is per
  context, never system-wide, so no process's lookups refuse another's (the
  device manager's boot mounts, each sent after the previous one is
  answered). Only the process manager's records carry a deadline, so a
  resolving STAT that waits on a backend that hangs without ending waits
  without one, and its context is answered `WASMOS_ERR_FS_MOUNT_PENDING` for
  every MOUNT and UNMOUNT until that backend ends and fails the STAT.
- **The process manager always gets a record.** fs-manager reserves 64
  pending records for it (`IPC_QUEUE_DEPTH` places on each of its two reply
  endpoints, §"The Process Manager"), so its request is never answered
  `WASMOS_NOMEM`. A record answered at its deadline but still waiting for its
  backend's callback stops counting against the reserve. The reserve
  suffices because the process manager keeps at most 32 requests
  outstanding per reply endpoint; a process-manager record past it would
  come from the general heap and, if that failed, be answered
  `WASMOS_NOMEM`, which fails that job as any fs error does. An
  `FSMGR_IPC_*` request whose record cannot be allocated is answered
  `WASMOS_NOMEM`.

**The process manager's guarantee, end to end.** Its request is an owed
message to fs-manager (§"The Process Manager"), so it is not refused. fs-manager
forwards it in the turn it takes it, on the backend's control channel, which
carries only its requests, fs-manager's own and at most 16 induced CLOSEs. It
is admitted there at once while fewer than 63 are outstanding on that channel,
and otherwise waits behind those only. The backend scans its channels
round-robin with a persistent cursor. Ahead of the request are, at most:
- the requests the backend already has in service (FAT at most 8 op contexts,
  WFS 1, fs-init and tmpfs none, being synchronous);
- earlier control-channel requests: the process manager's own, fs-manager's
  bounded mount steps, and up to 16 induced CLOSEs;
- one record per pass from each other channel to the backend: fs-manager's
  data channel and its stream channels (sysfs, up to 16), and the up to 2
  channels of the shared pool (§"What a backend believes");
- at FAT, the wait for a free op context: FAT's 8 op contexts serve every
  channel, so when they are all in use the request is deferred until one
  frees and then competes in the rotation as above.
No request a channel client has queued, at fs-manager or in the data
channel, is ahead of it beyond those per-pass turns. Its completion returns in fs-manager's CQ, and
fs-manager's answer finds room at the process manager's reply endpoint, which
never has more requests outstanding than it holds.

**Deadlock freedom on the channel path.** On the path PM → fs-manager →
backend no party waits synchronously for another. The process manager answers
its spawners from path jobs and sends owed messages; fs-manager never waits
for a backend and serves every endpoint and both doorbells from one loop; a
backend completes into CQ slots reserved before the request was sent, and
waits only for its block server. With every queue full, a channel client waits
on its own SQ, fs-manager on no backend, a backend on its device; those waits
need no further request from the waiting party. A full fs-manager service
endpoint delays an owed request on its pending list until fs-manager's next
receive, and refuses only plain-IPC sends from processes.

fs-manager's answer to a plain-IPC request never waits for the client
(`reply_to_client`). It is one send to every process but the process manager:
an answer that finds the client's endpoint full is lost, so a client that
never drains loses its own answers and costs fs-manager a send each, however
many requests it sends (#1233). Every client of fs-manager's own protocol
receives the answers on an endpoint of its own -- the partition manager's
`QUERY_MOUNTS` and appreg's `MOUNT_WAIT` each on a reply endpoint of their
own. Such an endpoint is not private: any context may send to any message
endpoint, and endpoint ids are small numbers (doc 09), so what reaches it is
the answers to its owner's requests plus whatever other processes send there.
A client that drains has room unless another process keeps its endpoint full,
and loses the answer then. The partition manager and appreg bound that with a
deadline of their own: the partition manager asks again a bounded number of
times and then refuses the change (doc 36); appreg's first pass starts at its
grace timer, and a `/user` mounted after that pass began is listed at the next
refresh, while the wait's intent and lent buffer stay held (#1251). The other
admin clients -- the device manager's mount query, the mount and umount
utilities -- wait with no deadline (#1251). To the
process manager, recognised by the owner of the endpoint the answer goes to,
the send is retried for up to 8192 yields while that endpoint is full: its
outstanding requests never exceed its queue, but a queued hangup can take
the slot an answer needs until its next drain (§"The Process Manager"). A
guest service reserving its replies, which would replace the retry, is #1087.

Two waits outside that path predate this design and stay:
- a disk driver that restarts reads its `.wap` through fs-manager; if the
  backend it serves holds its requests for that driver
  (`WASMOS_BLOCK_HOLD_MS`), the read waits until the hold ends with
  `BLOCK_DEV_GONE`, a bounded wait, not a cycle;
- sysfs's owner protocol with fs-manager (`fs_manager_sysfs.c`) stays plain
  IPC under its own deadlines.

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
  `pending_abort` and every relay step take a sink: every `send_fs_error`
  call (55 in `fs_manager.c`) and every `reply_to_client` call (14), the
  errors sent before any pending record exists included (among them
  `fs_manager.c:783`, `:1505`, `:2281`). For a channel sink the answer is
  `wasmos_sys_chan_complete(svc, sink.req, status, reply, ...)`, for an IPC
  sink the existing send.
- **"Client ended" is the sink's state.** It is never inferred from an
  endpoint below 0. `fsmgr_relay_done`'s `client < 0` test (`fs_manager.c:2716`)
  becomes `sink.orphaned`, so a channel OPEN's fd is not closed again.
- **Exactly one end per record, in its callback.** A pending record with a
  backend submission outstanding ends only in that submission's callback
  (completion, `CANCELLED`, `CLOSED` or `PEER_GONE`), which runs exactly once;
  that is the only place the record is freed and, for a channel sink, the
  handle freed, and, but for one exception, the only place its sink is
  answered. Its abort, and a mount or unmount step deadline (the UNMOUNT
  quiesce's among them), do not end it: they call `wasmos_sys_chan_cancel`
  on the submission and the record ends in the `CANCELLED` callback. The
  exception is the process manager's deadline (§"The Process Manager"): it
  answers the sink `WASMOS_TIMEOUT` and marks it answered, then cancels; the
  callback, which may run inside that cancel, frees the record without
  answering again and without touching the client's descriptor state. A record with no
  submission outstanding (between steps, or before its first) ends where it
  is aborted. So no callback can find its record freed, and no record is
  answered twice.
- **Overlapping targets.** The library refuses a submit whose `ATTACHED`
  range overlaps one an outstanding request holds in the same attachment
  (`WASMOS_ERR_CHAN_NOT_ATTACHED`). A channel client's own library refuses
  that before it reaches fs-manager, since its channels to fs-manager share
  their attachments; a client that writes its SQ records without the library
  can still send two requests whose ranges overlap. fs-manager answers the
  second one, finally, with `WASMOS_ERR_FS_BUSY` ("in use": the range is
  held by the client's earlier request) and forwards nothing.
- **A client target's range outlives a cancel.** A submission that names a
  client's range (`ATTACHED`) reports `CANCELLED` or `CLOSED` only after the
  backend can no longer write it: at its late completion, the backend
  channel's close acknowledgement, or the backend's hangup (§"Deadlines and
  cancellation"). The library drops the submission's attachment reference
  before the callback runs, and the record answers its client only then, so a
  client never gets its range back while a backend may still write it.
  fd READ and WRITE carry no deadline, so fs-manager cancels such a
  submission only for an abort.
- **Orphaning.** `fsmgr_pending_orphan_client(endpoint)` covers IPC clients.
  `fsmgr_pending_orphan_context(context)` runs on a context-watch hangup
  (`arg0 = IPC_ENDPOINT_NONE`, `arg1` = the context) and only MARKS every
  record whose sink names that context. Its backend submission still ends
  normally; its `complete` finds the channel dropped and writes nothing.
- **An OPEN no one will hear of.** An OPEN whose backend completion succeeds
  but whose answer cannot be delivered (the sink is orphaned, or
  `wasmos_sys_chan_complete` returns CLOSED because the client closed that
  channel while staying alive) discard-closes the new fd at the backend, on
  the control channel, so the backend keeps no open file nobody holds.
- **`on_drop`.** A dropped client channel cancels (`wasmos_sys_chan_cancel`)
  its records' submissions still waiting in a backend channel's backlog (they
  hold nothing there, so their `CANCELLED` callbacks run at once); those
  records end in that callback, like every record with a submission, never in
  `on_drop` itself. Cancelling a submission already cancelled (an abort that
  came first) changes nothing. A submission the backend already took is left
  to complete; the channel's close acknowledgement waits for it
  (§"Closing").
- **Client state is created by a request, never by an open.** An offer from a
  context that has already ended would otherwise recreate the state its
  hangup released; a channel whose client ended carries no request.

**fs-manager's heap.** fs-manager has its own bump heap from `__heap_base`
that never frees (`fs_manager.c:95-127`). libc's `malloc` also starts at
`__heap_base` (`stdlib.c:58-68`), and `list_t` allocates through `malloc`
(`container_alloc_libc.c`). Growable tables inside fs-manager would therefore
collide with the bump heap. The first step of the fs-manager work moves every
bump allocation to `malloc`/`free` and deletes the bump heap.

**Memory budget.** fs-manager declares `max_memory` 64 MiB (`initial_memory`
stays 256 KiB; the maximum is a ceiling, committed on first touch):
- **Client channel windows: 24 MiB** (`FSMGR_CHAN_WINDOW_BYTES`). fs-manager
  maps each client channel's SQ and CQ, `page_round(64 + sq_bytes) +
  page_round(64 + cq_entries × (32 + inline_bytes))`. Its limits are
  `limit_sq_bytes` 16 KiB, `limit_cq_entries` 64, `limit_inline_bytes` 256,
  `limit_max_request` 4064, `limit_result_bytes` 16 MiB (a result buffer is
  written, never mapped) and `limit_channels` 4 per context: at most 40 KiB a
  channel (614 channels), 20 KiB at libc's params. A process holds one
  channel per event loop that uses files (§"Futures and the Library"), so
  libc's private loop and an application loop together cost 40 KiB.
  `on_open` refuses an open that would pass the budget with `WASMOS_NOMEM`,
  and the libsys file layer fails the call with `ENOMEM`; there is no second
  path. A channel's share returns at `on_unmap`, when its windows are
  unmapped, not at `on_drop`: a closed channel whose acknowledgement waits for
  a request fs-manager still holds (a sysfs stream READ no writer feeds) keeps
  both windows mapped, and keeps its share and its place in `limit_channels`,
  until that request completes. So the budget and the channel limit cover
  every channel that holds windows, closed or not.
  - **The budget sums sizes, not the arena's span.** Windows are placed in
    linear memory at page granularity, and the formal size rises to the
    64 KiB page that holds the highest window's end
    (`warp_linmem_place_phys`, `link.cpp:2523-2526`), so released windows
    leave holes and the span exceeds the sum. A placement that fails
    (`WASMOS_ERR_LINMEM_NO_WINDOW`) fails the open with `WASMOS_NOMEM` as
    well, after the library unmaps whatever of the channel it had placed;
    it is never fatal to fs-manager. The budget is set below the space left
    by the backend windows and the heap so that this is the exception.
  - **Client contexts are capped at 1024** by the notify-grant quota of
    fs-manager's service doorbell (`IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX`, doc
    09 "Grant storage and quota"): the open of a 1025th context fails its
    grant (`IPC_ERR_FULL`) and is answered `WASMOS_NOMEM`, like the budget.
    At libc's params 1024 contexts with one channel each need 20 MiB,
    within the budget; contexts holding two channels each (libc's loop and
    an application loop) fill it at about 600.
- **Backend channel windows: 2 MiB.** fs-manager maps the SQ and CQ it owns
  for each backend channel: 40 KiB for control or data, 28 KiB for a stream
  channel; 16 backends (1.25 MiB) and a full stream pool (448 KiB) need
  1.7 MiB. Backend result buffers are read, never mapped.
- **Heap: the rest, about 36 MiB.** Pending records (about 2.4 KiB for a path
  request with its two paths, a few hundred bytes for an fd request), the
  client table, the library's handle pools and one private record copy per
  scan. The bounds keep the records within it: at most 8 counted requests per
  channel client context (20 MiB for 1024 contexts if all are path requests),
  16 stream READs per context (fd records), and the process manager's
  reserve of 64; a refused plain-IPC `FS_IPC_*` request takes no record. A
  record that cannot be allocated defers a channel record or answers a
  plain-IPC one (an `FSMGR_IPC_*` request's) `WASMOS_NOMEM` (never the
  process manager's), so exhaustion is answered, never fatal. A context
  other than the process manager holds at most one MOUNT or UNMOUNT
  resolving STAT (§"Plain IPC"); contexts are not bounded in number, so for
  those lookups this is the bound. No buffer is
  acquired per request: paths travel in the SQ payloads, where IPC needs a
  path buffer per record (`pending_send_path`, 2 MiB nominal).

Each backend declares `max_memory` above `initial_memory` by its channel
windows, its owner reserve plus the shared pool of 2 (§"What a backend
believes"), at 40 KiB per channel (28 KiB per stream channel), plus 64 KiB of
formal-size rounding PER CHANNEL, plus 128 KiB of heap for the library's
state. The rounding is per channel because nothing keeps a backend's heap from
growing between two opens, so each placement may start above a fresh 64 KiB
boundary; contiguous placement is not assumed:
- FAT: 320 KiB + 5 × (40 + 64) KiB + 128 KiB = 968 KiB, declared 1024 KiB;
- WFS: 512 KiB + 648 KiB, declared 1216 KiB;
- fs-init: 64 KiB + 648 KiB, declared 768 KiB (a `[link]` section of its
  own);
- tmpfs (1 MiB + 648 KiB of 16 MiB) and sysfs (1 MiB + 3 × 104 + 16 × 92 +
  2 × 104 + 128 = 3.1 MiB of 8 MiB) already have room.

The maxima are ceilings, committed only as windows are placed. A placement
that still fails is answered `WASMOS_NOMEM` to the opener, which for
fs-manager marks the backend failed (§"The backend link", "An open that
fails").

### Backends and `FS_BUSY`

Once no client retries, each `FS_BUSY` cause is either capacity, which
the backend now meets by deferring a record, or a real condition, which is a
final error:

| Backend site | Cause | Kind | Resolution |
|---|---|---|---|
| FAT `fat_op_alloc` (`fs_fat.c:1009-1013`, `FAT_MAX_INFLIGHT` 8) | op pool full | capacity | the record is deferred and stays in the SQ; FAT resumes when an op frees |
| WFS, one request at a time | serving | capacity | WFS takes the next record only when idle |
| WFS `wfs_ops.c:40-41`, the child `wasmos_async_start` sites (`wfs_read.c:139`, `wfs_alloc.c`, `wfs_write.c`, `wfs_truncate.c`, `wfs_mount.c`, `wfs_path.c`, `wfs_dir.c`, `wfs_recover.c`, `wfs_sync.c`; 28 in all) | a task record that is neither NEW nor DEAD (`wasmos_async_start` in `src/shared/coroutines/coroutines_wasm.c`); a zeroed record is NEW, so never capacity | invariant | `WASMOS_ERR_FS_INTERNAL` |
| WFS `wfs_txn_begin` (`wfs_journal.c:215-216`) | a transaction already open; with one request at a time only a leaked one | invariant | `WASMOS_ERR_FS_INTERNAL` |
| sysfs snapshots (`fs_sysfs.zig:84-86`, `:692-695`) | open snapshots of rendered leaves | real, per opener | the system-wide table of 64 becomes a growable store with a limit per opener context (64), answered with `WASMOS_ERR_SYSFS_SNAPSHOT_LIMIT`; a context's count falls at its CLOSEs, which fs-manager sends for an ended client |
| sysfs second stream READ (`fs_sysfs.zig:874-878`) | the client sent a READ on a stream with one in flight | real | final `WASMOS_ERR_FS_BUSY` |
| a stream owner's own refusal (`vt_main.c:2061-2063`) | the owner's | owner's | relayed unchanged |
| FAT `fat_dir.c:1297-1298,1318-1319`, tmpfs `fs_tmpfs.zig:719,732` | rename of an open file | real (POSIX `EBUSY`) | final `WASMOS_ERR_FS_BUSY` |
| fs-manager `pending_submit` (`fs_manager.c`), the backend link's submit refusing `WASMOS_ERR_CHAN_RIGHTS_BUSY` | a client target needs a direction (READ or WRITE) the held reborrow of the same client buffer lacks: a request of the other direction in that buffer is outstanding | refusal by least privilege: the reborrow is never widened | final `WASMOS_ERR_FS_BUSY`; `TODO(#1177)` (the kernel cannot hold both directions of one lent buffer without over-granting) |
| fs-manager `pending_submit`, the submit refusing `WASMOS_ERR_CHAN_NOT_ATTACHED` | a client that bypasses its channel library names a target overlapping a range its earlier request still holds | real | final `WASMOS_ERR_FS_BUSY` (§"Reply sinks", "Overlapping targets") |
| fs-manager `handle_mount_req` (on arrival), `fsmgr_mount_place` (after the resolving STAT) | a MOUNT while another mount is being placed | refusal of this MOUNT | `WASMOS_ERR_FS_MOUNT_PENDING`, final for the request (nobody retries it); the TODO above the device manager's `poll_mount_request_async` names it |
| fs-manager `fsmgr_pending_admit` (`FSMGR_COUNT_RESOLVE`), from `handle_mount_req` and `handle_unmount_req` | a MOUNT or UNMOUNT while the same sender's earlier one still resolves its path | per-context bound (`FSMGR_CLIENT_RESOLVES`, §"Plain IPC") | `WASMOS_ERR_FS_MOUNT_PENDING`, final for the request; a later request may succeed |
| fs-manager `fs_manager.c:2167` (`fsmgr_unit_claim`, `FSMGR_UNIT_CAP` full) | the mount-unit table is full | capacity of a fixed table | `WASMOS_NOMEM`, with a `TODO(#N)` to make the table growable |

- **No retry of `FS_BUSY` anywhere.** `FS_BUSY` means "the object is in use"
  and is final. No client and no fs-manager path retries it, and no fs code
  is retryable: `WASMOS_ERR_FS_CLIENT_INFLIGHT`, fs-manager's cap on the
  plain-IPC fs requests of senders other than the process manager, is
  returned by nothing since those requests are refused
  (`WASMOS_ERR_FS_NOT_AUTHORIZED`, §"Plain IPC").
- **Why the backend paces itself.** Capacity reported in
  `FSMGR_IPC_BACKEND_INFO` cannot express it: WFS's limit depends on the
  operation. Deferral needs no report: the backend takes what it can serve.

### Mount and unmount order

Out-of-order completion removes the order today's code relies on (a backend
serving one sender's requests in the order sent), so fs-manager orders mounts
itself:
- **A mount is published only after its mount point exists.** fs-manager sends
  the mount point's MKDIR on the covering backend's control channel and
  places the mount in the routing table, answers `FSMGR_IPC_MOUNT` and fires
  `FSMGR_IPC_MOUNT_WAIT` only when that MKDIR completes (`EXISTS` included).
  No request can observe a mount whose mount point a listing of its parent
  would still miss. A mount whose parent no backend covers yet is published
  at once, and its mount point is made when the parent appears
  (`fsmgr_ensure_mount_points`), as today.
- **An unmount quiesces after the backend's last request.** fs-manager
  refuses an unmount with something standing in the mount
  (`WASMOS_ERR_FS_MOUNT_BUSY`, as today), removes the mount from routing, so
  no later request reaches the backend, and sends the UNMOUNT
  `WASMOS_IPC_SHUTDOWN_REQ` on the control channel once no other request of
  fs-manager's is in flight on any of that backend's channels. Its completion
  (today's `SHUTDOWN_DONE`) or the step deadline ends the unmount; fs-manager
  then closes the channels, and the backend ends itself.

### Every end path

A request ends on exactly one of these, and each ends it once through its sink:
- its backend submission's callback: the completion, `CANCELLED` (after its
  abort or step deadline cancelled the submission), or `CLOSED` /
  `PEER_GONE` when the backend's channels fail;
- `pending_abort` or a mount or unmount step deadline, only when no backend
  submission of the record is outstanding;
- `on_drop` of its client channel, for a submission still in a backend
  channel's backlog;
- for IPC clients, the existing paths.

Orphaned records still end in their callback, writing nothing.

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
- **fs-manager is a channel client of every backend.**
  - Plain IPC on that link is refusable both ways: a full backend queue
    refuses the request for good, and a full reply endpoint drops the answer
    and strands the request.
  - Rejected: one global outstanding bound at fs-manager below the reply
    depth. It caps every backend's concurrency at what one 32-deep endpoint
    holds, and still leaves WFS's queue the IPC queue.
  - Rejected: reserved replies for guest backends plus a per-backend send
    bound. It fixes the answers but keeps the requests refusable and paced by
    queue depth.
  - Rejected: a reply endpoint per backend. Up to 16 backends do not fit a
    select set of 8.
  - The channel answers both directions with one mechanism, and its result
    targets give zero copy.
- **The backend writes the client's target; nothing is staged in
  fs-manager.** The reborrow of the client's grant, counted per (buffer,
  backend), is the existing relay contract (doc 12).
  - Rejected: fs-manager staging buffers lent to the backends. They cost a
    copy of up to 2 MiB per read or write on WFS and FAT, whose DMA lands in
    the client's buffer through the reborrow, and a memory bound of their own
    (global, per backend, per client).
- **Control, data and stream channels per backend, not one.** Requests that
  must never wait behind other senders (the process manager's, and
  fs-manager's own), channel clients' requests, and requests that may never
  complete (stream reads) each get channels of their own, and the backend's
  round-robin scan, whose cursor persists across scans, gives every channel
  its turn.
  - Rejected: the process manager's requests at the head of a shared control
    channel's backlog. The SQ ahead of the backlog is FIFO, so they would
    still wait behind every record queued there.
- **`FS_IPC_*` over plain IPC is the process manager's alone.** A growable
  pending table removes the global bound that kept one sender from filling
  fs-manager behind a backend that holds. Every other client speaks a
  channel, whose pacing bounds it, so a plain-IPC `FS_IPC_*` request from
  anyone else is refused at intake with the final
  `WASMOS_ERR_FS_NOT_AUTHORIZED` and costs no record.
  - Rejected: keeping a per-context cap with a retryable code (it bounded
    plain-IPC senders while the direct clients still spoke plain IPC). With
    every client on a channel, the cap, its code and the backend link's ipc
    channel served nobody but a misbehaving process.
- **A backend trusts the `fs.vfs` holder, not whoever opens a channel.** The
  backend's endpoint is public, so the opener context, the mount owner and
  the channel reserve are tied to the context that holds the name, as sysfs
  already ties the opener.
- **The SQ is the client's queue.** fs-manager defers a record it cannot
  forward rather than copying it into a queue of its own, so a client's
  waiting requests cost fs-manager no memory, and a client waits only behind
  its own requests.
  - Rejected: draining every record into per-client queues. It needs up to
    `cq_entries × max_request` bytes per channel in fs-manager.
- **fs order per non-stream descriptor, nothing else.** Forwarding a
  descriptor's next READ, WRITE or SEEK only after the previous one completed
  keeps POSIX offsets across both hops without imposing order on the channel.
  Stream descriptors stay unordered so a write passes a waiting read.
- **The process manager's fs requests are owed messages.** A kernel client
  cannot run the channel library; an owed message gives its requests the
  hangup guarantee, and bounding its own outstanding requests per endpoint
  keeps fs-manager's answers from meeting a full queue.
- **fs-manager puts a deadline on the process manager's requests** (D-i).
  A place in that bound is freed only by an answer, so the answer must come
  in bounded time even from a backend that is alive and never answers.
  - Rejected: rotating the process manager's reply endpoint when places go
    stale. CLOSEs left by failed jobs never go stale, destroying the old
    endpoint would hang fs-manager's state for the process manager up, and
    each rotation costs a select-set entry.
  - Rejected: reserved replies (#1087) for the answer. The reservation is
    held as long as the request, so it changes nothing for a request that
    never ends.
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

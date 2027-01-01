## Transfer Buffers & DMA

> **Documentation status: Mixed reference and proposal.** Borrow-based DMA and
> driver-owned pinned regions are implemented; IOMMU, non-coherent cache, and
> additional device-DMA work remain deferred.

This document is the authoritative contract for the transfer-buffer subsystem:
the object/owner/borrow capability model, the roles (grantor, borrower/grantee,
mapper), the stateless id-based ABI, the lifecycle rules, and the DMA transfer
model layered on top. The kernel core lives in
`src/kernel/xfer_buffer/xfer_buffer.c` (`src/kernel/include/xfer_buffer.h`); the
wasm ABI is wired in `src/kernel/warp/link.cpp`, except for the three `dma_*`
calls, whose policy decision lives in `src/kernel/hostcall_dma.c`.

---

### The object / owner / borrow model (READ THIS FIRST)

A **transfer buffer is a first-class kernel object** with a stable `buffer_id`.
Userspace holds ids like file descriptors and passes them back over IPC; the
kernel keeps **no per-context "current buffer" state** — every call names its
object/handle by id and is re-resolved. There is exactly one model; the old
"one borrow slot per (kind, context)" singleton is gone.

**Roles** (a single context can be several of these at once, for different objects):

- **Owner** — the context that `acquire`d the object. It holds the object's
  *lifecycle*: it alone `release`s it. Ownership is the answer to "who knows when
  this buffer is truly done?" — for FS reads that's the **application** (it reads
  the result out after the syscall returns), so the app owns.
- **Grantor / lender** — the context that created a particular *(re)borrow*. For a
  top-level `borrow`, the grantor is the owner. For a `reborrow`, the grantor is
  the upstream borrower. **The grantor is the only context that may `unborrow`
  that (re)borrow.**
- **Borrower / grantee** — the context a (re)borrow grants access *to*. It may
  read/write the object (subject to its rights) and may itself `reborrow`
  downstream, but it **never** unborrows a grant it did not create.
- **Mapper** — a driver context that maps a DMA window on a borrow it holds. See
  DMA below; the mapper is always a borrower with `CAP_DMA_BUFFER`.

**The one rule that generates everything else:** *whoever creates a thing is the
only one who tears it down; teardown cascades downstream, never upstream.*

- Owner creates the object → owner `release`s it. `release` is a **transient
  teardown**: it cascade-revokes every outstanding borrow/reborrow in one sweep.
  The owner need not wait for borrowers to unborrow, and a live DMA window on a
  borrow does not hold the release back -- the window keeps the frames it
  covers (see "DMA window ≠ buffer lifecycle").
- Grantor creates a (re)borrow → grantor `unborrow`s it (authorized by
  `xfer_buffer_get_lent`, which checks the caller is the borrow's *lender*). An
  `unborrow` cascade-revokes only the reborrows **downstream** of it — never the
  grant it came from.
- Mapper creates a DMA window → mapper `dma_unmap`s it (authorized by
  `xfer_buffer_dma_unmap_borrow`, which checks the caller is the *borrower*,
  and still resolves the window after a release or a lender's exit revoked
  the borrow under it).

**Rights** are `BUFFER_BORROW_READ (0x1)` / `BUFFER_BORROW_WRITE (0x2)`. A
`reborrow`'s rights must be a subset of the upstream borrow's
(`RIGHTS_AMPLIFICATION` otherwise). A borrower holds at most one active borrow
per object (`ALREADY_BORROWED` otherwise). A relay therefore either reborrows
per request and unborrows each reborrow before the next, or, with several
requests naming one object in flight to the same downstream context, holds one
counted reborrow shared by all of them and unborrows it when the last one is
answered, before it answers its own client (fs-manager's channel library does
the latter; [Process Model and IPC](09-process-and-ipc.md), "Buffer-Borrow
Mechanism"). `BUFFER_BORROW_OFFER (0x4)` is a flag, not a right: it makes the
kernel tell the grantee about the borrow with an owed notice, which is how a
completion channel opens (doc 09, "Borrow offers").

**Kinds:** `BUFFER_KIND_TRANSFER (1)` is generic transferable bulk data;
`BUFFER_KIND_FRAMEBUFFER (2)` is local-only backing (owner-self-borrow only, not
transferable, not reborrowable).

---

### Design Principles

- **Owning a transfer buffer is fd-like; DMA is privileged.** Any real process
  may `acquire`/`borrow`/`reborrow`/`release`/`unborrow` a transfer buffer (moving
  IPC payloads is ordinary). **DMA** — mapping a buffer for a device — is the only
  privileged step and is gated by `CAP_DMA_BUFFER` (`dma_capability_allows` in
  `src/kernel/hostcall_dma.c`). Because only a capability-holding driver can `dma_map`, DMA lives
  **only in drivers**, never in the app or the fs-manager.
- **DMA window ≠ buffer lifecycle.** A DMA mapping is a *transient, operational*
  attachment scoped to a single device access: the driver maps it right before
  programming the device and unmaps it right after the transfer, inside its
  handling of one request. It is the mapper's concern, not the owner's/lender's.
  A borrow **cannot be unborrowed while its DMA is still mapped** — the mapper
  unmaps first. The same holds for a borrow upstream of it: an `unborrow`
  whose cascade would revoke a reborrow with a live window is refused with
  `DMA_MAPPED`.
- **A DMA window holds its frames.** `dma_map_borrow` takes one frame reference
  on every page of the object the mapped range touches, all or none
  (`pfa_try_pin_page`; a frame that cannot take one refuses the map with
  `xfer_buffer.FRAME_REFS`, which the host call answers as `DENY`), and only
  the end of the window drops it. Teardowns that cannot wait -- the owner's
  `release`, the owner's exit, an intermediate lender's exit -- revoke the
  borrow and detach the object from its owner at once: the owner's process is
  reaped and its frame reference goes as usual, never held back by a borrower's
  device. Only the mapped frames outlive it, referenced by the window, and the
  mapper's `dma_unmap_borrow` frees them. A device therefore never transfers
  into frames the allocator handed out again. The pages held this way after
  their owner let go are counted (`xfer_buffer_dma_orphaned_pages`); exposing
  the count is #1051.
- **No placement guarantee.** A TRANSFER object's frames come from
  `pfa_alloc_pages_zeroed` with no physical ceiling. A buffer that lands outside
  the mapper's approved windows fails the map with `RANGE`, and one above
  `0x7FFFFFFF` with `ADDR_TOO_LARGE`.
- **No pool.** Every `acquire` takes a fresh, physically contiguous run of the
  page-rounded size from the frame allocator (`object_alloc_backing`), and
  `release` returns it. `NO_BACKING` therefore means the allocator has no
  contiguous run that large -- fragmentation or leaked frames -- and the
  largest requests fail first; there is no pool to exhaust or enlarge.
- **A fresh buffer reads as zeros.** `acquire` zeroes a TRANSFER object's
  frames once, before the id is returned, so every byte reads as zero until
  someone writes it; no borrow, map or copy clears anything. A FRAMEBUFFER
  object is the firmware framebuffer and is never cleared. An `acquire` that
  fails keeps nothing: frames it took for an object it could not record go
  back to the allocator.
- **Least privilege / deny by default (DMA).** Each DMA grant is bounded by
  direction flags, a maximum byte count, and an approved physical-address window
  list; no DMA without `CAP_DMA_BUFFER` and a matching window.
- **Deterministic teardown.** On process exit, `xfer_buffer_drop_context`
  force-revokes every borrow the context issued or holds, and destroys objects
  it owned; a window another context maps on one of those borrows keeps its
  frames as above. Before any of that -- and before the spawner hears of the
  exit -- the kernel quiesces the PCI function the context's spawn profile
  names (bus mastering, MSI/MSI-X and INTx off; `pci_quiesce_context`), so the
  device cannot write into frames that are about to be recycled. The dying
  context's own windows as mapper end, and their frames are freed, only when
  that quiesce reports a function (`xfer_buffer_dma_release_context`). The
  spawner hears of the exit before that release runs, so a restarted driver
  can be live for the same function while the old windows' frames are still
  referenced -- and, once freed, handed out again while the device's queues
  still name them. What keeps the device off them is the successor's duty to
  reset the device before bus mastering comes back on
  ([Capability and Policy](10-capability-and-policy.md), "Device Quiesce"); a
  driver that turned mastering on over a device it had not reset would let
  stale queue entries reach recycled frames. A
  driver whose profile names no function gets no quiesce
  ([Capability and Policy](10-capability-and-policy.md), "Device Quiesce"), so
  its windows are stranded instead: no context can unmap them and their frames
  stay allocated for good, counted like the orphaned ones (#785).
- **No IOMMU required.** The baseline uses physical addresses directly; a future
  IOMMU backend would return an IOVA from the DMA-map path while keeping the
  driver-facing ABI unchanged.
  TODO: introduce IOVA domain model when VT-d/AMD-Vi support is added.

---

### Stateless id-based ABI (wasm imports, `wasmos` module)

Declared in `abi/generated/c/wasmos_imports.h` (generated from
`abi/hostcalls.yaml`), which `src/libc/include/wasmos/api.h` includes. All return `>= 0` on success
(buffer_id / borrow_id / device address / 0) and a negative PACKED error code on
failure — `WASMOS_ERR_XFER_BUFFER_*` from `abi/errors.yaml`. Ids are issued from
1, so zero is never a valid buffer or borrow id. `xfer_buffer_map` may report a
`WASMOS_ERR_LINMEM_*` code instead: placing the overlay is a linear-memory
operation, and the reason belongs to that domain.

```c
xfer_buffer_acquire(min_size)                 -> buffer_id   // OWNER creates an object
xfer_buffer_borrow(grantee_endpoint, buffer_id, flags) -> borrow_id
                                              // OWNER grants the context owning grantee_endpoint
xfer_buffer_reborrow(grantee_endpoint, borrow_id, flags) -> borrow_id
                                              // a BORROWER sub-grants (rights ⊆ its own)
xfer_buffer_read(buffer_id, ptr, len, off)    // owner OR any grantee with READ
xfer_buffer_write(buffer_id, ptr, len, off)   // owner OR any grantee with WRITE
xfer_buffer_unborrow(borrow_id)               // the (re)borrow's GRANTOR only (get_lent)
xfer_buffer_release(buffer_id)                // OWNER only; cascade-revokes all borrows
xfer_buffer_lent_by(buffer_id, lender_context, flags)
                                              // did lender_context grant the CALLER's borrow,
                                              // with >= flags? (a server checking its client)
xfer_buffer_lent_borrow(buffer_id, lender_context, flags) -> borrow_id
                                              // the same check, answering that borrow's id:
                                              // a relay reborrows exactly the grant it checked
// DMA (driver-only, CAP_DMA_BUFFER):
dma_map_borrow(borrow_id, off, len, dir) -> device_addr   // MAPPER (borrower) maps
dma_sync_borrow(borrow_id, off, len, sync_op)
dma_unmap_borrow(borrow_id)                               // MAPPER unmaps its own window
```

The generic `buffer_*` variants take a leading `kind` arg; the `xfer_buffer_*`
forms above are `BUFFER_KIND_TRANSFER` shorthands. Kernel authority resolvers:
`xfer_buffer_get_owned` (owner), `xfer_buffer_get_lent` (grantor/lender — used by
`unborrow`), `xfer_buffer_get_borrowed` (borrower — used by DMA), `describe`
(owner-or-borrower), `xfer_buffer_copy_out` / `xfer_buffer_copy_in`
(owner-or-borrower with the right, holding the frames for the copy -- used by
read/write; see "Copies"), `xfer_buffer_check_lent` (the
borrower's grant came from a named lender with given rights -- used by
`lent_by`).

A server that is a grantee of many clients' buffers must not act on a buffer id
a client names merely because the server can read or write it: its own grant
is not the client's. It asks `xfer_buffer_lent_by(buffer_id, client_context,
rights)` first. A borrower holds one borrow per object, so the answer names
exactly one edge; owning the object is not holding a borrow on it.

### CPU windows

A CPU window places an object's frames into the caller's linear memory, zero
copy: the CPU counterpart of a DMA mapping. Who touches the pages decides the
call, not who owns the object:

| | CPU (a guest's own loads and stores) | device |
|---|---|---|
| owner | `xfer_buffer_map(buffer_id)` | (owner-side DMA) |
| borrower | `xfer_buffer_map_borrow(borrow_id, flags)` | `dma_map_borrow` |
| borrower, native service | `xfer_buffer_map_borrowed` (driver API) | `dma_map_borrow` |

An owner window is always read/write. A borrow window grants what `flags` asks
for, within the borrow's rights: READ for a read-only window, READ|WRITE for a
writable one. A mapped page is always readable, so even a read-only window needs
the READ right; write-only does not exist.

Unlike a DMA mapping, a window is not left to its mapper to tear down. It lives
only as long as the authority it was mapped under, and the kernel detaches it the
moment that authority ends:

- the mapper unmaps it (`xfer_buffer_unmap`, `xfer_buffer_unmap_borrow`);
- the owner releases the object, or transfers its ownership away;
- the lender unborrows the borrow (or one upstream of it);
- the owner dies, or (for a borrow window) the lender or the borrower does.

Detaching makes the window ordinary linear memory again in every view the runtime
keeps of it: the WARP kernel alias and ring-3 alias (zeroed frames).
Every CPU's TLB is shot down before the detach returns, so no CPU reaches the
object through the window afterwards.

A window detached by anything other than its mapper's own unmap -- a lender's
unborrow or release, a lender's exit, an ownership transfer -- is **revoked**,
not removed. Its range stays reserved in the guest's linear memory, backed by
the zeroed frames of the detach, until the guest unmaps it
(`xfer_buffer_unmap_borrow`, `xfer_buffer_unmap`) or exits. No later window is
placed over a revoked one. A service that kept a client's window offset across
the revoke therefore reads zeros through it, never another client's buffer
placed at the same offset. The owner's own release is its own act, and frees
its window's range together with the object. This is the WASM counterpart of
the native rule below; both leave the holder a range that reads zeros until it
lets go of it.

The object's frames are never freed while a window names them. Each window holds
its own frame reference (`xfer_buffer_cpu_pin`, taken together with the authority
check under the registry lock) and drops it only after the detach. A release
therefore frees the object's backing in two steps: the owner's reference goes at
once, and each window's goes when the window is detached.

Detach is driven from the registry. Every operation that can end a window's
authority -- release, ownership transfer, unborrow, context teardown -- calls the
revoke hook (`xfer_buffer_set_revoke_hook`) with the object's id, after dropping
the registry lock. The hook belongs to the WARP glue (`src/kernel/warp`).
It re-checks every window over that object, in any process, with
`xfer_buffer_cpu_authorized`, and detaches the ones that fail the check. A map
that races a revoke records its window first and runs the same re-check before
it returns, so it cannot keep a window that was revoked while it was being
placed. A dying process's own windows are forgotten before its address space
goes; they die with the address space.

A native service's borrowed mapping follows the same rule with one difference:
the service runs in ring 0, so a page it may still read is never left unmapped.
Its detach maps zeroed frames in place of the object's -- frames reserved
when the mapping was made for a writable mapping, a shared zero page mapped
read-only for a read-only one -- so a revoke allocates nothing and cannot fail,
then drops the object's reference. The service
keeps a valid pointer that reads zeros, never frames the allocator handed out
again.

A native service also learns how large what it mapped is:
`xfer_buffer_borrowed_size(borrow_id)` answers the object's size for any
mapping not yet unmapped, including one whose borrow has ended and now reads
zeros (native ABI 17). A borrowed buffer is the client's, sized by the
client, so a server reads only as far as that answer: a read past the mapping is
a ring-0 fault, not a wrong value.

A native service maps a borrow at most once at a time: `xfer_buffer_unmap_borrowed`
names its mapping by borrow id, so a second `xfer_buffer_map_borrowed` of a
borrow the service already maps is refused (native ABI 19) rather than letting
a short-lived mapping's unmap take down a long-lived one under its user.

A native service acting on a buffer a request names first asks whose it is:
`xfer_buffer_lent_borrow(buffer_id, lender_endpoint, flags)` answers the id of
its borrow on that buffer when the process owning `lender_endpoint` -- the
request's source -- granted it with at least `flags`, and a packed
`XFER_BUFFER.*` code otherwise (native ABI 19, the native form of the host
call of that name on `xfer_buffer_check_lent`). It maps the buffer with that
borrow id. Without the check, any client could name a buffer another client
lent the service and have the service write into it on its behalf.

The process manager, which runs in ring 0 and writes into client buffers
through their kernel alias, does both steps in `pm_lent_region_pin`
(`process_manager_spawn.c`): `xfer_buffer_check_lent` (the requesting client
lent this buffer to PM with the rights the write needs), then
`xfer_buffer_cpu_pin` (a frame reference held until `pm_lent_region_unpin`, so a
release or the client's exit meanwhile cannot recycle the frames under the
copy). `describe` is not that check: it accepts any borrower, which makes PM a
confused deputy for whichever client names another's buffer. Memory PM copies
FROM follows the same rule: a process slot's owned package frames are pinned
(`pfa_pin_pages`) under the lock that finds the slot, and the parse and copy
run after the lock is dropped (`pm_handle_app_asset`).

An owner window's authority is the object's ownership in one ownership epoch:
every transfer starts a new one, so a window mapped before ownership went away
and came back is no longer authorized.

#### Read-only windows

A read-only window is read-only to the three writers of guest memory that run
while it is mapped: guest code, host calls, and the library loader. Each is
held to it as follows; a writer not listed here is not covered.

- **Guest stores.** The guest runs in ring 3 against a read-only user page; a
  store faults and ends the process. In a link set every library instance's
  view of the window is read-only too, so a store from a library's wasm code or
  from the native code of a native-backed library ends the process the same
  way ([Dynamic Libraries](41-dynamic-libraries.md), "WARP: One Instance per
  Module").
- **Host calls.** Host-call bodies write through the kernel alias, which a
  read-only window leaves read-only too. Every range a host call writes is
  declared in `abi/hostcalls.yaml` (an `out` param, with `len:` or a fixed
  `bytes:`), and the generated WARP ring-3 dispatch checks it per call before
  the body runs. A call whose `out` range
  overlaps a read-only window of the caller is answered with
  `WASMOS_ERR_KERNEL_BAD_POINTER`.
- **The library loader.** `dl_load` copies a library's data segments, in the
  kernel, through the library instance's view, to the offsets the segments
  name. Two checks keep that copy inside the data block its caller offers
  (`memory_base`) and the block clear of windows, both before anything is
  copied: a block that overlaps any window of the caller, read-only or
  writable, is answered with `WASMOS_ERR_DL_BAD_REQUEST`, and a library whose
  segments do not lie in its block (an offset other than `global.get
  __memory_base`, or an end past its `MEM_INFO` size) with
  `WASMOS_ERR_DL_DATA_SEGMENT` ([Dynamic Libraries](41-dynamic-libraries.md),
  "dlopen" and "The Link-Set Profile"). A window placed later is placed in the
  window arena, which no block lies in.

### Copies

`xfer_buffer_read` and `xfer_buffer_write` copy between an object and the
caller's linear memory, for the owner or a borrower holding the READ or WRITE
right. Their kernel core is `xfer_buffer_copy_out` / `xfer_buffer_copy_in`
(`xfer_buffer.c`); the library loader's copy of a library image out of a
transfer buffer uses the same core.

The core checks the object, the caller's authority, the right and the range
first, under the registry lock. Only an authorized, non-empty copy then asks
its caller for the kernel side (`xfer_buffer_copy_resolve_t`, called without
the lock): for the WARP host calls that is the kernel alias of the guest range,
which may commit linear memory up to the declared size, so a refused call never
touches guest memory and the range is bounded by the object's size. A zero
length succeeds without resolving anything.

A copy holds the frames it reaches. Under the registry lock again, in one step
with a second authority check, it takes one frame reference on every page of
the object the range touches, all or none (`pfa_try_pin_page`; a page that
cannot take one refuses the copy with `xfer_buffer.FRAME_REFS` and copies
nothing). An authority that ended while the kernel side was resolved refuses
the copy with that check's code. The copy runs after the lock is dropped -- an
access to guest linear memory can take a page fault, and a copy of a whole
object would hold the lock for long -- and the references are dropped when it
ends. A release or an owner exit on another CPU in between revokes the borrow
and drops the owner's reference at once, as always; the frames go back to the
allocator at the copy's drop, so a copy never reads or writes a frame handed
out again. A copy between two aliases of the same frames (the guest range being
a window of the object itself) leaves the overlapping bytes unspecified; only
the caller's own data is affected.

Kernel code that reaches an object's frames through `xfer_buffer_object_phys`
holds no reference by doing so. It does so only for an object nothing else can
end while it looks -- one it owns, whose context does not release it
concurrently -- or under a pin of its own (a CPU window, a DMA mapping, a copy).
One holder does neither: the kernel log writes into the vt's console ring for
as long as it is registered (#949).

The process manager reaches a transfer buffer a request names through the
same core: `pm_client_buffer_read` / `pm_client_buffer_write`
(`src/kernel/process_manager_client_buffer.c`) copy with the requesting
client's context as `context_id`, so PM acts with exactly the authority the
client's own `xfer_buffer_read` / `xfer_buffer_write` would have -- the owner,
or a borrower holding the right -- within the object's own size, never the
default capacity `xfer_buffer_size` reports. A descriptor is copied into PM's
memory before it is checked, so the caller cannot change it between the check
and its use; a reply is staged in PM's memory and copied in.

### Usage examples

**FS read/write relay (app → fs-manager → backend).** The app owns and holds the
lifecycle; fs-manager is a transient borrower that reborrows to the backend.

```
app         acquire(sz)=buf ; borrow(fs.vfs_ep, buf, R|W)=b1
            send FS_IPC_READ_REQ(fd, len, arg2=buf, arg3=b1)   // reuse buf+b1 across chunks
fs-manager  submit READ on the backend's channel, target {buf, upstream_borrow=b1}
  library   reborrow(backend_ep, b1, W)=b2                      // first request naming buf; grantor of b2
backend     read/write(buf, ...)                                // grantee; no borrow, no unborrow
  library   unborrow(b2)                                        // when the last request naming buf ends
app         (repeat...) release(buf)                            // cascade-revokes b1 (and any b2)
```

Rules exercised: app owns + reuses one grant (never re-grants per chunk — that
would hit `ALREADY_BORROWED`); fs-manager's channel library holds one COUNTED
reborrow per (buffer, backend), shared by every request naming the buffer, and
unborrows it before the last one's callback answers the app (doc 09,
"Buffer-Borrow Mechanism"; [Completion Channels](33-completion-ports.md),
"Zero copy"), where a relay with one request at a time reborrows and unborrows
per request; a target of at most the channel's `inline_bytes` takes no reborrow
at all, its result copied in through b1; the app's `release` is the whole-tree
teardown; the backend never unborrows.

**Disk read straight into the app's buffer (backend → block server).** A
filesystem backend extends the same chain one hop for the length of one READ,
so the block server lands whole sectors in the app's buffer itself:

```
backend       reborrow(block_ep, b2, W)=b3                      // grantor of b3
              BLOCK_IPC_READ_REQ{dst_kind=XFER_BUFFER, dst_buffer_id=buf,
                                 dst_borrow_id=b3, dst_offset, sector_count}
block server  dma_map_borrow(b3, ...) ; device writes ; unmap   // mapper, per transfer
backend       unborrow(b3)                                      // at the READ's end
```

A transfer buffer is one physically contiguous allocation, so a run is one DMA
range; a run carries at most `WASMOS_BLOCK_ZC_MAX_SECTORS` (64 KiB), and a
server may move fewer and report the count. A backend makes each run as long as
the disk holds the file contiguously: fs-wfs a whole extent, fs-fat every
cluster the chain continues with the next one on disk. A mapping is also bounded by the
server's `dma.buffer` budget, which `capability_dma_max_bytes` treats as its
largest single transfer, so a block driver declares at least 16 pages. fs-fat
(`fat_read_direct_arm`) and fs-wfs (`wfs_block_direct_arm`) both extend the
chain this way, and both re-lend the grant to a restarted server before
resending a held read. fs-wfs treats a refused destination as refusing only
that, and reads the same blocks through its staging buffer instead.

**A block request names only a transfer buffer.** `BLOCK_DST_XFER_BUFFER` is the
one destination kind; the retired kind 0 (a destination named by physical
address) is refused with `block_dev.DESTINATION_KIND`. A block server acting on
a request resolves its own borrow with `xfer_buffer_lent_borrow(dst_buffer_id,
sender's context, right)` -- WRITE to land a read, READ to take a write from --
and refuses with `block_dev.NOT_LENT` when the sender did not lend it; the
`dst_borrow_id` a request carries is never used to map, since a client could
name another client's grant to the same server. A client that stages through
its own memory (fs-fat, fs-wfs, the partition and volume managers, blkinfo,
fsck.wfs, mkfs.wfs) owns a staging transfer buffer and lends it to its server
like any other destination. A server that cannot map the grant for DMA stages
through a region it owns (virtio-blk: `region_alloc`) or moves the data by PIO
(ATA), copying to or from the transfer buffer by its object id; the device is
never pointed at memory the request merely names.

A per-process block buffer (`block_buffer_phys`) is its owner's alone:
`block_buffer_copy` and `block_buffer_write` act only on the caller's own
buffer and answer `block.NOT_OWNER` for any other address, so a physical
address learned from another process grants nothing.

**Requests to the process manager, owner + kernel copy.** For spawn paths,
service-register and subscription descriptors and the class-lookup result the
*kernel* (PM) copies to or from the caller's buffer with the caller's own
authority (`pm_client_buffer_read` / `pm_client_buffer_write`, see "Copies") --
no grant needed. The owner just `acquire` → write the request → send
`buffer_id` → read any reply → `release`. Whether these requests should also
take a grant to PM is #1071.

**Disk DMA (driver, transient window).** Only the driver may map:

```
backend(fat_fs/ata)  b2 already granted (R|W) by fs-manager
                     dma_map_borrow(b2, off, len, dir)=device_addr   // CAP_DMA_BUFFER
                     program device ; wait for completion
                     dma_sync_borrow / dma_unmap_borrow(b2)          // mapper unmaps its window
                     reply
fs-manager           unborrow(b2)                                    // DMA already gone
```

A borrow can't be unborrowed while its DMA is mapped, nor can a borrow upstream
of it, so the mapper must unmap before its lender tears the borrow down. An
owner that releases, or a client that exits, mid-transfer does not wait: the
window keeps the frames it covers until the mapper's unmap frees them.

---

### Constants

Defined in `src/drivers/include/wasmos_driver_abi.h`:

```c
/* Direction flags (bitfield) */
WASMOS_DMA_DIR_TO_DEVICE   = 1 << 0   // driver → device
WASMOS_DMA_DIR_FROM_DEVICE = 1 << 1   // device → driver
WASMOS_DMA_DIR_BIDIR       = 3        // both directions

/* Status codes returned by DMA hostcalls. Packed (domain, code) values from
 * abi/errors.yaml, generated into abi/generated/c/wasmos_status.h; the DMA
 * domain is 15, so the codes are large negatives, not -1..-4. */
WASMOS_ERR_NONE             =       0
WASMOS_ERR_DMA_DENY         = -983041   // capability check failed
WASMOS_ERR_DMA_INVALID      = -983042   // bad argument / wrong state
WASMOS_ERR_DMA_RANGE        = -983043   // out-of-window or oversize
WASMOS_ERR_DMA_UNAVAILABLE  = -983044   // no mapping slot or backing available
WASMOS_ERR_DMA_ADDR_TOO_LARGE = -983045 // mapped, but the device address does not
                                        // fit the signed 32-bit return channel

/* Sync operations */
WASMOS_DMA_SYNC_TO_DEVICE   = 1
WASMOS_DMA_SYNC_FROM_DEVICE = 2
WASMOS_DMA_SYNC_BIDIR       = 3

/* cache_policy of region_alloc; only WB is accepted */
WASMOS_REGION_CACHE_WB = 0
WASMOS_REGION_CACHE_WC = 1

/* IPC opcodes (PROC namespace, 0x230–0x2BF). Declared in abi/opcodes.yaml only:
 * nothing sends or handles them, and drivers use the host calls below. */
PROC_IPC_DMA_MAP_BORROW_REQ   = 0x230
PROC_IPC_DMA_SYNC_BORROW_REQ  = 0x231
PROC_IPC_DMA_UNMAP_BORROW_REQ = 0x232
PROC_IPC_DMA_BORROW_RESP      = 0x2B0
PROC_IPC_DMA_BORROW_ERROR     = 0x2BF
```

Buffer kind and grant constants, defined in `src/libc/include/wasmos/api.h`:

```c
WASMOS_BUFFER_KIND_XFER   = 1
WASMOS_BUFFER_GRANT_READ  = 0x1
WASMOS_BUFFER_GRANT_WRITE = 0x2
```

Kernel constants (`src/kernel/include/xfer_buffer.h`,
`src/kernel/xfer_buffer/xfer_buffer.c`, `process_manager_internal.h`):

```c
BUFFER_KIND_TRANSFER    = 1u
BUFFER_KIND_FRAMEBUFFER = 2u
BUFFER_BORROW_READ      = 0x1u
BUFFER_BORROW_WRITE     = 0x2u
XFER_TRANSFER_CAPACITY  = 2 MiB    // what xfer_buffer_size() reports
XFER_TRANSFER_MAX_SIZE  = 16 MiB   // largest single object
PM_XFER_BUFFER_SIZE     = 2 MiB    // the process manager's own buffer
```

Limits, defined in `src/kernel/include/process_manager_internal.h`,
`src/kernel/include/capability.h`, and `src/kernel/include/hostcall_dma.h`:

```c
PM_DMA_WINDOW_LIMIT         = 16u   // per spawn profile
CAPABILITY_DMA_WINDOW_LIMIT = 16u   // per capability context
DMA_REGION_MAX_PAGES        = 1024u // per region_alloc call (4 MiB)
```

---

### Data Structures

#### `wasmos_dma_window_t` (`wasmos_driver_abi.h`)

A single approved physical-address range:

```c
typedef struct __attribute__((packed)) {
    uint64_t base;
    uint64_t length;
} wasmos_dma_window_t;
```

#### `wasmos_spawn_dma_caps_t` / `wasmos_spawn_caps_v2_t` (`wasmos_driver_abi.h`)

Spawn-time capability payload carrying DMA grants:

```c
typedef struct __attribute__((packed)) {
    uint32_t direction_flags;
    uint32_t max_bytes;
    uint32_t window_count;
    uint32_t pci_function;           // bdf, with DEVMGR_CAP_PCI_FUNCTION
} wasmos_spawn_dma_caps_t;

typedef struct __attribute__((packed)) {
    uint32_t cap_flags;
    uint16_t region_count;
    uint16_t irq_count;
    wasmos_spawn_dma_caps_t dma;
    /* wasmos_region_grant_t regions[region_count];
     * wasmos_dma_window_t windows[dma.window_count];
     * uint32_t irqs[irq_count]; */
} wasmos_spawn_caps_v2_t;

#define WASMOS_SPAWN_CAPS_V2_SIZE(region_count, window_count, irq_count) /* header + tails */
```

The tails are packed at their USED counts: each array starts directly after
the last used element of the one before it, and the reader locates them from
the header's counts. `pm_caps_from_v2` refuses a payload whose size is not
exactly `WASMOS_SPAWN_CAPS_V2_SIZE` of those counts, and a writer that copies a
fixed-capacity array (`pm_spawn_caps_t`'s) in place of its used prefix puts
every later array at the wrong offset.

#### `pm_spawn_caps_t` (`process_manager_internal.h`)

Kernel's parsed representation of a driver's spawn capability profile:

```c
typedef struct {
    uint8_t  valid;
    uint32_t cap_flags;
    uint32_t region_count;
    wasmos_region_grant_t regions[WASMOS_REGION_LIMIT];
    uint32_t irq_count;
    uint32_t irqs[WASMOS_IRQ_GRANT_LIMIT];
    uint32_t dma_direction_flags;
    uint32_t dma_max_bytes;
    uint32_t dma_window_count;
    wasmos_dma_window_t dma_windows[PM_DMA_WINDOW_LIMIT];
    uint16_t pci_function;           // bdf, valid with DEVMGR_CAP_PCI_FUNCTION
} pm_spawn_caps_t;
```

#### xfer-buffer Registry Objects

The xfer-buffer registry (`src/kernel/xfer_buffer/xfer_buffer.c`) is a single,
spinlock-guarded (`g_xfer_lock`) store of buffer objects. There is no
per-context "slot" and no one-borrow-per-context limit; objects and borrows are
independent handles keyed by stateless ids. The relevant descriptors
(`src/kernel/include/xfer_buffer.h`) are:

```c
typedef struct {
    uint32_t kind;
    uint32_t buffer_id;
    uint32_t size_bytes;
} xfer_buffer_t;

typedef struct {
    xfer_buffer_t buffer;
    uint32_t owner_context_id;
} xfer_buffer_owner_t;

typedef struct {
    xfer_buffer_t buffer;
    uint32_t lender_context_id;
    uint32_t borrower_context_id;
    uint32_t flags;                  // BUFFER_BORROW_*
    uint32_t borrow_id;
} xfer_buffer_borrow_t;

typedef struct {
    xfer_buffer_t buffer;
    uint32_t owner_context_id;
    uint32_t borrow_id;
    uint32_t offset;
    uint32_t length;
    uint32_t direction_flags;        // WASMOS_DMA_DIR_*
    uint64_t device_addr;
    uint32_t generation;             // this borrow mapping among the borrow's mappings; 0 = owner
    uint8_t attached_via_borrow;
    uint8_t active;
} xfer_buffer_dma_mapping_t;

typedef struct {                     // xfer_buffer_cpu_pin's answer
    uint64_t phys_base;
    uint32_t size_bytes;
    uint32_t rights;
    uint32_t owner_epoch;
} xfer_buffer_cpu_window_t;
```

Each object is owned by one context (identified by `buffer_id`); borrow edges
form a tree rooted at the owner (a borrower may `reborrow` downstream). DMA state
lives on an `xfer_buffer_dma_mapping_t` attached to an owner or a borrow, not on
a context slot.

---

### Capability Enforcement

Defined in `src/kernel/include/capability.h` and
`src/kernel/capability.c`. The kernel's per-context DMA state is:

```c
// within capability_context_state_t
uint32_t dma_direction_flags;
uint32_t dma_max_bytes;
uint64_t dma_pinned_bytes;
uint32_t dma_window_count;
wasmos_dma_window_t dma_windows[CAPABILITY_DMA_WINDOW_LIMIT];
```

Three capability checks are performed at every DMA map call. Each also needs a
configured spawn profile:

| Check     | Function                                                 | Logic                                                                      |
|-----------|----------------------------------------------------------|----------------------------------------------------------------------------|
| Direction | `capability_dma_direction_allowed(ctx, direction_flags)` | `(ctx->dma_direction_flags & direction_flags) == direction_flags`          |
| Window    | `capability_dma_range_allowed(ctx, base, length)`        | `base >= w.base && base+length <= w.base+w.length` for at least one window |
| Size      | `capability_dma_max_bytes(ctx)`                          | `length <= ctx->dma_max_bytes`                                             |

The capability kind `CAP_DMA_BUFFER = 3` must be present in the calling
context's capability flags (`capability_has`). Any missing capability
returns `WASMOS_ERR_DMA_DENY`.

`dma_max_bytes` also bounds the total of a driver's own regions:
`capability_dma_charge` adds each `region_alloc` to `dma_pinned_bytes` and
refuses one that would pass the limit. Borrow mappings are not charged.

---

### Hostcall API

Declared in `abi/generated/c/wasmos_imports.h`, which
`src/libc/include/wasmos/api.h` includes. All three functions are Wasm
imports under the `"wasmos"` module namespace.

The decision is implemented once, in `src/kernel/hostcall_dma.c`
(`src/kernel/include/hostcall_dma.h`), and the runtime shim only marshals into
it: `src/kernel/warp/link_dma.cpp` narrows WARP's widened i32 arguments. It is a
translation unit separate from the monolithic `link.cpp` so
`tests/unit/test_hostcall_dma.cpp` can drive it.

Arguments are validated as signed. WARP widens each wasm i32 to `uint32_t`
before the call, so a negative handle arrives above `INT32_MAX`; the shared
entry points take `int32_t` and re-check the sign, making a malformed handle
`WASMOS_ERR_DMA_INVALID`. The caller's context is resolved
from the current process and never accepted as an argument.

#### `wasmos_dma_map_borrow`

```c
// generated declaration — id-based: the MAPPER names its own borrow by borrow_id.
extern int32_t wasmos_dma_map_borrow(
    int32_t borrow_id,
    int32_t offset,
    int32_t length,
    int32_t direction_flags)
    WASMOS_WASM_IMPORT("wasmos", "dma_map_borrow");
```

Returns the physical device address (a non-negative `int32_t`) on
success, or a `WASMOS_ERR_DMA_*` error on failure.

Validation sequence (in order):

1. `borrow_id > 0`, `offset >= 0`, `length > 0`, `direction_flags > 0` →
   `WASMOS_ERR_DMA_INVALID` if any fail.
2. Caller has `CAP_DMA_BUFFER` (`policy_authorize(ctx,
   POLICY_ACTION_DMA_BUFFER, 0)`) → `WASMOS_ERR_DMA_DENY` if absent.
3. `xfer_buffer_get_borrowed(borrow_id, caller_ctx, &borrow, NULL)` — the caller
   must be the borrow's **borrower** (mapper) → `DENY` otherwise. No mapping is
   requested here: none exists yet, step 6 creates it.
4. `capability_dma_direction_allowed(ctx, direction_flags)` → `DENY`. This is the
   CONTEXT's granted directions, which is a separate question from the borrow's
   rights: the lender does not know what the borrower's manifest declared. The
   direction ⊆ borrow-rights half is enforced by `xfer_buffer_dma_map_borrow` in
   step 6.
5. `length <= dma_max_bytes` → `WASMOS_ERR_DMA_RANGE`, also when the limit is 0.
6. `xfer_buffer_dma_map_borrow` (range validation + phys computation) →
   `WASMOS_ERR_DMA_DENY` on failure.
7. `capability_dma_range_allowed(ctx, device_addr, length)` → `WASMOS_ERR_DMA_RANGE`.
8. `device_addr <= 0x7FFFFFFF` (must fit in positive signed 32-bit,
   `hostcall_value_check`) → `WASMOS_ERR_DMA_ADDR_TOO_LARGE`.

Steps 7 and 8 tear the mapping down before returning: a refused call must not
leave the device holding a live window.

#### `wasmos_dma_sync_borrow`

```c
extern int32_t wasmos_dma_sync_borrow(
    int32_t borrow_id,
    int32_t offset,
    int32_t length,
    int32_t sync_op)
    WASMOS_WASM_IMPORT("wasmos", "dma_sync_borrow");
```

Valid `sync_op` values: `WASMOS_DMA_SYNC_TO_DEVICE`, `FROM_DEVICE`,
`BIDIR`. Returns `WASMOS_ERR_NONE`, `WASMOS_ERR_DMA_INVALID` for a bad argument, or
`WASMOS_ERR_DMA_DENY` for a missing capability, a borrow the caller does not hold,
an inactive mapping, or a range outside it.

The kernel calls `xfer_buffer_dma_sync`. Cache
maintenance is a no-op (x86_64, and aarch64 on QEMU `virt`, whose PCIe DMA is
cache-coherent); the call still enforces that a mapping is
active and that the requested range falls within `dma_length`.

#### `wasmos_dma_unmap_borrow`

```c
extern int32_t wasmos_dma_unmap_borrow(int32_t borrow_id)
    WASMOS_WASM_IMPORT("wasmos", "dma_unmap_borrow");
```

Returns `WASMOS_ERR_NONE`, `WASMOS_ERR_DMA_INVALID` for a bad `borrow_id`, or
`WASMOS_ERR_DMA_DENY` for a missing capability, a borrow the caller does not
hold, or no live mapping on it. Ends the mapping and drops its frame reference
without releasing the borrow itself. The kernel calls
`xfer_buffer_dma_unmap_borrow`, which resolves the mapping by `borrow_id` even
after a release or a lender's exit revoked the borrow under it, so this is the
call that frees frames whose owner already let go.

---

### Kernel xfer-buffer DMA Layer

Implemented in `src/kernel/xfer_buffer/xfer_buffer.c`; declared in
`src/kernel/include/xfer_buffer.h`. All calls run under the registry
spinlock (`g_xfer_lock`).

#### `xfer_buffer_dma_map_owned` / `xfer_buffer_dma_map_borrow`

```c
int xfer_buffer_dma_map_owned(const xfer_buffer_owner_t *owner,
                              uint32_t offset, uint32_t length,
                              uint32_t direction_flags,
                              xfer_buffer_dma_mapping_t *out_mapping);
int xfer_buffer_dma_map_borrow(const xfer_buffer_borrow_t *borrow,
                               uint32_t offset, uint32_t length,
                               uint32_t direction_flags,
                               xfer_buffer_dma_mapping_t *out_mapping);
```

DMA is attached to a resolved handle — an owner (owner-initiated) or a borrow
(borrower-initiated, resolved by `borrow_id` via `xfer_buffer_get_borrowed`) —
not to a `(kind, context)` slot. Preconditions: the handle is valid, no mapping
is already active on it, and `offset + length <= object size`
(page-rounded at acquire; framebuffer size from boot-info). On success the
mapping records direction/offset/length and the device address
(`object phys + offset`). A borrow mapping of a TRANSFER object also takes one
frame reference on every page the range touches, which only the end of the
mapping drops.

#### `xfer_buffer_dma_sync`

Validates the mapping is active and the requested offset+length falls within the
originally mapped range. The sync operation itself is a no-op on x86 (no
explicit cache flush required).

#### `xfer_buffer_dma_unmap` / `xfer_buffer_dma_unmap_borrow`

End a mapping: `xfer_buffer_dma_unmap` by the mapping a map returned,
`xfer_buffer_dma_unmap_borrow(borrow_id, context)` by borrow id for the
borrower's context (the `dma_unmap_borrow` host call). A borrow mapping's
frame reference is dropped, which frees frames whose owner already released
the object. Neither releases the borrow or the object; those are released via
`xfer_buffer_unborrow` / `xfer_buffer_release`. What an active mapping does to
teardown depends on where it sits:

- `unborrow` of a borrow whose own mapping is active, or of one upstream of a
  reborrow whose mapping is active, is refused
  (`WASMOS_ERR_XFER_BUFFER_DMA_MAPPED`).
- `release` is refused (`WASMOS_ERR_XFER_BUFFER_DMA_MAPPED`) while the owner's own
  mapping is active. A mapping attached to a borrow does not refuse it: the
  release revokes the borrow, and the mapping lives on with its frame
  reference until its mapper unmaps it.
- An owner's or lender's exit revokes the same way. The mapper's own exit ends
  its mappings and drops their references only when `pci_quiesce_context`
  reported its function quiesced (`xfer_buffer_dma_release_context`, called by
  the reap before `xfer_buffer_drop_context`); otherwise `drop_context` strands
  them and their frames stay allocated (#785).
- `xfer_buffer_dma_orphaned_pages` counts the pages borrow mappings hold after
  their owner let go, and those of stranded mappings.

---

### DMA Lifecycle State Machine

A borrow held by the mapper progresses through these DMA states (the borrow
itself is created owner-side via `xfer_buffer_borrow`, which hands the mapper a
`borrow_id`):

```
BORROWED ──[wasmos_dma_map_borrow]──► DMA_MAPPED
  │                                       │
  │   DMA_MAPPED ──[wasmos_dma_sync_borrow]──► DMA_MAPPED
  │              (TO_DEVICE before hardware, FROM_DEVICE after)
  │                                       │
  │   DMA_MAPPED ──[wasmos_dma_unmap_borrow]──► BORROWED
  │
BORROWED ──[owner xfer_buffer_release / grantor xfer_buffer_unborrow]──► gone
```

Constraints:
- Unborrowing a borrow whose own mapping is active, or one upstream of it, is
  refused; a release or an owner's or lender's exit revokes the borrow, and the
  mapping outlives it with its frames until the mapper unmaps (see the DMA
  layer above).
- On process exit, `xfer_buffer_drop_context` force-revokes the context's
  borrows and owned objects. Its own mappings end with their frames freed only
  after its device is quiesced; otherwise they are stranded with their frames.
- A new spawn receives fresh registry state with no residual mappings
  from a previous driver instance.

---

### Driver-Owned DMA Regions

The borrow-based model above maps a *peer's transient* buffer. Some devices
need the opposite: memory the driver **owns and pins for its whole lifetime**,
which the device DMAs to/from continuously. The canonical case is **virtqueue
rings** (see [Networking](22-networking-virtio-net-and-stack.md)), but the same
primitive generalizes to block-DMA staging and framebuffer/scanout regions.

This is implemented as the `region_alloc` hostcall
(`warp_region_alloc` in `src/kernel/warp/link.cpp`) and as `dma_region_alloc`
in the native driver API (`src/kernel/native_driver.c`). Both take their
frames from `dma_region_reserve` (`src/kernel/hostcall_dma.c`), which owns the
gate -- frames below 2 GiB, `CAP_DMA_BUFFER`, an approved window, the page
budget -- and zero-fills a granted run, so every runtime's driver starts from
zeros; the allocators differ only in how they map the frames. Its refusals are
`INVALID` (no pages, more than `DMA_REGION_MAX_PAGES`, or a `cache_policy` other
than write-back), `DENY` (no capability), `UNAVAILABLE` (no frames), and `RANGE`
(outside the window or over budget). WARP performs a real
linear-memory page remap onto the allocated physical run. The
allocation is gated by `CAP_DMA_BUFFER` plus the caller's approved DMA window.
The remaining design context below is retained as rationale.

Such memory cannot come from the driver's WASM linear memory: linmem pages are
not guaranteed physically contiguous, and the WARP linmem base is not
page-aligned. It must instead be a **kernel-reserved physical
region**. The building blocks:

- `pfa_alloc_pages_below(pages, limit)` (`src/kernel/physmem.c`) — returns a
  **contiguous, page-aligned** physical run below a ceiling (use the low-2GB
  limit so the legacy virtqueue PFN register and the signed-32-bit
  `device_addr` contract hold).
- `pfa_pin_pages(base, pages)` (`src/kernel/physmem.c`) — adds a reference to the
  run. `dma_region_reserve` does not pin; the WARP mapping takes its own reference
  when it is placed.
- `wasmos_phys_map(phys_lo, phys_hi, size)` (`src/kernel/warp/link.cpp`) — maps firmware ACPI table memory into the
  caller's linear memory at an offset the kernel picks in the pinned arena;
  gated by `mmio.map`, and refuses RAM and device memory. It is not a DMA
  primitive.

The surface is a thin allocator that composes these under the `CAP_DMA_BUFFER`
gate plus the driver's approved DMA window, returning both a linmem pointer and
a stable physical address:

```c
/* returns the wasm linmem offset of the mapped region (>= 0), or a negative
 * WASMOS_ERR_DMA_* ; writes the u64 physical base to *out_phys. */
int32_t wasmos_region_alloc(int32_t pages, int32_t cache_policy, uint64_t *out_phys);
```

The mapping is a real page remap (via the same pinned-base linmem window
machinery as the overlay mapper, factored into `warp_linmem_place_phys`), so the
driver's writes land in the exact physical pages the device DMAs from — not a
copy. The backing run is `pfa_alloc_pages_below(pages, 2 GiB)`,
and `capability_dma_range_allowed` is enforced on the allocation just like on
borrow mappings.

Design notes:

- **Region object, not just a buffer.** The handle should carry
  `{ backing: alloc | mmio, phys, pages, pinned, cache_policy, dma_capable,
  shareable }` so the same abstraction covers allocated DMA regions,
  fixed-MMIO ranges (framebuffer, mapped via `framebuffer_map` on a
  firmware-given address rather than `pfa_alloc`), and shared regions.
- **Cache policy is a first-class attribute.** DMA rings on x86 are cached and
  hardware-coherent (write-back, only compiler/memory barriers needed);
  framebuffers want write-combining. A single allocator must set the correct
  PAT/PTE attributes per region.
- **`block_buffer_phys` is the existing precedent** for handing a driver a
  fixed low-physical DMA buffer (`src/kernel/warp/link.cpp`); the region
  allocator generalizes it rather than replacing the borrow path. Both are
  their owner's alone: no process reaches another's block buffer or region.
- **Keep the guards.** `capability_dma_range_allowed` and the low-2GB clamp
  must apply to allocated regions exactly as they do to borrow mappings — a
  general "give me physical memory" primitive without capability gating is a
  DMA-anywhere hole.
- **Scope.** The current `region_alloc` is a one-shot pinned reservation (no
  free/reuse), sufficient for a fixed set of devices; a real region lifecycle
  (free, refcount, revoke) and write-combining cache policy are follow-ons.
  `virtio-net` uses `region_alloc` for virtqueue rings and packet pools (see
  Networking Phase 1). Region free/revoke and write-combining PAT support
  remain future work.

---

### ATA Storage Integration

The ATA driver (`src/drivers/block/ata/ata.c`) reads by bus-master DMA where
the controller and the mapping allow it, and by PIO otherwise. Writes and
IDENTIFY always use PIO (the driver issues no WRITE DMA; TODO(#981)).

- **Bring-up** (`ata_dma_setup`). The bus-master register window must have
  been granted, and the driver's own per-process block buffer
  (`block_buffer_phys`, a pinned low-physical page) holds the PRD table. Only
  the driver can write it -- `block_buffer_write` refuses any buffer but the
  caller's own -- so no other process can redirect the engine. If either is
  missing, the driver stays on PIO and logs `[ata] no bus-master window; PIO
  only` or `[ata] no prd table backing; PIO only`.
- **Authority.** A transfer names a transfer buffer and nothing else; any other
  destination kind is refused with `block_dev.DESTINATION_KIND`. The borrow the
  driver acts with is the one `xfer_buffer_lent_borrow` resolves for the
  request's sender (WRITE for a read, READ for a write), else
  `block_dev.NOT_LENT`.
- **Zero-copy read** (`ata_read_zc_dma`). The resolved borrow is read straight
  into the client's pages: `dma_map_borrow(borrow, dst_offset, bytes,
  FROM_DEVICE)` yields the device address, `ata_build_prd` describes it
  (splitting at 64 KiB), READ DMA runs, and then `dma_sync_borrow(FROM_DEVICE)`
  and `dma_unmap_borrow` follow. They run on the failure path too, because the
  controller may have written part of the range. The CPU never touches the
  sectors. This is the borrower-side DMA lifecycle above, scoped to one
  request: the mapper maps right before programming the device and unmaps
  right after.
- **Fallback.** A controller without bus mastering and a refused mapping each
  fall back to PIO, which copies each sector into (or, for a write, out of) the
  client's transfer buffer by its object id.

Markers: `[ata] bus-master DMA active` (first DMA transfer), `[ata] zero-copy
reads: direct DMA into client buffer` (first zero-copy read), `[ata] reads:
staged copy into client buffer` (first PIO fallback).

---

### Structural Invariants

1. **CAP_DMA_BUFFER is the gate.** `wasmos_dma_map_borrow` checks this
   capability right after the arguments, before any borrow state. A driver spawned without it always
   gets `WASMOS_ERR_DMA_DENY` regardless of borrow state.

2. **One mapping per borrow at a time.** `xfer_buffer_dma_map_borrow`
   rejects a second map call while the borrow's mapping is active. The driver must
   call `dma_unmap_borrow` before re-mapping the same borrow.

3. **Window check is at map time, not sync time.** The physical address
   range is validated against `capability_dma_range_allowed` once during
   `dma_map_borrow`. Subsequent sync calls verify only that the range
   falls within the already-mapped `dma_length`.

4. **Sync is a no-op.** `xfer_buffer_dma_sync` enforces
   state/range semantics but does not issue cache maintenance instructions.
   This is correct for coherent DMA: x86_64, and aarch64 on QEMU `virt`, whose
   PCIe devices snoop the CPU caches. A non-coherent aarch64 platform would
   need explicit clean/invalidate here.
   TODO: add explicit flush hooks when targeting a non-coherent platform.

5. **PIO is the fallback, not the path.** ATA reads use bus-master DMA into
   the client's borrowed pages, and fall back to PIO only where DMA cannot be
   used (see "ATA Storage Integration"). Writes are PIO.

6. **No framebuffer DMA integration.** The framebuffer buffer kind
   (`BUFFER_KIND_FRAMEBUFFER = 2`) can be mapped through
   `xfer_buffer_dma_map_owned`, but no driver calls the DMA hostcalls for
   framebuffer transfers.

//! partition_manager.zig — publishes each partition of a disk as a block device.
//!
//! What it is
//! ----------
//! A `block` class CLIENT of every disk, and a `block` class PROVIDER of every
//! partition on them. A filesystem driver mounted on a partition cannot tell it
//! from a whole disk: same class, same descriptor, same transfer protocol. That
//! is the entire design — partitions become devices, so nothing downstream needs
//! to learn what a partition is.
//!
//! Why a driver and not a service
//! ------------------------------
//! It touches no hardware, yet it ships as `kind = "driver"`. `kind` sets the
//! scheduler band (SCHED_PRIO_DRIVER above SCHED_PRIO_SERVICE) and this sits IN
//! the block I/O path, underneath filesystem drivers that are themselves in the
//! driver band. A service-band proxy there would be a priority inversion in the
//! storage path. See docs/architecture/36 §2.
//!
//! One endpoint, not a fan-out
//! ---------------------------
//! An earlier design gave this one endpoint per disk downstream and one per
//! partition upstream, because a transfer request could not say which device it
//! meant and backends inferred it from the sender. Both halves of that are gone:
//! wasmos_block_request_t names its `target`, and the ATA driver no longer binds
//! a client endpoint to a drive. So every partition is served on the ONE endpoint
//! the async runtime owns, and every disk is reached from it, with the target
//! field doing the work an endpoint used to do.
//!
//! Discovery
//! ---------
//! The `block` class is SUBSCRIBED to, not enumerated. Enumeration alone answers
//! "which disks exist now", and a driver that registers later — virtio-blk
//! negotiates a PCI device, claims an MSI-X vector and sets up a virtqueue
//! before it publishes anything — is then invisible for the rest of the boot,
//! table and all. Bring-up subscribes first and enumerates second, so nothing
//! falls between the two, and an arrival for a disk already in the table is
//! dropped.
//!
//! Every partition published here registers under that same class, so our own
//! registrations come back as arrivals. They are dropped by endpoint: probing
//! one would send IDENTIFY to ourselves and wait for a reply only our own
//! message loop could produce.
//!
//! Probing
//! -------
//! A probe is synchronous, like fs_fat's: nothing can be published until the
//! disk has been described and its table read. Per disk: IDENTIFY, then LBA 1
//! for a GPT header, then LBA 0 for an MBR, then nothing. A disk with no table
//! publishes no partitions and is left alone — its own class instance already
//! serves it, which is what keeps partition tables optional.
//!
//! Because it blocks, a probe runs on the ROOT task rather than in the message
//! handler that learned of the disk: a handler that blocks stalls the loop it
//! was dispatched from. The handler queues the arrival and wakes the root.
//!
//! Forwarding
//! ----------
//! A transfer for a partition is the client's own request with `lba` rebased onto
//! the partition's window and `sector_count` clamped to it. The backing device
//! still writes the CLIENT's pages, so a partition costs one IPC hop and no copy.
//!
//! Reaching those pages takes a REBORROW, not a pass-through. A borrow is held
//! per context, so the `dst_borrow_id` a client sends names a grant between the
//! client and THIS driver and resolves to nothing for the disk beneath it. Each
//! zero-copy transfer sub-grants that borrow to the backing device, narrowed to
//! the transfer's direction, and drops it when the reply arrives.
const std = @import("std");
const driver = @import("driver.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");
const abi = @import("wasmos_constants.zig");
const imports = @import("wasmos_imports.zig");
const pt = @import("partition_table.zig");
const rc = @import("reconcile.zig");
const mnt = @import("mounts.zig");
const inf = @import("inflight.zig");
const be = @import("backends.zig");

/// Partitions published across all disks.
const MAX_PARTITIONS: usize = 16;
const SECTOR_BYTES: u32 = 512;

const Disk = struct {
    /// The raw disk's `block` class instance, which is what a request to it must
    /// name in `target`.
    instance: u32 = 0,
    /// The backing driver's service endpoint, or -1 while the disk has no live
    /// driver. A supervised driver that ends comes back on a new endpoint under
    /// the same instance, and the disk follows it (`diskRebind`): its content
    /// did not change, so neither its table nor its partitions are touched.
    endpoint: i32 = -1,
    /// The sched tick at which the hold window of the current outage closes.
    /// Meaningful while `endpoint` is -1: transfers to the disk are held until
    /// then (`holdOpen`).
    hold_deadline: u32 = 0,
    /// The hold window closed with no driver back: every transfer fails at once
    /// until a driver serves the disk again.
    gone: bool = false,
    /// The hold of this outage has been reported.
    hold_logged: bool = false,
    sector_count: u64 = 0,
    canonical_id: [driver.BLOCK_ID_MAX]u8 = @splat(0),
    backend: u32 = 0,
    unit: u32 = 0,
    scheme: pt.Scheme = .none,
    in_use: bool = false,
};

const Partition = struct {
    /// This partition's own class instance: the fingerprint of its canonical id.
    instance: u32 = 0,
    disk: usize = 0,
    /// Absolute window on the backing disk. Every forwarded request is rebased
    /// onto lba_start and clamped to lba_count; this is the containment a
    /// filesystem driver reaching the raw disk would not have.
    lba_start: u64 = 0,
    lba_count: u64 = 0,
    desc: driver.BlockDescriptor = .{},
    /// The class registration in flight for this partition, answered on the
    /// message loop (`handleRegisterReply`). The partition is announced to the
    /// device manager only once it has taken.
    register: driver.ClassRegister = .{},
    register_id: i32 = 0,
    /// The rescan that added this partition and is waiting on its registration,
    /// as an index into `g_rescans`, or null when none is (a first probe).
    rescan: ?usize = null,
    in_use: bool = false,
};

/// Disks probed, indexed by the position each was recorded at. A disk is never
/// removed, only marked gone while its driver is away, so an index names the
/// same disk for the life of the process. Grows as disks arrive; heap
/// exhaustion is the only refusal (#1278). Only `probeProvider` appends, so a
/// pointer into it stays valid for as long as no probe runs.
var g_disks: std.ArrayList(Disk) = .empty;
var g_parts: [MAX_PARTITIONS]Partition = @splat(.{});
var g_part_count: usize = 0;
/// Every transfer forwarded and not yet answered, and the downstream request
/// buffers their descriptors are staged in. It grows by one page-sized chunk
/// whenever every entry is in use and frees chunks as they empty, keeping one
/// spare (inflight.zig, "Chunks"). Its bounds are memory alone: its entries
/// come from linear memory grown with `memory.grow` within the module's linear
/// memory slot (linker.metadata), and its buffers from the kernel's
/// transfer-buffer memory.
/// Running out of either refuses the transfer that needed the growth with the
/// code `inflightCode` names.
var g_inflight: inf.Table = inf.Table.init(
    std.heap.wasm_allocator,
    .{
        .acquire = bufAcquire,
        .release = bufRelease,
        .lend = bufLend,
        .unlend = bufUnlend,
        .owner = bufOwner,
        .await_end = clientAwait,
        .noent = status.WASMOS_NOENT,
    },
    @sizeOf(driver.BlockRequest),
    XFER_PAGE_BYTES,
);
/// Transfer buffers are allocated in whole pages (src/kernel/xfer_buffer,
/// XFER_PAGE_SIZE). A chunk of the in-flight table is one page, so every slot
/// of the page it acquires is used and no growth asks for a larger contiguous
/// buffer than one page.
const XFER_PAGE_BYTES: u32 = 4096;

// The in-flight table's transfer-buffer calls (inf.Buffers). Each answers the
// host call's own result, so a refusal reaches the client with the kernel's
// packed code rather than one this driver guessed.
fn bufAcquire(_: ?*anyopaque, bytes: u32) i32 {
    return imports.xfer_buffer_acquire(@intCast(bytes));
}
fn bufRelease(_: ?*anyopaque, buffer_id: i32) void {
    _ = imports.xfer_buffer_release(buffer_id);
}
fn bufLend(_: ?*anyopaque, ep: i32, buffer_id: i32) i32 {
    return imports.xfer_buffer_borrow(ep, buffer_id, driver.BUFFER_GRANT_READ);
}
fn bufUnlend(_: ?*anyopaque, borrow_id: i32) i32 {
    return imports.xfer_buffer_unborrow(borrow_id);
}
fn bufOwner(_: ?*anyopaque, ep: i32) i32 {
    return driver.endpointOwner(ep);
}
fn clientAwait(_: ?*anyopaque, ep: i32) i32 {
    return driver.peerAwait(endpoint(), ep);
}

/// The packed code a transfer is answered with when the in-flight table could
/// not serve it: BLOCK_DEV_NO_MEMORY for this module's heap, the kernel's own
/// code for a refused kernel call.
fn inflightCode(err: inf.Table.Error) i32 {
    return switch (err) {
        error.OutOfMemory => status.WASMOS_ERR_BLOCK_DEV_NO_MEMORY,
        error.Refused => g_inflight.refusal,
    };
}

var g_proc_endpoint: i32 = -1;
/// The device manager's inventory endpoint, resolved once and kept: a disk
/// arriving after bring-up publishes its partitions through the same endpoint,
/// and re-resolving per arrival would block the probe on a lookup that already
/// has an answer. Negative when it could not be resolved, which downgrades
/// publishing to class registration alone.
var g_devmgr: i32 = -1;

/// fs-manager's endpoint: the authority on what is MOUNTED, and the gate every
/// change to a published partition passes through.
var g_fsmgr: i32 = -1;
/// The volume manager's endpoint, used only to ask for a re-probe after a
/// partition's descriptor changes. Advisory: an update that cannot reach it
/// still applies.
var g_volmgr: i32 = -1;

/// Which service the outstanding lookup is for, and its request id.
///
/// One lookup at a time, because a wiped disk queues a change per partition and
/// they all wait on the same answer. Resolved asynchronously; see
/// `requestService` for why neither at bring-up nor with the blocking helper.
const LookupKind = enum { none, fsmgr, volmgr };
var g_lookup_kind: LookupKind = .none;
var g_lookup_id: i32 = 0;

/// Backend endpoints this process has lent its probe and request buffers to.
///
/// Grants are per PROCESS, not per endpoint or per device, so one entry covers
/// every disk a backend serves and a second attempt would be refused as
/// ALREADY_BORROWED. Kept while the backend lives rather than rebuilt per
/// probe, because a late-arriving disk may be served by a backend already lent
/// to -- an ATA controller publishing its second drive, say -- and forgotten
/// when it ends, because its successor is a new endpoint that needs its own.
var g_backends: be.Table = .{ .gpa = std.heap.wasm_allocator };

/// Disks that have registered under the `block` class but not yet been probed,
/// and disks a RESCAN has asked to be read again.
///
/// An arrival is queued rather than probed where it is received: a probe is
/// synchronous and a message handler must not block the loop it runs on. The
/// root task drains this.
const Arrival = struct {
    instance: u32 = 0,
    endpoint: i32 = -1,
    in_use: bool = false,
    /// Re-read the table of a disk already in the table, which only a RESCAN
    /// does. An arrival from the class never does: a disk already probed is
    /// dropped, which is what makes the subscription and the opening
    /// enumeration safe to overlap.
    force: bool = false,
    /// Who to answer once the rescan has settled, and with which request id.
    /// Negative when nothing is waiting, which is every arrival from the class.
    reply_to: i32 = -1,
    reply_id: i32 = 0,
};
/// Free slots are reused before the queue grows, so it stays as long as the
/// most arrivals ever waiting at once. Appended to from message handlers while
/// the root task drains it, so it is walked by index and no pointer into it is
/// held across work that can queue.
var g_pending: std.ArrayList(Arrival) = .empty;

/// A change a rescan must make to a partition ALREADY PUBLISHED, and how far it
/// has got.
///
/// Two kinds share one machine because they share one precondition: nothing may
/// be done to a partition a filesystem is mounted on. A RETIREMENT withdraws the
/// device; an UPDATE moves the window every forwarded transfer is rebased onto.
/// Applying either under a live mount is the same mistake -- the first makes
/// the device unfindable while it is still being written to, the second
/// redirects those writes into a different part of the disk.
///
/// A metadata-only edit is NOT one of these. A changed label or type GUID moves
/// no storage, so it is announced immediately and never queued.
///
/// Three peers are involved, in a fixed order, and the order is the design.
///
/// FS-MANAGER goes first, and it is the only one that can refuse. It brokers
/// every mount in the system and names each one's backing device by canonical
/// id, so its table is the authority on what is mounted -- the device manager's
/// `active_service` is never set, so its inventory cannot answer this
/// (#345), and this driver cannot see a mount at all.
///
/// The volume manager's CLAIM was tried here first and is NOT sufficient, which
/// a CI run proved rather than an argument: `[volume-manager] prefix read
/// failed on block:virtio-blk:40p1` meant no volume record existed for a
/// partition, `mount` succeeded anyway because mounting needs no volume, and
/// the claim had nothing to attach to. "No volume" was then read as "nothing
/// holds it" and a live mount's device was retired. A mount can exist without a
/// volume; only fs-manager knows about every one.
///
/// The DEVICE MANAGER goes second, and the CLASS REGISTRY last, for a retirement
/// only. Unregistering the class before the inventory would leave a device that
/// cannot be found but is still listed, and a rule engine matching on an entry
/// nothing serves.
///
/// Every stage is request/reply and none is waited for. A service that blocked
/// on a peer's answer could not serve the requests that peer may need in order
/// to produce it, so a change is a state machine the message loop advances: a
/// reply arrives, the stage moves on, and the rescan that scheduled it is
/// answered once its last change has settled.
const Change = struct {
    /// The slot in `g_parts` being changed. Its record stays live and serving
    /// until the change completes, because a refusal must leave the partition
    /// exactly as it was.
    part: usize = 0,
    kind: enum { retire, update } = .retire,
    /// What the partition becomes, for an update. Held rather than applied,
    /// because applying it is the thing the claim check gates.
    desc: driver.BlockDescriptor = .{},
    lba_start: u64 = 0,
    lba_count: u64 = 0,
    /// The id of the request currently outstanding, which is what its reply is
    /// matched on -- together with the sender, since a request id alone is a
    /// number another process can guess.
    request_id: i32 = 0,
    /// The class registration's withdrawal, holding the staged class name until
    /// the process manager has read it.
    class: driver.ClassRetire = .{},
    /// `mountwait` is a change that has not asked yet. Mount checks run ONE at a
    /// time because the whole listing comes back at offset 0 of one buffer, so
    /// two in flight would both read whichever answer landed last. A wiped disk
    /// retires every partition it had, so that is not a rare case.
    stage: enum { mountwait, mountcheck, unpublish, unregister } = .mountwait,
    /// How often the mount check has been put to fs-manager, at most
    /// MOUNTCHECK_ASKS (see `askMounts`).
    asks: u8 = 0,
    /// The rescan waiting on this, as an index into `g_rescans`, or null when
    /// the change was not scheduled by one.
    rescan: ?usize = null,
    in_use: bool = false,
};
/// One per partition, because a disk whose table is wiped retires all of them at
/// once and a queue shorter than that would leave the remainder published
/// against a table that no longer describes them.
var g_changes: [MAX_PARTITIONS]Change = @splat(.{});

/// A rescan whose reply is still owed.
///
/// A rescan is answered when the table has been read AND every retirement and
/// registration it scheduled has settled, which is later than the root task's
/// drain: both are driven by replies that arrive on the message loop long after
/// the drain returned. The count is what ties the two together.
const Rescan = struct {
    reply_to: i32 = -1,
    reply_id: i32 = 0,
    disk: usize = 0,
    /// Retirements and registrations this rescan started, valid only once
    /// `diffed` is set.
    scheduled: u32 = 0,
    /// Those that have reached an outcome, refused or not.
    settled: u32 = 0,
    /// Those a peer refused, reported rather than failing the rescan: the
    /// rest of the disk was reconciled correctly, and the caller needs to know
    /// which part did not take.
    refused: u32 = 0,
    /// Whether the diff has finished and `scheduled` therefore means anything.
    ///
    /// Settled retirements are counted UP to a total fixed afterwards rather
    /// than a total being counted down, because the total does not exist until
    /// the diff has walked the whole table: a count of zero means "none yet",
    /// not "none left", and answering on it would report a rescan complete
    /// before it had retired anything.
    diffed: bool = false,
    in_use: bool = false,
};
/// At most one per disk: a rescan of a disk already being rescanned is refused
/// rather than queued. Free slots are reused before the table grows; only
/// `claimRescan` appends, and it runs on the root task before the rescan's
/// own work starts.
var g_rescans: std.ArrayList(Rescan) = .empty;

/// The root task parks on this and a handler settles it. Returning `yielded`
/// WITHOUT awaiting is not parking: the coroutine stays runnable, the runner
/// never reaches its poll, and the process spins at full CPU instead of
/// sleeping -- which stalls the boot rather than merely wasting time.
var g_wake_future: co.Future = .{};
var g_wake_promise: co.Promise = .{};
/// True while the root is parked, so a handler only settles a promise something
/// is actually waiting on.
var g_root_parked: bool = false;
var g_next_request_id: i32 = 0x7000;

/// Buffer holding the request a PROBE sends downstream.
///
/// Separate from the forwarded transfers' request buffers (`g_inflight`) even
/// though both carry a wasmos_block_request_t, because a probe does not happen
/// only at bring-up: a disk registering later is probed while clients are
/// forwarding transfers, and a backend reads a request descriptor when it gets
/// to the message, not when the message is sent. Sharing one buffer would let a
/// probe overwrite a client's request in the window between the two.
var g_probe_req_bid: i32 = -1;
/// Buffer a client's descriptor is written into when it IDENTIFYs a partition.
/// The client owns ITS buffer; this one is only staging for the probe.
var g_probe_bid: i32 = -1;
/// Buffer the device manager reads published partition descriptors out of: one
/// slot per partition, lent READ for the life of the process.
///
/// Separate from g_probe_bid, and slotted rather than reused, for two reasons a
/// publish path cannot do without. A publish is fire-and-forget, so the receiver
/// reads the bytes at a moment of its choosing; a single slot rewritten by the
/// next probe hands it whichever descriptor arrived last. And the device manager
/// is a grantee like any other -- it cannot read a buffer it was never lent, so
/// the borrow below is what makes a publish legible at all rather than an
/// optimisation. Same shape as the PCI bus's device publish.
var g_publish_bid: i32 = -1;
/// Buffer the device manager reads a RETIRING partition's canonical id out of:
/// one slot per in-flight retirement, lent READ for the life of the process.
///
/// Slotted for the same reason the publish buffer is. A retirement is answered
/// rather than fire-and-forget, but the id is still read when the device
/// manager reaches the message, and a disk whose table was wiped has one
/// retirement per partition in flight at once; one slot rewritten by the next
/// would withdraw whichever id arrived last, repeatedly.
var g_retire_bid: i32 = -1;
/// Buffer fs-manager writes its mount listing into when a change asks whether
/// anything is mounted on the partition. Lent WRITE for the life of the
/// process.
///
/// ONE listing, not one per change, because the whole table comes back at
/// offset 0 every time -- which is what forces the checks to run one at a time
/// (see Change.stage).
var g_mounts_bid: i32 = -1;
/// The grant id fs-manager holds for that buffer, which the request carries so
/// it can find its borrow.
var g_mounts_borrow: i32 = -1;
/// Where fs-manager answers the mount check: an endpoint of the loop's of its
/// own, because `endpoint()` carries every partition's transfers, the disks'
/// replies and class events, and fs-manager answers a process other than the
/// process manager with one send, lost when the endpoint is full
/// (docs/architecture/33-completion-ports.md, "Deadlock freedom on the channel
/// path"). It is not private: any process may send to any message endpoint
/// and endpoint ids are small numbers (architecture/09-process-and-ipc.md), so
/// what reaches it is the answers to the mount checks plus whatever other
/// processes send there, and one that keeps it full loses the answer. The
/// check's deadline (`askMounts`) is what bounds that. Negative when it could
/// not be had, which leaves every change refused at the mount check.
var g_mounts_reply_ep: i32 = -1;
/// How long a mount check waits for fs-manager's answer before it is asked
/// again, and how many times it is asked before the change is refused. An
/// answer lost to a full reply endpoint never arrives, so without the deadline
/// the change, and every change queued behind it, would wait for the life of
/// the process. fs-manager answers QUERY_MOUNTS at intake from its own table,
/// so the wait is a bound on a lost answer, not on fs-manager's work.
///
/// 5 s per ask, 15 s over all of them, covers a fs-manager that is spending its
/// turn on a reply retry to the process manager (FSMGR_REPLY_SEND_RETRIES)
/// on a loaded emulator, so a check that is merely late does not refuse a
/// correct change.
const MOUNTCHECK_WAIT_MS: i32 = 5000;
const MOUNTCHECK_ASKS: u8 = 3;
/// The deadline of the one mount check in flight (Change.stage), armed by
/// `askMounts` and cancelled when the check ends.
var g_mountcheck_timer: co.Timer = .{};
/// Bytes of mount listing this can hold. fs-manager's own table is 768 bytes
/// and it truncates rather than failing, so a reader that asked for less would
/// silently lose the LAST mounts -- which are the ones most likely to have just
/// been created.
const MOUNTS_BYTES: usize = 1024;
/// Buffer a probe read lands in: one sector, lent WRITE to every disk driver
/// once, with the request buffers (grantBackend). A disk reaches it only through
/// that grant.
var g_probe_data_bid: i32 = -1;

/// Probe scratch, deliberately STATIC rather than stack locals.
///
/// The Zig shadow stack is 8 KiB (see scripts/sdk/BUILD.py, which explains
/// why it must stay small), and these do not fit in it: a pt.Table holds 32
/// partition records of roughly 200 bytes each, and a GptEntryScan embeds one
/// plus a 512-byte reassembly buffer. Declaring them as locals traps the module
/// on its first probe with an out-of-bounds access, before a single line of its
/// own logging runs. Probing is single-threaded and non-reentrant, so one copy
/// of each is enough.
var g_sector: [pt.SECTOR_BYTES]u8 = @splat(0);
/// fs-manager's mount listing, read back one change at a time.
var g_mounts: [MOUNTS_BYTES]u8 = @splat(0);
var g_table: pt.Table = .{};
var g_scan: pt.GptEntryScan = undefined;

fn nextRequestId() i32 {
    g_next_request_id += 1;
    if (g_next_request_id < 0) g_next_request_id = 0x7000;
    return g_next_request_id;
}

// --- canonical ids -----------------------------------------------------------

/// Append `p<slot>` to a disk's canonical id, which is how a partition is named:
/// `block:ata:0p1`. Returns false if it does not fit, which must fail the
/// registration — a truncated id fingerprints to a different value than anyone
/// looking for it would compute.
fn buildPartitionId(disk_id: []const u8, slot: u32, out: *[driver.BLOCK_ID_MAX]u8) bool {
    for (out) |*b| b.* = 0;
    var n: usize = 0;
    for (disk_id) |c| {
        if (c == 0) break;
        if (n + 1 >= out.len) return false;
        out[n] = c;
        n += 1;
    }
    if (n == 0 or n + 1 >= out.len) return false;
    out[n] = 'p';
    n += 1;

    var digits: [10]u8 = undefined;
    var value = slot;
    var d: usize = 0;
    if (value == 0) {
        digits[0] = '0';
        d = 1;
    } else {
        while (value != 0) : (value /= 10) {
            digits[d] = '0' + @as(u8, @intCast(value % 10));
            d += 1;
        }
    }
    while (d > 0) {
        d -= 1;
        if (n + 1 >= out.len) return false;
        out[n] = digits[d];
        n += 1;
    }
    out[n] = 0;
    return true;
}

fn idSlice(id: *const [driver.BLOCK_ID_MAX]u8) []const u8 {
    var n: usize = 0;
    while (n < id.len and id[n] != 0) : (n += 1) {}
    return id[0..n];
}

// --- talking to a disk (synchronous, bring-up only) --------------------------

/// IDENTIFY a disk into `out`. Synchronous: bring-up has nothing else to do, and
/// nothing can be published until every disk has been described.
fn identifyDisk(disk_endpoint: i32, instance: u32, out: *driver.BlockDescriptor) bool {
    if (g_probe_bid < 0 or disk_endpoint < 0) return false;
    const req_id = nextRequestId();
    const reply = driver.call(
        disk_endpoint,
        driver.privateReplyEndpoint(),
        op.BLOCK_IPC_IDENTIFY_REQ,
        req_id,
        @intCast(instance),
        g_probe_bid,
        0,
        0,
    ) orelse return false;
    if (reply.type != op.BLOCK_IPC_IDENTIFY_RESP or reply.arg0 != 0) return false;
    if (reply.arg1 < @as(i32, @intCast(@sizeOf(driver.BlockDescriptor)))) return false;
    return driver.bufferRead(g_probe_bid, out, 0);
}

/// Read `count` sectors from `lba` of `disk` into the probe data buffer, then
/// copy them out into `out`. Synchronous, for the same reason as above.
fn readSectors(disk: *const Disk, lba: u64, count: u32, out: []u8) bool {
    if (g_probe_req_bid < 0 or g_probe_data_bid < 0 or disk.endpoint < 0) return false;
    if (count == 0 or count * pt.SECTOR_BYTES > g_sector.len or out.len > count * pt.SECTOR_BYTES) return false;
    var req = driver.BlockRequest{};
    req.target = disk.instance;
    req.lba = lba;
    req.sector_count = count;
    req.dst_kind = driver.BLOCK_DST_XFER_BUFFER;
    req.dst_buffer_id = g_probe_data_bid;

    const raw: [*]const u8 = @ptrCast(&req);
    if (!driver.bufferWrite(g_probe_req_bid, raw[0..@sizeOf(driver.BlockRequest)], 0)) return false;

    const req_id = nextRequestId();
    // TODO(#139): this read blocks the whole service until the device answers;
    // a device that needs this service to answer first (or never answers) stalls
    // every request queued behind it. It belongs on a future, not driver.call.
    const reply = driver.call(
        disk.endpoint,
        driver.privateReplyEndpoint(),
        op.BLOCK_IPC_READ_REQ,
        req_id,
        g_probe_req_bid,
        0,
        @intCast(@sizeOf(driver.BlockRequest)),
        0,
    ) orelse return false;
    if (reply.type != op.BLOCK_IPC_READ_RESP or reply.arg0 != 0 or reply.arg1 != @as(i32, @intCast(count))) return false;
    return driver.bufferReadBytes(g_probe_data_bid, out, 0);
}

// --- publishing --------------------------------------------------------------

/// Start registering one partition under the `block` class. The answer arrives
/// on the message loop, where `handleRegisterReply` announces the partition to
/// the device manager, so a rule can match it exactly as it matches a whole
/// disk.
///
/// Asynchronous because a probe runs while this process forwards transfers, and
/// the process manager may be blocked on one of them: it reads every module it
/// spawns from /wasmos, through this process. A registration that waited for the
/// process manager here waited on a reply that waited on this process, until
/// the process manager's fs timeout broke the cycle.
fn publishPartition(part: *Partition) void {
    const request_id = nextRequestId();
    if (!part.register.start(
        g_proc_endpoint,
        endpoint(),
        endpoint(),
        "partition",
        "block",
        part.instance,
        request_id,
    )) {
        logRegisterFailed(part);
        settleRegistration(part, false);
        return;
    }
    part.register_id = request_id;
}

/// Account for a partition's registration against the rescan that added it, if
/// any, answering that rescan when it was the last thing outstanding.
fn settleRegistration(part: *Partition, ok: bool) void {
    const index = part.rescan orelse return;
    part.rescan = null;
    settleRescan(index, !ok);
}

fn logRegisterFailed(part: *const Partition) void {
    var line = driver.Line{};
    _ = line.str("[partition-manager] class register failed id=").str(idSlice(&part.desc.canonical_id));
    line.end();
}

/// The partition whose registration `request_id` answers, if any.
fn partOfRegistration(request_id: i32) ?usize {
    for (&g_parts, 0..) |*p, i| {
        if (p.in_use and p.register.pending() and p.register_id == request_id) return i;
    }
    return null;
}

/// Finish a partition's registration: announce it when it took, report it when
/// it was refused. Only the process manager owns the registry, so only its
/// answer may end the exchange.
fn handleRegisterReply(msg: *const co.IpcMessage, slot: usize, ok: bool) void {
    if (msg.source != g_proc_endpoint) return;
    const part = &g_parts[slot];
    part.register.release();
    if (!ok) {
        logRegisterFailed(part);
        settleRegistration(part, false);
        return;
    }

    announcePartition(part, slot, g_devmgr);

    var line = driver.Line{};
    _ = line.str("[partition-manager] partition id=").str(idSlice(&part.desc.canonical_id));
    _ = line.str(" instance=").dec(part.instance);
    _ = line.str(" lba=").dec(part.lba_start).str(" count=").dec(part.lba_count);
    line.end();
    // Last, so the rescan's answer follows the announcement it reports.
    settleRegistration(part, true);
}

/// Hand the device manager this partition's descriptor.
///
/// Separate from the class registration above because a RESCAN needs exactly
/// this half and not that one: a partition whose extent moved keeps its class
/// instance -- the id it fingerprints is built from the disk and the slot, and
/// neither moved -- so re-registering would be a duplicate, while the inventory
/// still holds the old extent and must be told. The inventory upserts by
/// canonical id, so a second announcement of the same device replaces the
/// record rather than adding one.
fn announcePartition(part: *Partition, slot: usize, devmgr: i32) void {
    if (devmgr < 0 or g_publish_bid < 0 or slot >= MAX_PARTITIONS) return;
    const offset: u32 = @intCast(slot * @sizeOf(driver.BlockDescriptor));
    const raw: [*]const u8 = @ptrCast(&part.desc);
    if (!driver.bufferWrite(g_publish_bid, raw[0..@sizeOf(driver.BlockDescriptor)], offset)) return;
    _ = driver.send(
        devmgr,
        endpoint(),
        op.DEVMGR_PUBLISH_BLOCK_DEVICE,
        0,
        g_publish_bid,
        @intCast(offset),
        @intCast(@sizeOf(driver.BlockDescriptor)),
        0,
    );
}

/// Turn one parsed table entry into a published partition. `rescan` is the
/// rescan adding it, which then waits for its registration; null for a first
/// probe, which nobody waits on.
fn addPartition(disk_index: usize, entry: pt.Partition, scheme: pt.Scheme, rescan: ?usize) bool {
    const disk = &g_disks.items[disk_index];

    // A window that leaves the disk describes nothing on it. Refused rather than
    // clamped: a table saying something impossible is a table to distrust, and
    // silently shrinking it would publish a volume nobody wrote.
    if (!rc.fits(windowOf(entry), disk.sector_count)) {
        var line = driver.Line{};
        _ = line.str("[partition-manager] partition outside disk, skipped: ").str(idSlice(&disk.canonical_id));
        _ = line.str(" slot=").dec(entry.slot);
        line.end();
        // Not an incompleteness: a window the disk cannot hold describes no
        // partition, so there was never one here to publish.
        return true;
    }

    const desc = describeEntry(disk, entry, scheme) orelse return false;
    const instance = driver.blockFingerprint(idSlice(&desc.canonical_id));
    if (instance == 0) return false;

    const slot = claimPartitionSlot() orelse {
        driver.log("[partition-manager] partition table full; a partition went unpublished");
        return false;
    };
    const part = &g_parts[slot];
    part.* = .{
        .instance = instance,
        .disk = disk_index,
        .lba_start = entry.lba_start,
        .lba_count = entry.lba_count,
        .desc = desc,
        .rescan = rescan,
        .in_use = true,
    };
    g_part_count += 1;
    // Counted before the request goes out, for the same reason beginChange
    // counts its changes: a registration that settles at once below must find
    // itself already scheduled.
    if (rescan) |index| {
        if (g_rescans.items[index].in_use) g_rescans.items[index].scheduled += 1;
    }
    publishPartition(part);
    return true;
}

/// Build the descriptor one table entry publishes as, or null when it has no
/// usable canonical id.
///
/// Shared by a first publish and a rescan's restatement, so the two cannot
/// describe the same entry differently -- a rescan that derived one field by a
/// second route would rewrite the inventory's record on every pass and look
/// like a table that keeps changing.
fn describeEntry(disk: *const Disk, entry: pt.Partition, scheme: pt.Scheme) ?driver.BlockDescriptor {
    var desc = driver.BlockDescriptor{};
    desc.backend = disk.backend;
    desc.unit = disk.unit;
    desc.partition = entry.slot;
    desc.scheme = switch (scheme) {
        .none => @intCast(abi.PARTITION_SCHEME_NONE),
        .mbr => @intCast(abi.PARTITION_SCHEME_MBR),
        .gpt => @intCast(abi.PARTITION_SCHEME_GPT),
    };
    // Always UNKNOWN here. Recognising a filesystem is the volume manager's
    // job, not the partition table parser's -- see
    // docs/architecture/37-volume-manager.md for why it does not belong in this
    // component and cannot live in the filesystem drivers either.
    desc.fs_type = @intCast(abi.FS_TYPE_UNKNOWN);
    desc.sector_bytes = SECTOR_BYTES;
    desc.flags = @intCast(abi.BLOCK_DESCRIPTOR_FLAG_PRESENT);
    desc.lba_start = entry.lba_start;
    desc.lba_count = entry.lba_count;
    desc.type_guid = entry.type_guid;
    desc.part_guid = entry.part_guid;
    desc.mbr_type = entry.mbr_type;
    desc.label = entry.label;
    if (!buildPartitionId(idSlice(&disk.canonical_id), entry.slot, &desc.canonical_id)) return null;
    return desc;
}

/// The first free slot in `g_parts`.
///
/// Reused rather than appended, because a rescan retires and publishes: a disk
/// whose table is edited a few times would exhaust a table that only ever grew,
/// while holding far fewer live partitions than it has room for.
fn claimPartitionSlot() ?usize {
    for (&g_parts, 0..) |*p, i| {
        if (!p.in_use) return i;
    }
    return null;
}

/// Reduce a parsed table entry to what the rescan diff compares.
fn windowOf(entry: pt.Partition) rc.Window {
    return .{ .slot = entry.slot, .lba_start = entry.lba_start, .lba_count = entry.lba_count };
}

/// Reduce a published partition to what the rescan diff compares. The slot
/// lives in the descriptor, which is the copy a peer holds, so the diff and
/// every consumer of the device agree on which table entry it came from.
fn windowOfPart(part: *const Partition) rc.Window {
    return .{ .slot = part.desc.partition, .lba_start = part.lba_start, .lba_count = part.lba_count };
}

// --- probing -----------------------------------------------------------------

/// What reading a disk's table produced.
///
/// `empty` and `unreadable` are the distinction a RESCAN turns on, and keeping
/// them apart is the difference between an edit and a catastrophe. A disk that
/// genuinely holds no table should have every partition device retired; a disk
/// whose sectors could not be read holds whatever it held before, and retiring
/// against that answer would delete a live filesystem's device because one read
/// timed out. A first probe may treat them alike -- it has nothing published to
/// lose -- which is exactly why the two were conflated until a rescan needed
/// them apart.
const TableRead = union(enum) {
    /// A table parsed. `g_table` holds it.
    table: pt.Scheme,
    /// The disk was read and carries no partition table.
    empty,
    /// The table could not be read or could not be trusted: a failed transfer,
    /// a GPT header whose entry array did not parse, or a protective MBR with
    /// no usable GPT behind it.
    unreadable,
};

/// Read a disk's partition table into `g_table`.
///
/// GPT first, then MBR, then nothing. GPT is tried first because a GPT disk
/// carries a protective MBR that an MBR-first probe would read as one partition
/// spanning the device.
fn readTable(disk_index: usize) TableRead {
    const disk = &g_disks.items[disk_index];
    g_table = .{};

    // GPT: the header lives at LBA 1.
    if (readSectors(disk, 1, 1, g_sector[0..])) {
        if (pt.parseGptHeader(g_sector[0..])) |header| {
            if (scanGptEntries(disk, header, &g_table)) return .{ .table = .gpt };
            // A header that parsed but whose entries did not is a damaged GPT,
            // not an MBR disk. Falling through to the legacy table would read
            // its protective entry as a real partition covering everything.
            var line = driver.Line{};
            _ = line.str("[partition-manager] gpt entries invalid on ").str(idSlice(&disk.canonical_id));
            line.end();
            return .unreadable;
        }
    }

    if (readSectors(disk, 0, 1, g_sector[0..])) {
        switch (pt.parseMbr(g_sector[0..], &g_table)) {
            .ok => return .{ .table = .mbr },
            .protective => {
                // The disk claims GPT but its header did not parse above.
                var line = driver.Line{};
                _ = line.str("[partition-manager] protective mbr without a usable gpt on ");
                _ = line.str(idSlice(&disk.canonical_id));
                line.end();
                return .unreadable;
            },
            .absent => return .empty,
        }
    }

    // Neither sector could be read. Distinct from a disk that answered and
    // carries nothing, which `.absent` above reports.
    return .unreadable;
}

/// Read a disk's table and publish what it holds. The FIRST read of a disk,
/// which has nothing published to reconcile against.
fn probeDisk(disk_index: usize) void {
    const disk = &g_disks.items[disk_index];
    switch (readTable(disk_index)) {
        .table => |scheme| {
            disk.scheme = scheme;
            publishTable(disk_index, &g_table);
        },
        // No table. Publish nothing and leave the disk alone: its own class
        // instance already serves it, which is what makes partition tables
        // optional.
        .empty, .unreadable => {
            var line = driver.Line{};
            _ = line.str("[partition-manager] no partition table on ").str(idSlice(&disk.canonical_id));
            line.end();
        },
    }
}

/// Stream the GPT entry array through the parser a sector at a time. The array
/// can reach 32 sectors, which does not fit one read, and the CRC covers all of
/// it however few entries are retained.
fn scanGptEntries(disk: *const Disk, header: pt.GptHeader, out: *pt.Table) bool {
    g_scan = pt.GptEntryScan.init(header);
    const total = header.entryBytes();
    var fed: u64 = 0;
    var lba = header.entry_lba;
    while (fed < total) {
        if (!readSectors(disk, lba, 1, g_sector[0..])) return false;
        const room = total - fed;
        const take: usize = if (room < pt.SECTOR_BYTES) @intCast(room) else pt.SECTOR_BYTES;
        g_scan.feed(g_sector[0..take]);
        fed += take;
        lba += 1;
    }
    if (g_scan.finish()) |table| {
        out.* = table;
        return true;
    }
    return false;
}

fn publishTable(disk_index: usize, table: *const pt.Table) void {
    var i: usize = 0;
    while (i < table.count) : (i += 1) {
        // A first publish has nobody to report a failure to: the disk arrived
        // on its own, not on a request. It is logged where it happens.
        _ = addPartition(disk_index, table.entries[i], table.scheme, null);
    }
}

// --- rescan ------------------------------------------------------------------

/// Re-read `disk_index`'s table and reconcile the partitions published for it
/// against what it now says.
///
/// Returns how many changes were SCHEDULED or could not be started -- the
/// rescan is not finished when this returns, because a change is answered by
/// its peers later -- or null when the table could not be read, in which case
/// nothing was touched at all.
///
/// Refusing to act on an unreadable table is the one decision here that is not
/// symmetric with a first probe. A probe that cannot read a disk publishes
/// nothing and has lost nothing; a rescan that treated the same answer as "no
/// table" would retire every partition of a live disk because one transfer
/// failed.
fn rescanDisk(disk_index: usize, rescan: usize) ?void {
    const disk = &g_disks.items[disk_index];

    var desired: [pt.MAX_PARTITIONS]rc.Window = @splat(.{});
    var want: usize = 0;
    switch (readTable(disk_index)) {
        .unreadable => return null,
        .empty => disk.scheme = .none,
        .table => |scheme| {
            disk.scheme = scheme;
            while (want < g_table.count) : (want += 1) desired[want] = windowOf(g_table.entries[want]);
            want = rc.retainFitting(desired[0..want], disk.sector_count);
        },
    }

    // The partitions this disk has published, excluding any already being
    // changed. A change in flight is the PREVIOUS table's answer, and matching
    // this table against it would rescue a device that is on its way out, or
    // queue a second move of a window the first has not applied yet.
    var have: [MAX_PARTITIONS]rc.Window = @splat(.{});
    var have_part: [MAX_PARTITIONS]usize = @splat(0);
    var held: usize = 0;
    for (&g_parts, 0..) |*part, index| {
        if (!part.in_use or part.disk != disk_index) continue;
        if (changeOfPart(index) != null) continue;
        have[held] = windowOfPart(part);
        have_part[held] = index;
        held += 1;
    }

    var i: usize = 0;
    while (i < want) : (i += 1) {
        const entry = tableEntry(desired[i].slot) orelse continue;
        switch (rc.classify(have[0..held], desired[i])) {
            .keep => |k| refreshMetadata(have_part[k], entry, disk.scheme),
            .update => |k| scheduleUpdate(have_part[k], entry, disk.scheme, rescan),
            .publish => if (!addPartition(disk_index, entry, disk.scheme, rescan)) {
                // Counted, not swallowed. The usual cause is that every slot is
                // still held by partitions this same rescan is retiring, and
                // their slots do not free until their peers answer -- so the
                // addition is lost and the caller would otherwise be told the
                // table was reconciled.
                noteIncomplete(rescan);
            },
        }
    }

    var k: usize = 0;
    while (k < held) : (k += 1) {
        if (!rc.orphaned(desired[0..want], have[k])) continue;
        if (!beginChange(have_part[k], .retire, null, rescan)) noteIncomplete(rescan);
    }
    return {};
}

/// The entry in the table just read that occupies `slot`, if any. Slots are
/// unique within a table, so this is exact.
fn tableEntry(slot: u32) ?pt.Partition {
    var i: usize = 0;
    while (i < g_table.count) : (i += 1) {
        if (g_table.entries[i].slot == slot) return g_table.entries[i];
    }
    return null;
}

/// A table entry whose extent did not move, but whose metadata may have.
///
/// A changed label, type GUID, PARTUUID or MBR type moves no storage, so there
/// is nothing for a mount to be confused by and nothing to gate: the descriptor
/// is restated and the volume re-probed. Announced only when it actually
/// differs, because re-announcing an identical record on every rescan would
/// make a disk whose table never changes look like one that changes constantly.
///
/// The class registration is not touched either way. The canonical id is built
/// from the disk and the slot, neither of which metadata moves.
fn refreshMetadata(part_index: usize, entry: pt.Partition, scheme: pt.Scheme) void {
    const part = &g_parts[part_index];
    const disk = &g_disks.items[part.disk];
    const desc = describeEntry(disk, entry, scheme) orelse return;
    if (sameDescriptor(&desc, &part.desc)) return;
    part.desc = desc;
    announcePartition(part, part_index, g_devmgr);
    requestVolumeRescan(part.instance);

    var line = driver.Line{};
    _ = line.str("[partition-manager] partition metadata changed id=");
    _ = line.str(idSlice(&part.desc.canonical_id));
    line.end();
}

/// Byte equality over the published descriptor. Compared as bytes because every
/// field of it is part of what a consumer reads: a rule can match the label, the
/// type GUID or the PARTUUID as readily as the extent.
fn sameDescriptor(a: *const driver.BlockDescriptor, b: *const driver.BlockDescriptor) bool {
    const pa: [*]const u8 = @ptrCast(a);
    const pb: [*]const u8 = @ptrCast(b);
    var i: usize = 0;
    while (i < @sizeOf(driver.BlockDescriptor)) : (i += 1) {
        if (pa[i] != pb[i]) return false;
    }
    return true;
}

/// Queue a MOVE of a published partition's window.
///
/// Queued rather than applied, which is the whole of the difference from a
/// metadata change. `handleTransfer` rebases every forwarded request onto
/// `lba_start` and clamps it to `lba_count`, so rewriting those under a mounted
/// filesystem sends its next write somewhere else on the disk -- and shrinking
/// the window invalidates allocations it already believes it owns. Keeping the
/// class instance does not preserve the storage mapping; nothing does but
/// leaving the window alone.
fn scheduleUpdate(part_index: usize, entry: pt.Partition, scheme: pt.Scheme, rescan: usize) void {
    const part = &g_parts[part_index];
    const disk = &g_disks.items[part.disk];
    const desc = describeEntry(disk, entry, scheme) orelse return;
    if (!beginChange(part_index, .update, &desc, rescan)) noteIncomplete(rescan);
}

/// Begin a change, which starts by asking whether anything holds the partition.
/// Returns whether one is now in flight.
fn beginChange(
    part_index: usize,
    kind: @FieldType(Change, "kind"),
    desc: ?*const driver.BlockDescriptor,
    rescan: ?usize,
) bool {
    const part = &g_parts[part_index];
    const id = idSlice(&part.desc.canonical_id);
    // An id filling the field with no terminator is not one: the device manager
    // requires a terminator within the bytes it is given, and a length past the
    // field would read beyond it here.
    if (id.len == 0 or id.len >= driver.BLOCK_ID_MAX) {
        driver.log("[partition-manager] cannot change a partition whose id is unterminated");
        return false;
    }
    if (g_retire_bid < 0 or g_mounts_bid < 0) {
        var line = driver.Line{};
        _ = line.str("[partition-manager] cannot change ").str(id);
        _ = line.str("; bring-up did not get the buffers a change needs");
        line.end();
        return false;
    }
    if (kind == .retire and g_devmgr < 0) {
        var line = driver.Line{};
        _ = line.str("[partition-manager] cannot retire ").str(id);
        _ = line.str("; the device manager is unreachable");
        line.end();
        return false;
    }
    const slot = claimChange() orelse {
        driver.log("[partition-manager] change queue full; a partition stayed as it was");
        return false;
    };
    const c = &g_changes[slot];
    const offset: u32 = @intCast(slot * driver.BLOCK_ID_MAX);
    // The terminator travels with the id: the device manager requires one
    // within the bytes it is given, and will not guess at the end of a name.
    if (!driver.bufferWrite(g_retire_bid, part.desc.canonical_id[0 .. id.len + 1], offset)) {
        driver.log("[partition-manager] id staging failed; a partition stayed as it was");
        return false;
    }
    c.* = .{
        .part = part_index,
        .kind = kind,
        .desc = if (desc) |d| d.* else .{},
        .lba_start = if (desc) |d| d.lba_start else 0,
        .lba_count = if (desc) |d| d.lba_count else 0,
        .stage = .mountwait,
        .rescan = rescan,
        .in_use = true,
    };
    // Counted here rather than by the caller, so a change cannot be in flight
    // without the rescan knowing to wait for it. `diffed` is what keeps the
    // rescan from being answered before the whole table has been walked, so a
    // change that settles immediately below is still accounted correctly.
    if (rescan) |index| {
        if (g_rescans.items[index].in_use) g_rescans.items[index].scheduled += 1;
    }
    pumpChanges();
    return true;
}

/// Start the next queued mount check, resolving fs-manager first if it is not
/// known yet.
///
/// Serialized rather than fanned out because the listing comes back at a fixed
/// offset of one buffer; see Change.stage. Called whenever a change is queued
/// and whenever one leaves the mount stage, so the queue drains without
/// anything polling it.
fn pumpChanges() void {
    if (g_fsmgr < 0) {
        requestService(.fsmgr);
        return;
    }
    for (&g_changes) |*c| {
        if (c.in_use and c.stage == .mountcheck) return;
    }
    for (&g_changes, 0..) |*c, slot| {
        if (!c.in_use or c.stage != .mountwait) continue;
        c.stage = .mountcheck;
        askMounts(slot);
        return;
    }
}

/// Put the mount check of the change in `slot`, which is at .mountcheck, to
/// fs-manager, and arm its deadline.
///
/// Every ask carries a new request id, so an answer to an earlier ask that
/// arrives late matches no change and is dropped (`handleMountsReply`): the
/// listing it describes may already have been overwritten by the next one.
/// A question that cannot be asked is not answered, so each way of failing to
/// ask refuses the change at once -- treated as mounted, like every other way
/// of not knowing.
///
/// TODO(#1087): any process that keeps the reply endpoint full makes every
/// answer lost, so every partition change is refused, each only after the
/// full wait of every ask. A reserved reply from fs-manager, which no full
/// queue refuses, would remove that.
fn askMounts(slot: usize) void {
    const c = &g_changes[slot];
    c.asks += 1;
    c.request_id = nextRequestId();
    if (g_mounts_reply_ep < 0) {
        refuseChange(slot, "there is no endpoint to hear the mount check on");
        return;
    }
    // fs-manager's end is owed to the endpoint its answer comes to
    // (architecture/09-process-and-ipc.md, "Peer Hangup"), so a check that can
    // no longer be answered ends at the hangup rather than at the deadline.
    // Registering the pair again on the next ask changes nothing.
    if (driver.peerAwait(g_mounts_reply_ep, g_fsmgr) == status.WASMOS_NOENT) {
        fsmgrGone();
        return;
    }
    if (loop().addTimer(&g_mountcheck_timer, MOUNTCHECK_WAIT_MS, &onMountcheckTimeout, null) != 0) {
        refuseChange(slot, "the mount check could not be given a deadline");
        return;
    }
    // The CLIENT owns the listing buffer and fs-manager is a transient
    // grantee, so the request carries both the buffer and the grant it holds
    // (architecture/12-dma-transfers.md).
    if (driver.send(
        g_fsmgr,
        g_mounts_reply_ep,
        op.FSMGR_IPC_QUERY_MOUNTS_REQ,
        c.request_id,
        0,
        0,
        g_mounts_bid,
        g_mounts_borrow,
    ) != 0) {
        refuseChange(slot, "the mount check could not be sent");
    }
}

/// The mount check in flight passed its deadline unanswered: ask again, or
/// refuse the change once it has been asked MOUNTCHECK_ASKS times.
fn onMountcheckTimeout(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    const slot = checkingChange() orelse return;
    if (g_changes[slot].asks >= MOUNTCHECK_ASKS) {
        refuseChange(slot, "fs-manager never answered the mount check");
        return;
    }
    askMounts(slot);
}

/// The change whose mount check is in flight; there is at most one.
fn checkingChange() ?usize {
    for (&g_changes, 0..) |*c, i| {
        if (c.in_use and c.stage == .mountcheck) return i;
    }
    return null;
}

/// fs-manager has ended. Nothing will answer a mount check it was asked, and
/// its grant of the listing buffer ended with it, so both are forgotten before
/// the check is refused: the next change resolves its successor by name and
/// lends that one the buffer (`handleServiceLookup`), rather than sending to an
/// endpoint id the next process may own.
fn fsmgrGone() void {
    g_fsmgr = -1;
    if (g_mounts_borrow >= 0) driver.bufferUnborrow(g_mounts_borrow);
    g_mounts_borrow = -1;
    if (checkingChange()) |slot| refuseChange(slot, "fs-manager ended");
}

/// Ask the process manager where a service is, without blocking.
///
/// Asynchronous, and that is a requirement rather than a preference. The
/// blocking helper is for BRING-UP only (`driver.call`): a running driver that
/// blocks on the process manager cannot dispatch partition I/O meanwhile, and
/// the process manager reads the executables it spawns through a filesystem
/// that may be mounted on a partition this driver serves -- so each can end up
/// waiting on the other.
///
/// Not resolved at bring-up instead, because this driver is an initfs payload
/// spawned ahead of both services: there is nothing to find yet, and a failure
/// then would stand for the life of the process.
fn requestService(kind: LookupKind) void {
    if (g_lookup_kind != .none) return;
    const name = switch (kind) {
        .fsmgr => "fs.vfs",
        .volmgr => "volume",
        .none => return,
    };
    const args = driver.packName16(name);
    const id = nextRequestId();
    if (driver.send(
        g_proc_endpoint,
        endpoint(),
        op.SVC_IPC_LOOKUP_REQ,
        id,
        args[0],
        args[1],
        args[2],
        args[3],
    ) != 0) {
        if (kind == .fsmgr) failQueuedChanges();
        return;
    }
    g_lookup_kind = kind;
    g_lookup_id = id;
}

/// The process manager has answered a service lookup.
///
/// A lookup that finds nothing fails every queued change rather than latching:
/// the next rescan asks again, because a service that was not running a minute
/// ago may be running now.
fn handleServiceLookup(msg: *const co.IpcMessage) void {
    if (g_lookup_kind == .none or msg.request_id != g_lookup_id) return;
    if (msg.source != g_proc_endpoint) return;
    const kind = g_lookup_kind;
    g_lookup_kind = .none;
    g_lookup_id = 0;

    const raw: u32 = @bitCast(msg.arg0);
    const found = msg.type == op.SVC_IPC_LOOKUP_RESP and raw != 0xFFFFFFFF and msg.arg0 > 0;
    if (kind == .volmgr) {
        // Advisory: a re-probe that cannot be asked for is a stale volume
        // record, not an unsafe change, so nothing is failed over it.
        if (found) g_volmgr = msg.arg0;
        // One lookup at a time: a change queued while this one was in flight
        // found `requestService(.fsmgr)` refused, and nothing else would ask
        // for fs-manager on its behalf.
        if (g_fsmgr < 0 and anyQueuedChange()) pumpChanges();
        return;
    }
    if (!found) {
        driver.log("[partition-manager] no fs-manager; nothing can say what is mounted");
        failQueuedChanges();
        return;
    }
    // The grant is per PROCESS, so it is made once with the resolution rather
    // than per request, where a second attempt would be refused as
    // ALREADY_BORROWED.
    const borrow = driver.bufferBorrow(msg.arg0, g_mounts_bid, driver.BUFFER_GRANT_WRITE) orelse {
        driver.log("[partition-manager] mounts buffer grant failed; no partition can be changed");
        failQueuedChanges();
        return;
    };
    g_mounts_borrow = borrow;
    g_fsmgr = msg.arg0;
    pumpChanges();
}

/// Whether a change is waiting for its mount check (.mountwait).
fn anyQueuedChange() bool {
    for (&g_changes) |*c| {
        if (c.in_use and c.stage == .mountwait) return true;
    }
    return false;
}

/// Refuse every change that has not started, which is what a rescan reports
/// when nothing can tell it whether a partition is mounted.
fn failQueuedChanges() void {
    for (&g_changes, 0..) |*c, slot| {
        if (c.in_use and c.stage == .mountwait) finishChange(slot, true);
    }
}

/// Ask the volume manager to re-probe the device behind a partition whose
/// descriptor changed.
///
/// Without it the volume layer keeps the geometry, filesystem type, label and
/// UUID it read at first publish. Nothing else prompts a re-probe: a device is
/// probed when it ARRIVES under the `block` class, and a partition that changed
/// keeps its registration precisely so that no arrival is generated.
/// Fire-and-forget -- the rescan does not wait on it, because a stale volume
/// record is a worse answer than a late one but not a reason to withhold the
/// reply to the change that caused it.
fn requestVolumeRescan(block_instance: u32) void {
    if (g_volmgr < 0) {
        // Resolved for next time. Nothing waits on it: a stale volume record is
        // a wrong answer to a later question, not a hazard to this change.
        requestService(.volmgr);
        return;
    }
    _ = driver.send(
        g_volmgr,
        endpoint(),
        op.VOLUME_IPC_RESCAN_REQ,
        nextRequestId(),
        @bitCast(block_instance),
        0,
        0,
        0,
    );
}

/// fs-manager has answered a mount check.
///
/// `listed` is false for an error reply, which is not an answer: a table that
/// could not be produced says nothing about what is mounted, and is treated
/// exactly like "yes, it is mounted". There is no error here that means "no",
/// which is the whole difference from the volume claim this replaced -- that
/// one had NO_SUCH_UNIT, and reading it as permission is what retired a live
/// mount whose volume the volume manager had failed to probe.
fn handleMountsReply(msg: *const co.IpcMessage, listed: bool) void {
    const slot = changeByRequest(msg.request_id) orelse return;
    const c = &g_changes[slot];
    if (c.stage != .mountcheck) return;
    // A request id is a number another process can guess. The reply has to come
    // from the peer the question was put to, or a forged one could walk a
    // partition straight past the only check that protects a live mount.
    if (msg.source != g_fsmgr) return;
    loop().cancelTimer(&g_mountcheck_timer);
    const part = &g_parts[c.part];

    if (!listed) {
        refuseChange(slot, "the mount table could not be read");
        return;
    }
    const size: usize = if (msg.arg0 > 0) @intCast(msg.arg0) else 0;
    if (size == 0 or size > g_mounts.len) {
        refuseChange(slot, "the mount table came back unusable");
        return;
    }
    if (!driver.bufferReadBytes(g_mounts_bid, g_mounts[0..size], 0)) {
        refuseChange(slot, "the mount table could not be read back");
        return;
    }
    if (mnt.mountedOn(g_mounts[0..size], idSlice(&part.desc.canonical_id))) {
        refuseChange(slot, "a filesystem is mounted on it");
        return;
    }

    if (c.kind == .update) {
        // Nothing is mounted on it, so the window may move. Applied here rather
        // than at the diff, which is the entire point of the queue.
        part.lba_start = c.lba_start;
        part.lba_count = c.lba_count;
        part.desc = c.desc;
        announcePartition(part, c.part, g_devmgr);
        requestVolumeRescan(part.instance);

        var line = driver.Line{};
        _ = line.str("[partition-manager] partition moved id=").str(idSlice(&part.desc.canonical_id));
        _ = line.str(" lba=").dec(part.lba_start).str(" count=").dec(part.lba_count);
        line.end();
        finishChange(slot, false);
        return;
    }

    c.stage = .unpublish;
    c.request_id = nextRequestId();
    const id = idSlice(&part.desc.canonical_id);
    const offset: u32 = @intCast(slot * driver.BLOCK_ID_MAX);
    if (driver.send(
        g_devmgr,
        endpoint(),
        op.DEVMGR_UNPUBLISH_BLOCK_DEVICE,
        c.request_id,
        g_retire_bid,
        @intCast(offset),
        @intCast(id.len + 1),
        0,
    ) != 0) {
        finishChange(slot, true);
        return;
    }
    pumpChanges();
}

/// End a change as refused, saying why. The partition is left exactly as it
/// was, which for an update means it keeps describing the window it did.
fn refuseChange(slot: usize, reason: []const u8) void {
    const c = &g_changes[slot];
    var line = driver.Line{};
    _ = line.str("[partition-manager] ");
    _ = line.str(if (c.kind == .retire) "retire" else "update");
    _ = line.str(" refused for ").str(idSlice(&g_parts[c.part].desc.canonical_id));
    _ = line.str("; ").str(reason);
    line.end();
    finishChange(slot, true);
}

fn claimChange() ?usize {
    for (&g_changes, 0..) |*c, i| {
        if (!c.in_use) return i;
    }
    return null;
}

/// The change acting on `part_index`, if one is in flight.
fn changeOfPart(part_index: usize) ?usize {
    for (&g_changes, 0..) |*c, i| {
        if (c.in_use and c.part == part_index) return i;
    }
    return null;
}

fn changeByRequest(request_id: i32) ?usize {
    for (&g_changes, 0..) |*c, i| {
        if (c.in_use and c.request_id == request_id) return i;
    }
    return null;
}

/// The device manager has answered a withdrawal.
///
/// NO_SUCH_RECORD is not a refusal. It is what an inventory says about a device
/// it already dropped, which is exactly the state a retirement left behind when
/// its class unregister failed after this stage succeeded. Starting over then
/// would stop here forever and never finish removing the class registration, so
/// the record being absent is read as this stage already done.
fn handleUnpublishReply(msg: *const co.IpcMessage) void {
    const slot = changeByRequest(msg.request_id) orelse return;
    const c = &g_changes[slot];
    if (c.stage != .unpublish) return;
    if (msg.source != g_devmgr) return;
    const part = &g_parts[c.part];

    if (msg.arg0 != 0 and msg.arg0 != status.WASMOS_ERR_DEVMGR_NO_SUCH_RECORD) {
        var line = driver.Line{};
        _ = line.str("[partition-manager] retire refused for ").str(idSlice(&part.desc.canonical_id));
        _ = line.str(" code=").dec(@as(u32, @bitCast(msg.arg0)));
        line.end();
        finishChange(slot, true);
        return;
    }

    c.stage = .unregister;
    c.request_id = nextRequestId();
    if (!c.class.start(g_proc_endpoint, endpoint(), "block", part.instance, c.request_id)) {
        // Out of the inventory but still in the class. Reported as a refusal
        // because the retirement did not complete, and logged because the two
        // views of this device now disagree -- a retry resumes from here,
        // because the inventory answering NO_SUCH_RECORD above is read as this
        // stage already done.
        var line = driver.Line{};
        _ = line.str("[partition-manager] class retire could not be sent for ");
        _ = line.str(idSlice(&part.desc.canonical_id));
        line.end();
        finishChange(slot, true);
    }
}

/// The process manager has answered a class withdrawal. `ok` is false when it
/// refused, which leaves the device out of the inventory but still registered.
fn finishClassRetire(slot: usize, ok: bool) void {
    const c = &g_changes[slot];
    if (c.stage != .unregister) return;
    if (!ok) {
        var line = driver.Line{};
        _ = line.str("[partition-manager] class retire refused for ");
        _ = line.str(idSlice(&g_parts[c.part].desc.canonical_id));
        line.end();
        finishChange(slot, true);
        return;
    }
    var line = driver.Line{};
    _ = line.str("[partition-manager] partition retired id=");
    _ = line.str(idSlice(&g_parts[c.part].desc.canonical_id));
    line.end();
    g_parts[c.part].register.release();
    g_parts[c.part] = .{};
    if (g_part_count > 0) g_part_count -= 1;
    finishChange(slot, false);
}

/// Release a change's slot and account for it against the rescan that scheduled
/// it, answering that rescan when it was the last one outstanding.
fn finishChange(slot: usize, refused: bool) void {
    const c = &g_changes[slot];
    const rescan = c.rescan;
    const was_checking = c.stage == .mountcheck;
    if (was_checking) loop().cancelTimer(&g_mountcheck_timer);
    c.class.release();
    c.* = .{};
    // A change that ended while holding the mount stage leaves it free, and the
    // queue behind it would otherwise never move.
    if (was_checking) pumpChanges();
    const index = rescan orelse return;
    settleRescan(index, refused);
}

/// Count one of a rescan's retirements or registrations as settled, and answer
/// the rescan when it was the last one outstanding.
fn settleRescan(index: usize, refused: bool) void {
    const pending = &g_rescans.items[index];
    if (!pending.in_use) return;
    if (refused) pending.refused += 1;
    pending.settled += 1;
    if (pending.diffed and pending.settled >= pending.scheduled) completeRescan(index);
}

/// Record that one partition of a rescan could not be reconciled at all -- a
/// change that would not start, or an addition with no slot for it.
///
/// Counted as scheduled AND settled, so it reaches the caller's count without
/// the rescan waiting on a reply that will never come.
fn noteIncomplete(index: usize) void {
    const pending = &g_rescans.items[index];
    if (!pending.in_use) return;
    pending.scheduled += 1;
    pending.settled += 1;
    pending.refused += 1;
}

fn claimRescan() ?usize {
    for (g_rescans.items, 0..) |*s, i| {
        if (!s.in_use) return i;
    }
    g_rescans.append(std.heap.wasm_allocator, .{}) catch return null;
    return g_rescans.items.len - 1;
}

/// Whether a rescan of `disk_index` is already running. A second one would
/// diff against a table the first is still reconciling.
fn rescanInFlight(disk_index: usize) bool {
    for (g_rescans.items) |*s| {
        if (s.in_use and s.disk == disk_index) return true;
    }
    return false;
}

fn partitionsOn(disk_index: usize) u32 {
    var n: u32 = 0;
    for (&g_parts) |*p| {
        if (p.in_use and p.disk == disk_index) n += 1;
    }
    return n;
}

/// Answer a rescan and release its slot.
fn completeRescan(index: usize) void {
    const pending = &g_rescans.items[index];
    const count = partitionsOn(pending.disk);
    if (pending.reply_to >= 0) {
        _ = driver.send(
            pending.reply_to,
            endpoint(),
            op.PARTITION_IPC_RESP,
            pending.reply_id,
            0,
            @intCast(count),
            @intCast(pending.refused),
            0,
        );
    }
    var line = driver.Line{};
    _ = line.str("[partition-manager] rescanned ").str(idSlice(&g_disks.items[pending.disk].canonical_id));
    _ = line.str(" partitions=").dec(count);
    if (pending.refused > 0) _ = line.str(" unreconciled=").dec(pending.refused);
    line.end();
    pending.* = .{};
}

fn rescanError(dest: i32, request_id: i32, code: i32) void {
    _ = driver.send(dest, endpoint(), op.PARTITION_IPC_ERROR, request_id, code, 0, 0, 0);
}

// --- async service contract --------------------------------------------------

/// Definition of one async WASM guest, mirroring `wasmos_sys_wasm_async_config_t`.
/// The runtime, root task, event loop and reply endpoint are scratch the libsys
/// runner fills in; only `resume`, `prepare` and `user` are inputs.
const AsyncServiceConfig = extern struct {
    runtime: co.Runtime = .{},
    root: co.Coroutine = .{},
    event_loop: co.EventLoop = .{},
    reply_endpoint: i32 = 0,
    @"resume": ?co.TaskResume = null,
    prepare: ?*const fn (?*anyopaque, i32, i32, i32, i32) callconv(.c) void = null,
    user: ?*anyopaque = null,
};

export var wasmos_async_service: AsyncServiceConfig = .{
    .@"resume" = rootTask,
    .prepare = prepare,
};

fn loop() *co.EventLoop {
    return &wasmos_async_service.event_loop;
}

/// The endpoint the runner created. Every partition is served on it and every
/// disk is reached from it: a request names its target, so one endpoint carries
/// what an earlier design gave a fan-out of them.
fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

// --- forwarding --------------------------------------------------------------

fn findPartition(instance: u32) ?*Partition {
    for (&g_parts) |*p| {
        if (p.in_use and p.instance == instance) return p;
    }
    return null;
}

fn sendError(dest: i32, request_id: i32, code: i32) void {
    _ = driver.send(dest, endpoint(), op.BLOCK_IPC_ERROR, request_id, code, 0, 0, 0);
}

/// Answer IDENTIFY for one of our partitions by writing its descriptor into the
/// CLIENT's buffer, exactly as a disk backend answers for a disk. A client
/// cannot tell the two apart, which is the point.
fn handleIdentify(msg: *const co.IpcMessage) void {
    const part = findPartition(@bitCast(msg.arg0)) orelse {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT);
        return;
    };
    if (msg.arg1 <= 0) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
        return;
    }
    // Only a buffer the SENDER lent: the kernel would admit the write on any
    // WRITE grant this driver holds, a filesystem's staging buffer among them.
    _ = driver.bufferLentBorrow(msg.arg1, msg.source, driver.BUFFER_GRANT_WRITE) catch {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NOT_LENT);
        return;
    };
    const raw: [*]const u8 = @ptrCast(&part.desc);
    if (!driver.bufferWrite(msg.arg1, raw[0..@sizeOf(driver.BlockDescriptor)], 0)) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NO_DESCRIPTOR);
        return;
    }
    _ = driver.send(
        msg.source,
        endpoint(),
        op.BLOCK_IPC_IDENTIFY_RESP,
        msg.request_id,
        0,
        @intCast(@sizeOf(driver.BlockDescriptor)),
        0,
        0,
    );
}

/// Forward a transfer to the disk under the addressed partition.
///
/// The client's request is copied with three edits: `target` becomes the DISK's
/// instance, `lba` is rebased onto the partition's window, and the destination's
/// grant is REBORROWED to the disk. The client's pages are still what the
/// device writes — a partition costs an IPC hop, not a copy.
///
/// The destination must be a transfer buffer the client lent this driver; the
/// retired physical-address kind is refused with DESTINATION_KIND, and a buffer
/// the sender did not lend with NOT_LENT. The grant reborrowed is the one
/// `bufferLentBorrow` resolves for the sender, never the `dst_borrow_id` the
/// request names: a borrow is held per context, so that id names a grant
/// between the CLIENT and THIS driver at best, and another client's grant to
/// this driver at worst. `bufferReborrow` mints the disk a handle of its own
/// within the rights this driver was given, and the chain cascade-revokes:
/// whatever the client drops takes the disk's access with it.
///
/// Rights are narrowed to the direction of the transfer. A read needs WRITE on
/// the destination and a write needs READ, and granting only that keeps a
/// backing device from touching a client buffer in the direction its request
/// never asked for.
///
/// A flush (BLOCK_IPC_FLUSH_REQ) travels the same path with `target` as its
/// only edit: it names no sectors and no destination, so there is no window to
/// rebase or clamp and nothing to reborrow. It commits the whole disk's write
/// cache, which covers every partition on it -- a superset of what the client
/// asked for, and the only form of the guarantee a disk offers.
fn handleTransfer(msg: *const co.IpcMessage) void {
    const is_flush = msg.type == op.BLOCK_IPC_FLUSH_REQ;
    var req = driver.BlockRequest{};
    if (msg.arg0 <= 0 or msg.arg1 < 0 or
        msg.arg2 < @as(i32, @intCast(@sizeOf(driver.BlockRequest))))
    {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
        return;
    }
    // The descriptor is read only from a buffer the sender lent READ: the kernel
    // would admit the read on any grant this driver holds, so without the check
    // one client could have this driver forward a descriptor another wrote.
    _ = driver.bufferLentBorrow(msg.arg0, msg.source, driver.BUFFER_GRANT_READ) catch {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NOT_LENT);
        return;
    };
    if (!driver.bufferRead(msg.arg0, &req, msg.arg1)) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
        return;
    }
    if (req.version != driver.BLOCK_REQUEST_VERSION) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_VERSION);
        return;
    }
    const part = findPartition(req.target) orelse {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT);
        return;
    };

    // A transfer's destination is a transfer buffer the SENDER lent this driver,
    // with the right the direction needs -- WRITE to land a read, READ to take
    // a write from -- and the grant reborrowed downstream is the one the kernel
    // says it made, never a borrow id the request names. A physical address is
    // refused outright: forwarded, it pointed the disk's device at memory nobody
    // granted.
    var up_borrow: i32 = -1;
    if (!is_flush) {
        if (req.dst_kind != driver.BLOCK_DST_XFER_BUFFER) {
            sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_DESTINATION_KIND);
            return;
        }
        const right = if (msg.type == op.BLOCK_IPC_WRITE_REQ) driver.BUFFER_GRANT_READ else driver.BUFFER_GRANT_WRITE;
        up_borrow = driver.bufferLentBorrow(req.dst_buffer_id, msg.source, right) catch {
            sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NOT_LENT);
            return;
        };
    }

    // The bounds clamp. A request starting past the window addresses another
    // volume's sectors, so it is refused rather than truncated; one that merely
    // runs off the end is shortened, and the reply reports what was moved.
    if (!is_flush) {
        if (req.lba >= part.lba_count or req.sector_count == 0) {
            sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
            return;
        }
        const room = part.lba_count - req.lba;
        if (req.sector_count > room) req.sector_count = @intCast(room);
    }

    const disk = &g_disks.items[part.disk];
    const live = diskLive(part.disk);
    if (!live and !holdOpen(part.disk)) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_GONE);
        return;
    }

    // The client pays for what it keeps outstanding (inflight.zig, "The client
    // pays"): charged to the context owning the sender's endpoint, which the
    // kernel answers, and to the destination the lend check above confirmed.
    // The kernel's own code is passed on when it names no owner. Admission
    // first registers the client's end with the kernel, so what it leaves is
    // released by owner (`handleHangup`): a client already ended is dropped
    // unanswered, and an await the kernel refuses refuses the transfer with
    // its code.
    const client_ctx = driver.endpointOwner(msg.source);
    if (client_ctx <= 0) {
        sendError(msg.source, msg.request_id, if (client_ctx < 0) client_ctx else status.WASMOS_NOENT);
        return;
    }
    const admission = g_inflight.admit(.{
        .client = msg.source,
        .client_request_id = msg.request_id,
        .client_ctx = client_ctx,
        .disk = part.disk,
        .req_type = msg.type,
        .flush = is_flush,
        .dst_buffer = req.dst_buffer_id,
    }) catch |err| {
        const code = switch (err) {
            // Its hangup is still queued: nobody is left to answer.
            error.ClientGone => return,
            error.Busy => status.WASMOS_ERR_BLOCK_DEV_BUSY,
            error.OutOfMemory, error.Refused => |e| inflightCode(e),
        };
        sendError(msg.source, msg.request_id, code);
        return;
    };
    var queued = false;
    const slot = switch (admission) {
        .send => |e| e,
        .queue => |e| blk: {
            queued = true;
            break :blk e;
        },
        // Answered by the completion of the client's FLUSH it joined.
        .joined => return,
    };

    req.target = disk.instance;
    if (is_flush) {
        req.lba = 0;
        req.sector_count = 0;
        req.dst_buffer_id = 0;
        req.dst_borrow_id = 0;
    } else {
        req.lba += part.lba_start;
    }

    // Staged in this transfer's OWN slot: the disk reads the descriptor when it
    // reaches the message, and other transfers may be forwarded before then.
    // The destination still names the client's grant here; `forward` replaces
    // it with the disk's.
    const raw: [*]const u8 = @ptrCast(&req);
    if (!driver.bufferWrite(slot.req_buffer, raw[0..@sizeOf(driver.BlockRequest)], slot.req_offset)) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NOT_READY);
        return;
    }

    // Field by field: replacing the entry would reset its slot. `admit` set
    // the client's identity and destination.
    slot.up_borrow_id = up_borrow;
    slot.sectors = req.sector_count;
    slot.resp_type = switch (msg.type) {
        op.BLOCK_IPC_WRITE_REQ => op.BLOCK_IPC_WRITE_RESP,
        op.BLOCK_IPC_FLUSH_REQ => op.BLOCK_IPC_FLUSH_RESP,
        else => op.BLOCK_IPC_READ_RESP,
    };
    g_inflight.activate(slot);

    if (queued) {
        // Sent when the client's FLUSH on the wire completes (`endTransfer`).
        g_inflight.queue(slot);
        return;
    }
    if (!live) {
        g_inflight.hold(slot);
        noteHold(part.disk);
        armHoldTimer();
        return;
    }
    const code = forward(slot);
    if (code != 0) endTransfer(slot, .{ .code = code });
}

/// Submit an entry already staged: forward it while its disk has a driver,
/// hold it while the disk's hold window is open, and otherwise end it GONE.
fn submit(slot: *inf.Inflight) void {
    if (diskLive(slot.disk)) {
        const code = forward(slot);
        if (code != 0) endTransfer(slot, .{ .code = code });
        return;
    }
    if (holdOpen(slot.disk)) {
        g_inflight.hold(slot);
        noteHold(slot.disk);
        armHoldTimer();
        return;
    }
    endTransfer(slot, .{ .code = status.WASMOS_ERR_BLOCK_DEV_GONE });
}

/// How a transfer ended, for each of its recipients: a reply of type
/// `resp_type` carrying `moved` in arg1 when `code` is 0, else an error.
const Outcome = struct {
    code: i32 = 0,
    moved: i32 = 0,
    resp_type: i32 = 0,
};

fn answer(outcome: *const Outcome, r: inf.Recipient) void {
    if (outcome.code != 0) {
        sendError(r.endpoint, r.request_id, outcome.code);
    } else {
        _ = driver.send(r.endpoint, endpoint(), outcome.resp_type, r.request_id, 0, outcome.moved, 0, 0);
    }
}

/// End `slot` with `outcome`: answer each of its recipients once, free the
/// entry, and submit the client's FLUSH queued behind it. Every way a transfer
/// ends -- its reply, a send or resend that failed, the close of its hold
/// window -- comes through here.
fn endTransfer(slot: *inf.Inflight, outcome: Outcome) void {
    const o = Outcome{ .code = outcome.code, .moved = outcome.moved, .resp_type = slot.resp_type };
    if (g_inflight.finish(slot, &o, answer)) |next| submit(next);
}

/// Send the transfer staged in `slot` to its disk's current driver. A zero-copy
/// destination is reborrowed to that driver and the descriptor rewritten to
/// name the new grant, which is what lets a resend after a restart reach the
/// client's pages: the ended driver's grant ended with it. Returns 0, or the
/// packed code the client is to be answered with; on failure nothing is left
/// lent or on the wire.
fn forward(slot: *inf.Inflight) i32 {
    const disk = &g_disks.items[slot.disk];
    // The disk reads the descriptor out of the slot's chunk, which it may do
    // only once that chunk is lent to it.
    g_inflight.lendTo(slot, disk.endpoint) catch |err| return inflightCode(err);
    var down_borrow: i32 = -1;
    if (slot.up_borrow_id > 0) {
        const flags: i32 = if (slot.req_type == op.BLOCK_IPC_WRITE_REQ)
            driver.BUFFER_GRANT_READ
        else
            driver.BUFFER_GRANT_WRITE;
        // TODO(#1144): bufferReborrow drops the kernel's code, so every refused
        // reborrow is answered INACTIVE_BORROW and the sender cannot tell why.
        down_borrow = driver.bufferReborrow(disk.endpoint, slot.up_borrow_id, flags) orelse
            return status.WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
        var req = driver.BlockRequest{};
        if (!driver.bufferRead(slot.req_buffer, &req, @intCast(slot.req_offset))) {
            driver.bufferUnborrow(down_borrow);
            return status.WASMOS_ERR_BLOCK_DEV_NOT_READY;
        }
        req.dst_borrow_id = down_borrow;
        const raw: [*]const u8 = @ptrCast(&req);
        if (!driver.bufferWrite(slot.req_buffer, raw[0..@sizeOf(driver.BlockRequest)], slot.req_offset)) {
            driver.bufferUnborrow(down_borrow);
            return status.WASMOS_ERR_BLOCK_DEV_NOT_READY;
        }
    }

    const down_id = nextRequestId();
    if (driver.send(
        disk.endpoint,
        endpoint(),
        slot.req_type,
        down_id,
        slot.req_buffer,
        @intCast(slot.req_offset),
        @intCast(@sizeOf(driver.BlockRequest)),
        0,
    ) != 0) {
        if (down_borrow >= 0) driver.bufferUnborrow(down_borrow);
        return status.WASMOS_ERR_BLOCK_DEV_NOT_READY;
    }
    g_inflight.sent(slot, down_id, down_borrow, disk.endpoint);
    return 0;
}

/// Relay a backing device's reply to whoever asked for it, under the request id
/// THEY used. A reply nobody is waiting for is dropped rather than forwarded:
/// the downstream id space is ours, so an unmatched one is our bug and not
/// something a client should be told about.
fn handleDownstreamReply(msg: *const co.IpcMessage) void {
    const slot = g_inflight.findByDownId(msg.request_id) orelse return;
    // The device is done with the client's buffer, so its access ends here --
    // before the client is told, since the reply is what frees the client to
    // reuse the buffer and a grant still standing would refuse the next request.
    // Dropped on the error path too: a refused transfer leaves the grant behind
    // just as surely as a served one.
    if (slot.down_borrow_id >= 0) {
        driver.bufferUnborrow(slot.down_borrow_id);
    }
    if (msg.type == op.BLOCK_IPC_ERROR) {
        endTransfer(slot, .{ .code = msg.arg0 });
    } else {
        endTransfer(slot, .{ .moved = msg.arg1 });
    }
}

/// An existence event for the `block` class: arg0 names the kind, arg1 the
/// instance, arg2 the provider's endpoint, arg3 its pid.
///
/// For a disk already probed, the events follow its DRIVER, not the disk. One
/// instance has one live provider, so a REMOVE naming the disk's endpoint is
/// its driver ending, and an ADD naming another endpoint is a new instance of
/// that driver serving the same disk. The disk's content did not change, so it
/// is rebound rather than probed again, and its partitions -- and every mount
/// on them -- stay as they are.
///
/// A disk whose driver is gone for good is not retired: retiring means
/// unregistering the partitions published from it and telling the device
/// manager they are gone, which is a teardown path with no caller today. Its
/// partitions stay published; once the hold window has closed they fail every
/// transfer with WASMOS_ERR_BLOCK_DEV_GONE until a driver serves the disk
/// again.
/// TODO: retire a disk's partitions when its driver is gone for good -- a
/// supervised unit that gave up, or a driver that unregistered without ending.
fn handleClassEvent(msg: *const co.IpcMessage) void {
    const instance: u32 = @bitCast(msg.arg1);
    if (diskIndex(instance)) |index| {
        if (msg.arg0 == @as(i32, @intCast(abi.SVC_CLASS_EVENT_REMOVE))) {
            if (msg.arg2 == g_disks.items[index].endpoint) diskGone(index);
        } else if (msg.arg0 == @as(i32, @intCast(abi.SVC_CLASS_EVENT_ADD)) and
            msg.arg2 >= 0 and msg.arg2 != g_disks.items[index].endpoint)
        {
            diskRebind(index, msg.arg2);
        }
        return;
    }
    if (msg.arg0 != @as(i32, @intCast(abi.SVC_CLASS_EVENT_ADD))) return;
    noteArrival(instance, msg.arg2);
}

/// WASMOS_IPC_HANGUP: arg0 names the endpoint whose owner ended, arg1 the
/// context that ended (doc 09, "Peer Hangup"). Owed for every disk driver this
/// process has sent to, and for the one `diskLive` last awaited, so it usually
/// lands before the registry's REMOVE does; for fs-manager, through the await
/// every mount check registers (`askMounts`); and for every client, through
/// the await each transfer registers (`inf.Table.admit`). A context with
/// several such endpoints owes one hangup per endpoint; the first releases
/// everything its endpoints left, and the rest find nothing.
fn handleHangup(msg: *const co.IpcMessage) void {
    if (g_fsmgr >= 0 and msg.arg0 == g_fsmgr) fsmgrGone();
    for (g_disks.items, 0..) |*d, i| {
        if (d.in_use and d.endpoint >= 0 and d.endpoint == msg.arg0) diskGone(i);
    }
    forgetBackend(msg.arg0);
    // A client: what any of its endpoints left outstanding is released by
    // owner (doc 35, obligation 5), and nothing is sent to its endpoint ids
    // again.
    if (msg.arg1 > 0) g_inflight.releaseClient(msg.arg1);
    armHoldTimer();
}

/// True when the disk at `index` has a live driver. The await registered here
/// is refused with NOENT when the driver's endpoint has no live owner -- an end
/// whose hangup is still queued behind this request -- and the disk is then
/// marked gone at once, so nothing is sent to an endpoint id the next process
/// may own.
fn diskLive(index: usize) bool {
    const disk = &g_disks.items[index];
    if (disk.endpoint < 0) return false;
    if (driver.peerAwait(endpoint(), disk.endpoint) == status.WASMOS_NOENT) {
        diskGone(index);
        return false;
    }
    return true;
}

/// The disk at `index` lost its driver, and its hold window opens. Every
/// transfer forwarded to that driver is held for the disk's next one
/// (abi/constants.yaml, block_hold): the disk is the same disk once a successor
/// serves it, so the transfer is resent there rather than failed. Holding stalls
/// nothing else -- fs-manager never waits on the filesystem above, so the
/// restarted driver's own module read from /wasmos is served meanwhile. The disk
/// keeps its partitions and waits for `diskRebind`.
fn diskGone(index: usize) void {
    const disk = &g_disks.items[index];
    const server = disk.endpoint;
    if (server < 0) return;
    disk.endpoint = -1;
    disk.hold_deadline = now() +% holdTicks();
    // A queued FLUSH stays queued behind the one it waits for, which is held.
    var it = g_inflight.iterator();
    while (it.next()) |slot| {
        if (!slot.onWire() or slot.disk != index) continue;
        // The driver's grant ended with it; the resend makes a new one.
        if (slot.down_borrow_id >= 0) driver.bufferUnborrow(slot.down_borrow_id);
        g_inflight.hold(slot);
        noteHold(index);
    }
    armHoldTimer();
    // The backend may still serve another disk, so its grants are forgotten
    // only when none of ours is left on it; its end forgets them regardless.
    for (g_disks.items) |*d| {
        if (d.in_use and d.endpoint == server) return;
    }
    forgetBackend(server);
}

/// Stop treating `ep` as a backend this process has lent to: the next disk it
/// serves goes through `grantBackend` again. The in-flight chunks' lends made
/// through `ep` belong to its process, so they pass to another endpoint of that
/// process still serving a disk, whose transfers on the wire read from them;
/// with none left they are dropped -- unborrowed while the process is alive --
/// so the next transfer to it lends afresh instead of being refused
/// ALREADY_BORROWED by a borrow its process still holds (inflight.zig,
/// `forgetEndpoint`).
fn forgetBackend(ep: i32) void {
    g_backends.forget(ep);
    g_inflight.forgetEndpoint(ep, servingSibling(ep));
}

/// An endpoint other than `ep`, owned by the same live process, that still
/// serves one of the disks; null when there is none or `ep` has no live owner.
fn servingSibling(ep: i32) ?i32 {
    const ctx = driver.endpointOwner(ep);
    if (ctx <= 0) return null;
    for (g_disks.items) |*d| {
        if (!d.in_use or d.endpoint < 0 or d.endpoint == ep) continue;
        if (driver.endpointOwner(d.endpoint) == ctx) return d.endpoint;
    }
    return null;
}

/// A new instance of the disk's driver serves it at `ep`: lend it the probe
/// buffers, forward to it from now on, and resend what the disk held, each
/// resend lending its chunk to `ep` (`forward`). A held transfer that cannot be
/// resent is answered with the reason. `ep` may have ended already, found so
/// before a resend or by the submit of the FLUSH queued behind a transfer that
/// was answered (`endTransfer`, `diskLive`), which holds the disk's transfers
/// again and leaves it without a driver; the resend stops there, and what is
/// still held waits for the next successor.
fn diskRebind(index: usize, ep: i32) void {
    diskGone(index);
    grantBackend(ep);
    const disk = &g_disks.items[index];
    disk.endpoint = ep;
    disk.gone = false;
    disk.hold_logged = false;
    var line = driver.Line{};
    _ = line.str("[partition-manager] disk id=").str(idSlice(&disk.canonical_id));
    _ = line.str(" follows its restarted driver");
    line.end();
    while (diskLive(index)) {
        const slot = g_inflight.nextHeld(index) orelse break;
        const code = forward(slot);
        if (code != 0) endTransfer(slot, .{ .code = code });
    }
    armHoldTimer();
}

// --- holding across a driver restart -------------------------------------------

/// How often the loop wakes to age held transfers. The hold window is
/// WASMOS_BLOCK_HOLD_MS, so this bounds how far past it a held one is failed.
const HOLD_POLL_MS: i32 = 500;

/// Ticks in the hold window, rounded up as the kernel rounds a millisecond
/// window, so the hold is never shorter than WASMOS_BLOCK_HOLD_MS.
fn holdTicks() u32 {
    const ms: u64 = @intCast(abi.WASMOS_BLOCK_HOLD_MS);
    const hz: u64 = @intCast(abi.WASMOS_SCHED_TICK_HZ);
    return @intCast((ms * hz + 999) / 1000);
}

fn now() u32 {
    return @bitCast(imports.sched_ticks());
}

/// True once the disk's hold window has closed. Compared as a signed
/// difference, so it holds across the tick counter's wrap.
fn windowClosed(disk: *const Disk) bool {
    const diff: i32 = @bitCast(now() -% disk.hold_deadline);
    return diff >= 0;
}

/// Whether a transfer to the disk at `index`, which has no live driver, is to be
/// held: true while its hold window is open. A window found closed takes the
/// disk to be gone and fails what it held.
fn holdOpen(index: usize) bool {
    const disk = &g_disks.items[index];
    if (disk.gone) return false;
    if (windowClosed(disk)) {
        disk.gone = true;
        failHeld(index);
        return false;
    }
    return true;
}

/// Answer every transfer held for the disk at `index` with
/// WASMOS_ERR_BLOCK_DEV_GONE and free its entry.
fn failHeld(index: usize) void {
    while (g_inflight.nextHeld(index)) |slot| {
        endTransfer(slot, .{ .code = status.WASMOS_ERR_BLOCK_DEV_GONE });
    }
    armHoldTimer();
}

/// Close the hold window of every disk whose driver is not back in time.
/// Called from the loop's timeout, which fires only when the loop is idle, and
/// after every message, so traffic cannot keep a held transfer past its window.
fn expireHolds() void {
    if (!g_inflight.anyHeld()) return;
    for (g_disks.items, 0..) |*d, i| {
        if (!d.in_use or d.endpoint >= 0 or d.gone) continue;
        if (g_inflight.nextHeld(i) == null or !windowClosed(d)) continue;
        d.gone = true;
        failHeld(i);
    }
}

fn onHoldTimeout(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    expireHolds();
}

/// The loop wakes on a timer only while something is held, so an idle driver
/// parks indefinitely.
fn armHoldTimer() void {
    loop().poll_timeout_ms = if (g_inflight.anyHeld()) HOLD_POLL_MS else 0;
}

/// Report the first transfer held in an outage of the disk at `index`.
fn noteHold(index: usize) void {
    const disk = &g_disks.items[index];
    if (disk.hold_logged) return;
    disk.hold_logged = true;
    var line = driver.Line{};
    _ = line.str("[partition-manager] disk id=").str(idSlice(&disk.canonical_id));
    _ = line.str(" holds a transfer until its driver returns");
    line.end();
}

/// Queue a re-read of one disk's table (PARTITION_IPC_RESCAN_REQ). arg0 is the
/// DISK's `block` class instance.
///
/// Queued rather than served here, and answered later still. Reading a table is
/// synchronous and belongs on the root task, and the retirements it schedules
/// are answered by their own peers after that -- so the result does not exist
/// at any point this handler could return it.
fn handleRescan(msg: *const co.IpcMessage) void {
    queueArrival(@bitCast(msg.arg0), -1, true, msg.source, msg.request_id);
}

/// A reply the process manager owes a class withdrawal. SVC_IPC_ERROR carries
/// the opcode in arg0 and a packed code in arg1, and both forms carry the
/// request id, which is what ties either to its retirement.
fn handleClassRetireReply(msg: *const co.IpcMessage, ok: bool) void {
    const slot = changeByRequest(msg.request_id) orelse return;
    // Only the process manager owns a class registration, so only its answer
    // may end a withdrawal; a request id on its own is a number to guess.
    if (msg.source != g_proc_endpoint) return;
    finishClassRetire(slot, ok);
}

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    switch (msg.type) {
        op.BLOCK_IPC_IDENTIFY_REQ => handleIdentify(msg),
        op.BLOCK_IPC_READ_REQ, op.BLOCK_IPC_WRITE_REQ, op.BLOCK_IPC_FLUSH_REQ => handleTransfer(msg),
        op.BLOCK_IPC_READ_RESP,
        op.BLOCK_IPC_WRITE_RESP,
        op.BLOCK_IPC_FLUSH_RESP,
        op.BLOCK_IPC_ERROR,
        => handleDownstreamReply(msg),
        op.SVC_IPC_CLASS_EVENT => handleClassEvent(msg),
        op.WASMOS_IPC_HANGUP => handleHangup(msg),
        op.PARTITION_IPC_RESCAN_REQ => handleRescan(msg),
        op.FSMGR_IPC_QUERY_MOUNTS_RESP => handleMountsReply(msg, true),
        op.FS_IPC_ERROR => handleMountsReply(msg, false),
        op.SVC_IPC_LOOKUP_RESP => handleServiceLookup(msg),
        op.DEVMGR_UNPUBLISH_RESP => handleUnpublishReply(msg),
        op.SVC_IPC_UNREGISTER_CLASS_RESP => handleClassRetireReply(msg, true),
        op.SVC_IPC_REGISTER_RESP => if (partOfRegistration(msg.request_id)) |slot|
            handleRegisterReply(msg, slot, true),
        // SVC_IPC_ERROR answers whichever process-manager request carried this
        // id. A refused registration is matched by its id alone, because its
        // arg0 is the packed refusal code. Otherwise it is a class withdrawal,
        // or the lookup that finds the volume manager, and arg0 carries the
        // opcode it refused.
        op.SVC_IPC_ERROR => if (partOfRegistration(msg.request_id)) |slot|
            handleRegisterReply(msg, slot, false)
        else if (msg.arg0 == op.SVC_IPC_LOOKUP_REQ)
            handleServiceLookup(msg)
        else
            handleClassRetireReply(msg, false),
        else => {},
    }
    expireHolds();
}

// --- discovery ---------------------------------------------------------------

/// Lend the probe buffers to a backend, once per backend process. The request
/// buffers of forwarded transfers are lent where a transfer needs them, by
/// `forward`.
///
/// The client owns a transfer buffer and the server is a grantee, so a backend
/// cannot write a descriptor into our buffer, nor read a request out of it,
/// until we have lent it. Grants are per PROCESS, not per endpoint or per
/// device: an ATA controller serving two drives answers both on one endpoint, so
/// one grant covers them and a second attempt would be refused as
/// ALREADY_BORROWED. Deduplicating here keeps that from looking like a failure.
fn grantBackend(ep: i32) void {
    switch (g_backends.note(ep)) {
        .lend => {},
        .known => return,
        .full => {
            driver.log("[partition-manager] backend table full; a disk driver was not lent our buffers");
            return;
        },
    }
    _ = driver.bufferBorrow(ep, g_probe_bid, driver.BUFFER_GRANT_WRITE);
    _ = driver.bufferBorrow(ep, g_probe_data_bid, driver.BUFFER_GRANT_WRITE);
    _ = driver.bufferBorrow(ep, g_probe_req_bid, driver.BUFFER_GRANT_READ);
}

/// Resolve the device manager's inventory endpoint and lend it the publish
/// buffer. Resolved once; the result, including a failure, stands for the life
/// of the process.
fn resolveDevmgr() void {
    const ep = driver.lookupService(g_proc_endpoint, "devmgr.inv", nextRequestId(), 64) orelse {
        driver.log("[partition-manager] devmgr inventory unavailable; partitions unpublished to it");
        return;
    };
    // Lend the publish buffer before the first publish. Without this the device
    // manager refuses every descriptor at the read, and since a partition still
    // registers under the `block` class the failure looks cosmetic -- while
    // every SUBSYSTEM=="partition" rule in the system matches nothing, because
    // rules match the registry.
    if (g_publish_bid < 0 or
        driver.bufferBorrow(ep, g_publish_bid, driver.BUFFER_GRANT_READ) == null)
    {
        driver.log("[partition-manager] publish buffer grant failed; partitions unpublished to devmgr");
        return;
    }
    // The same for the retire buffer, which carries the canonical id of a
    // partition being withdrawn. Lent here rather than at the first retirement,
    // because a grant is per process and a second attempt is refused as
    // ALREADY_BORROWED.
    if (g_retire_bid < 0 or
        driver.bufferBorrow(ep, g_retire_bid, driver.BUFFER_GRANT_READ) == null)
    {
        driver.log("[partition-manager] retire buffer grant failed; partitions cannot be retired");
        return;
    }
    g_devmgr = ep;
}

/// Probe one `block` provider and publish whatever table it holds.
///
/// Answers whether the provider was taken on as a disk, which is not the same as
/// whether it held partitions: a disk with no table is still ours, and is still
/// counted, so a repeated arrival does not re-probe it.
fn probeProvider(instance: u32, provider_endpoint: i32) bool {
    grantBackend(provider_endpoint);

    var desc = driver.BlockDescriptor{};
    if (!identifyDisk(provider_endpoint, instance, &desc)) return false;
    if (desc.version != driver.BLOCK_DESCRIPTOR_VERSION) return false;
    // A partition is itself a `block` provider, so an enumeration -- and every
    // arrival event -- sees our own registrations. Only a whole disk carries
    // partition 0.
    if (desc.partition != 0) return false;

    const index = g_disks.items.len;
    g_disks.append(std.heap.wasm_allocator, .{
        .instance = instance,
        .endpoint = provider_endpoint,
        .sector_count = desc.lba_count,
        .canonical_id = desc.canonical_id,
        .backend = desc.backend,
        .unit = desc.unit,
        .in_use = true,
    }) catch {
        driver.log("[partition-manager] disk table could not grow; a block provider went unprobed");
        return false;
    };
    probeDisk(index);
    // Logged for every disk taken on, by the arrival drain and the discovery
    // sweep alike.
    var line = driver.Line{};
    _ = line.str("[partition-manager] disk probed id=").str(idSlice(&g_disks.items[index].canonical_id));
    _ = line.str(" disks=").dec(g_disks.items.len).str(" partitions=").dec(g_part_count);
    line.end();
    return true;
}

fn diskKnown(instance: u32) bool {
    for (g_disks.items) |d| {
        if (d.in_use and d.instance == instance) return true;
    }
    return false;
}

/// A disk's canonical id, for reporting. A class instance is a FINGERPRINT of
/// this string, so a message carrying only the instance cannot be tied back to
/// the device any other service names -- and every service names it by id.
fn diskId(instance: u32) []const u8 {
    for (g_disks.items) |*d| {
        if (d.in_use and d.instance == instance) return idSlice(&d.canonical_id);
    }
    return "?";
}

/// Record a `block` provider to be probed, and wake the root task to do it.
fn noteArrival(instance: u32, provider_endpoint: i32) void {
    queueArrival(instance, provider_endpoint, false, -1, 0);
}

/// Queue work on a disk and wake the root task.
///
/// `force` re-reads the table of a disk already known, which only a RESCAN
/// does; `reply_to` is answered once that has settled, and is negative for an
/// arrival from the class because nothing is waiting on one.
///
/// Two providers are dropped rather than probed. Our OWN endpoint, because
/// every partition we publish registers under the same class and comes back to
/// us as an arrival: probing one would send IDENTIFY to ourselves and then block
/// on a reply only our own message loop could produce, which wedges the process.
/// And an instance already in the disk table, which is what makes the overlap
/// between the subscription and the opening enumeration harmless -- but only
/// for an arrival, since re-reading a known disk is the whole of a rescan.
fn queueArrival(instance: u32, provider_endpoint: i32, force: bool, reply_to: i32, reply_id: i32) void {
    if (provider_endpoint >= 0 and provider_endpoint == endpoint()) {
        if (reply_to >= 0) rescanError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
        return;
    }
    if (!force and diskKnown(instance)) return;
    for (g_pending.items) |*a| {
        // An arrival already queued for this disk covers a rescan of it too, but
        // only once it has been upgraded to one: a queued rescan must not be
        // downgraded by a plain arrival landing behind it, and a plain arrival
        // must not answer a request nobody made.
        if (a.in_use and a.instance == instance) {
            if (reply_to >= 0 and a.reply_to < 0) {
                a.force = true;
                a.reply_to = reply_to;
                a.reply_id = reply_id;
                return;
            }
            if (reply_to >= 0) break;
            return;
        }
    }
    const arrival: Arrival = .{
        .instance = instance,
        .endpoint = provider_endpoint,
        .in_use = true,
        .force = force,
        .reply_to = reply_to,
        .reply_id = reply_id,
    };
    queued: {
        for (g_pending.items) |*a| {
            if (a.in_use) continue;
            a.* = arrival;
            break :queued;
        }
        g_pending.append(std.heap.wasm_allocator, arrival) catch {
            driver.log("[partition-manager] arrival queue could not grow; a block provider went unprobed");
            if (reply_to >= 0) rescanError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_QUEUE_FULL);
            return;
        };
    }
    if (g_root_parked) {
        g_root_parked = false;
        _ = g_wake_promise.resolve(0);
    }
}

/// The disk table index holding `instance`, if it is a disk we probed.
fn diskIndex(instance: u32) ?usize {
    for (g_disks.items, 0..) |*d, i| {
        if (d.in_use and d.instance == instance) return i;
    }
    return null;
}

/// Probe every queued arrival. Runs on the root task, which is this process's
/// own thread of control: a probe is synchronous, and running it from the
/// message handler would block the loop that handler was dispatched from.
///
/// Forwarding stalls for the duration, since the whole process blocks in each
/// downstream call. That is bounded -- one IDENTIFY plus at most 34 sector reads
/// per disk -- and it is why the arrival is queued rather than probed inline.
///
/// The bound holds only while the disk being probed is the one thing a probe
/// waits on. Anything answered by the process manager -- a class registration
/// above all -- goes out asynchronously and is finished on the message loop,
/// because the process manager reads the modules it spawns from /wasmos through
/// this process and does not answer while such a read is outstanding.
/// TODO: drive the probe over the loop's IpcFuture instead, so a disk arriving
/// under load does not pause transfers on the disks already published. That is a
/// state machine over IDENTIFY -> GPT header -> entry sectors -> MBR, not a
/// rewrite of the parser.
fn drainArrivals() void {
    var next: usize = 0;
    while (next < g_pending.items.len) : (next += 1) {
        const a = &g_pending.items[next];
        if (!a.in_use) continue;
        const instance = a.instance;
        const provider_endpoint = a.endpoint;
        const force = a.force;
        const reply_to = a.reply_to;
        const reply_id = a.reply_id;
        // Cleared BEFORE the work: the drain walks the queue while the work it
        // does can add to it, and a slot still holding the entry being served
        // would be read as a second request for the same disk.
        a.* = .{};
        if (force) {
            runRescan(instance, reply_to, reply_id);
            continue;
        }
        if (diskKnown(instance)) continue;
        _ = probeProvider(instance, provider_endpoint);
    }
}

/// Reconcile one disk against its table on the root task, and either answer the
/// caller now or leave the answer to the retirements still in flight.
fn runRescan(instance: u32, reply_to: i32, reply_id: i32) void {
    const disk_index = diskIndex(instance) orelse {
        // A disk this driver never took on. Not an error worth guessing about:
        // a caller that just wrote a table to a device we do not serve has
        // nothing here to reconcile.
        if (reply_to >= 0) rescanError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT);
        return;
    };
    if (rescanInFlight(disk_index)) {
        if (reply_to >= 0) rescanError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_QUEUE_FULL);
        return;
    }
    const slot = claimRescan() orelse {
        if (reply_to >= 0) rescanError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_QUEUE_FULL);
        return;
    };
    // Claimed before the diff, because every retirement the diff schedules is
    // stamped with this index and answers back through it.
    g_rescans.items[slot] = .{
        .reply_to = reply_to,
        .reply_id = reply_id,
        .disk = disk_index,
        .in_use = true,
    };
    rescanDisk(disk_index, slot) orelse {
        // The table could not be read, so nothing was reconciled and nothing
        // retired. Reported rather than treated as an empty table, which would
        // retire every partition of a disk that is merely unreachable.
        g_rescans.items[slot] = .{};
        if (reply_to >= 0) rescanError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_READ_FAILED);
        return;
    };
    const pending = &g_rescans.items[slot];
    if (!pending.in_use) return;
    pending.diffed = true;
    if (pending.settled >= pending.scheduled) completeRescan(slot);
}

/// Subscribe to the `block` class, then probe every disk already registered.
///
/// The subscription comes FIRST and the enumeration second, which is the order
/// that leaves no gap: a disk registering between the two fires an event that is
/// waiting when the loop starts, whereas subscribing afterwards would miss it
/// silently. The two overlapping is expected and costs nothing, because an
/// arrival for a disk already in the table is dropped.
///
/// Enumerating once was the whole defect: virtio-blk negotiates a PCI device
/// before it registers, so it publishes its disk well after this runs, and
/// without the subscription its partitions were never seen.
fn discoverDisks() void {
    resolveDevmgr();

    if (!driver.subscribeClass(g_proc_endpoint, endpoint(), "block", nextRequestId())) {
        driver.log("[partition-manager] block class subscribe failed; disks arriving later go unprobed");
    }

    // One lookup, into a buffer sized for the providers a machine registers
    // before this process starts: whole disks only, since the partitions are
    // this process's own registrations. The answer carries the class's total
    // as well as the entries that fit.
    // The class subscription does not replay the providers already registered
    // (service_class_registry_subscribe), so this lookup is what finds them.
    // TODO(#1033): the lookup is a synchronous call to the process manager
    // (#139), so it is put once rather than again with a buffer of the total's
    // size. TODO(#1278): the buffer is a fixed first ask; a total beyond it
    // leaves the providers past it unprobed until each re-registers.
    const ask: usize = 16;
    const providers: []driver.ClassEntry = std.heap.wasm_allocator.alloc(driver.ClassEntry, ask) catch {
        driver.log("[partition-manager] block provider list could not be allocated; no disks probed");
        return;
    };
    defer std.heap.wasm_allocator.free(providers);
    const total = driver.lookupClass(g_proc_endpoint, "block", providers, nextRequestId()) orelse {
        driver.log("[partition-manager] block class lookup failed; no disks probed");
        return;
    };
    const found: usize = @intCast(total);
    const seen: usize = if (found < providers.len) found else providers.len;
    if (found > providers.len) {
        var line = driver.Line{};
        _ = line.str("[partition-manager] ").dec(found);
        _ = line.str(" block providers present, probing the first ").dec(providers.len);
        line.end();
    }

    var i: usize = 0;
    while (i < seen) : (i += 1) {
        if (diskKnown(providers[i].instance)) continue;
        _ = probeProvider(providers[i].instance, @intCast(providers[i].endpoint));
    }
}
fn prepare(user: ?*anyopaque, arg0: i32, arg1: i32, arg2: i32, arg3: i32) callconv(.c) void {
    _ = user;
    _ = arg0;
    _ = arg1;
    _ = arg2;
    _ = arg3;

    loop().default_on_message = @ptrCast(&onMessage);
    loop().on_timeout = @ptrCast(&onHoldTimeout);
    g_proc_endpoint = driver.procEndpoint();

    g_probe_data_bid = driver.bufferAcquire(g_sector.len) orelse {
        driver.log("[partition-manager] probe data buffer unavailable; cannot read a partition table");
        return;
    };
    g_probe_bid = driver.bufferAcquire(@sizeOf(driver.BlockDescriptor)) orelse {
        driver.log("[partition-manager] descriptor buffer unavailable");
        return;
    };
    g_probe_req_bid = driver.bufferAcquire(@sizeOf(driver.BlockRequest)) orelse {
        driver.log("[partition-manager] probe request buffer unavailable");
        return;
    };
    g_publish_bid = driver.bufferAcquire(
        MAX_PARTITIONS * @sizeOf(driver.BlockDescriptor),
    ) orelse {
        driver.log("[partition-manager] publish buffer unavailable");
        return;
    };
    g_retire_bid = driver.bufferAcquire(MAX_PARTITIONS * driver.BLOCK_ID_MAX) orelse {
        driver.log("[partition-manager] retire buffer unavailable");
        return;
    };
    g_mounts_bid = driver.bufferAcquire(MOUNTS_BYTES) orelse {
        driver.log("[partition-manager] mounts buffer unavailable");
        return;
    };
    // An endpoint the loop refuses is never used, so nothing is sent from one
    // the loop does not take. It stays allocated: no host call destroys an
    // endpoint, and it ends with this process.
    const mounts_ep = imports.ipc_create_endpoint();
    if (mounts_ep < 0 or loop().addEndpoint(mounts_ep) != 0) {
        driver.log("[partition-manager] mount-check endpoint unavailable; changes to a partition are refused");
    } else {
        g_mounts_reply_ep = mounts_ep;
    }

    // Bind the service NAME before anything is published.
    //
    // Every partition registers under this same name as a side effect of
    // claiming its class instance, so the name exists as soon as one partition
    // does -- and on a disk with no table, never. That is precisely the disk a
    // rescan is wanted for: `fdisk` writing a FIRST table onto an unpartitioned
    // device has nothing to tell afterwards, because the manager it must reach
    // is unreachable by name. Registering here makes the name a property of the
    // service rather than of its output. Re-registration by the owner re-points
    // an entry rather than being refused, so the per-partition registrations
    // below are unaffected.
    if (driver.registerService(g_proc_endpoint, endpoint(), "partition", "", 0, nextRequestId()) == null) {
        driver.log("[partition-manager] service name registration failed; rescans cannot be requested");
    }

    discoverDisks();

    var line = driver.Line{};
    _ = line.str("[partition-manager] ready disks=").dec(g_disks.items.len);
    _ = line.str(" partitions=").dec(g_part_count);
    line.end();

    driver.notifyReady(g_proc_endpoint);
}

/// The root task probes disks that arrive after bring-up, and otherwise parks.
///
/// Transfers need nothing from it -- they are driven by messages through
/// `onMessage`, which run on the loop -- so between arrivals it is parked, and
/// the runner's poll, which blocks on the loop's select set, is what makes an
/// idle partition manager sleep rather than spin.
///
/// A stackless task is resumed from the TOP, so draining before the await is
/// what makes this a loop: `handleClassEvent` queues an arrival and settles the
/// promise, the runtime resumes here, the drain runs, and the task parks again
/// on a fresh future.
fn rootTask(user: ?*anyopaque, out_value: *usize) callconv(.c) i32 {
    _ = user;
    _ = out_value;
    drainArrivals();
    g_wake_future.init(&g_wake_promise);
    g_root_parked = true;
    switch (g_wake_future.awaitValue()) {
        .pending => return co.TaskResult.yielded,
        else => {
            // Settled before the await, or the runtime refused it. Either way
            // nothing is parked, so loop rather than claim to be.
            g_root_parked = false;
            return co.TaskResult.yielded;
        },
    }
}

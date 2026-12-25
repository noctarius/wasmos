//! virtio_blk.zig — VirtIO block-device driver, in Zig, on the coroutine runtime.
//!
//! Serves the block-device IPC interface (BLOCK_IPC_IDENTIFY_REQ,
//! BLOCK_IPC_READ_REQ, BLOCK_IPC_WRITE_REQ) on top of a legacy virtio-blk PCI
//! device, so a filesystem driver reads a virtio disk through exactly the
//! protocol it reads an ATA disk through.
//!
//! Shape: an async service, not a blocking loop
//! -------------------------------------------
//! The module's entry is `async_initialize` (libsys), which owns the reply
//! endpoint, the event loop and the coroutine runtime, and pumps them:
//!
//!     while (root is alive) { runtime.runBudget(1); if (root waiting) loop.poll(1); }
//!
//! So this file supplies two things and no loop of its own: `prepare`, which
//! does the local part of bring-up before the runtime starts and sends its
//! first request -- the rest (interrupt setup through pci-bus, the queue,
//! registration) runs as loop requests, `Bringup` -- and `rootTask`, a
//! stackless coroutine that parks on a future whenever it has nothing to do. `poll` parks
//! on the loop's select set, so an idle driver sleeps rather than spins.
//!
//! ONE endpoint carries everything. The loop drains a single receiver endpoint
//! and demultiplexes: a reply matching an in-flight request id settles its
//! future, anything else reaches the default handler. So the block service is
//! registered ON that endpoint and the interrupt is routed TO it, and
//! `onMessage` sorts client requests from completion interrupts. That is what
//! the loop is built for, and it is why the driver needs no select set, no
//! drain loop and no timed wait of its own.
//!
//! Concurrency lives in the root task, deliberately. Spawning a coroutine per
//! request would be the obvious shape and is WRONG under this runner: it polls
//! whenever the ROOT is parked, and poll blocks until an event arrives, so a
//! ready child task would sit unresumed until an unrelated message happened to
//! come in. Instead the root task owns a slot table and keeps up to
//! MAX_INFLIGHT chains on the queue at once, parking only when every slot is
//! idle.
//!
//! What virtio-blk is
//! ------------------
//! One virtqueue (the requestq, index 0). A request is a THREE-descriptor
//! chain, which is the reason `vring_alloc_chain` exists:
//!
//!     [ 16-byte header  device-readable ]  type, ioprio, sector
//!     [ data            r or w          ]  512 * count bytes
//!     [ 1-byte status   device-writable ]  0 = OK
//!
//! The direction of the middle descriptor is the whole difference between a
//! read and a write: for VIRTIO_BLK_T_IN the device writes it, for
//! VIRTIO_BLK_T_OUT the device reads it.
//!
//! Zero copy, and why the data descriptor is not this driver's memory
//! -----------------------------------------------------------------
//! A request names its destination, and the device is pointed straight at it:
//! a block-buffer destination gives a physical address, a transfer-buffer
//! destination gives a borrow this driver maps for DMA. Either way the device
//! transfers into the requester's pages and no byte is copied by any CPU. Only
//! the per-slot header and status byte live in this driver's own pinned region,
//! and together they are 17 bytes.
//!
//! Interrupts
//! ----------
//! Completion is message-signalled where the device and `pci-bus` allow it. That
//! is not a latency optimisation: this driver would otherwise be the system's
//! only INTx consumer, on a line it shares with the PIIX4 power-management
//! bridge, and an assertion nobody services re-fires on every unmask. An MSI-X
//! vector is edge-triggered and nobody else's. INTx routing remains as the
//! fallback for a device or bus service that cannot provide one.
//!
//! Transport
//! ---------
//! The device is driven over the virtio 1.x PCI transport (`virtio_modern.zig`,
//! the C transport in `wasmos/virtio_modern.h`): its registers are device
//! memory in BAR 4, granted as region 0 by the manifest's [[regions]] entry, and
//! located through the device's own capability list.
//!
//! Service identity
//! ----------------
//! Registered under the virtual class "block", so a client discovers it by
//! class without naming this driver. The concrete service name is the disk's
//! canonical id (below), because a name has one owner and every virtio disk is
//! served by its own instance of this driver: a fixed name would refuse every
//! instance after the first. The plain "block" name is not claimed; the ATA
//! driver holds it for the boot disk.
//!
//! A class instance is a DISK, and its number is an opaque FNV-1a fingerprint
//! of the disk's canonical id (`block:virtio-blk:<unit>`). One virtio-blk device
//! is one disk, so the unit in that id identifies the DEVICE: it comes from the
//! device's place on the bus, not from a counter, so two virtio-blk devices get
//! different ids instead of colliding on one instance. Both are derived rather
//! than allocated, so they are the same every boot whatever order the drivers
//! probed in. Nothing is decoded back OUT of an instance -- a client that wants
//! attributes asks IDENTIFY for a descriptor.
//!
//! The same disk is published to the device-manager inventory, which is what
//! makes it visible to a block rule at all -- without that a filesystem cannot
//! be mounted on it, however well the driver works.

const driver = @import("driver.zig");
const vring = @import("vring.zig");
const virtio = @import("virtio_modern.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");
const abi = @import("wasmos_constants.zig");

/// `WASMOS_PCI_MSI_KIND_MSIX`, as PCI_IPC_MSI_QUERY reports it in arg0. MSI-X
/// wins when a device offers both: it addresses each vector independently,
/// where plain MSI needs one aligned block of consecutive vectors.
const PCI_MSI_KIND_MSIX: i32 = 2;

/// IPC message types the kernel sends for an interrupt: 0xFF00 for a routed
/// INTx line (an ack is owed) and 0xFF01 for an MSI vector (none is).
const IPC_IRQ_EVENT_TYPE: i32 = op.WASMOS_IPC_IRQ_EVENT_TYPE;
const IPC_MSI_EVENT_TYPE: i32 = op.WASMOS_IPC_MSI_EVENT_TYPE;

/// Request id of PCI_IPC_INTX_ENABLE_REQ, which this driver sends once and whose
/// answer arrives on the loop's endpoint.
/// 0x1AF4 is the Red Hat / virtio vendor id. Both device ids below identify a
/// block device and are accepted interchangeably: 0x1001 is the transitional
/// (legacy) id, 0x1042 is 0x1040 + virtio device type 2.
const PCI_VENDOR_VIRTIO: u32 = 0x1AF4;
const PCI_DEVICE_BLK_LEGACY: u32 = 0x1001;
const PCI_DEVICE_BLK_MODERN: u32 = 0x1042;

/// The BAR holding the virtio structures, and the region the manifest grants it
/// as. QEMU places every modern structure in BAR 4; a device that does not is
/// refused by `virtio.probe`.
const VIRTIO_BAR: u8 = 4;
const VIRTIO_REGION: i32 = 0;

/// One interrupt source, one table entry: the request queue's completion.
const MSIX_ENTRY_QUEUE: u16 = 0;

/// Fields of `struct virtio_blk_config` (virtio 1.2 §5.2.4). `capacity` is the
/// device size in 512-byte sectors and is the only field this driver reads
/// unconditionally -- the rest are gated on feature bits.
const CFG_CAPACITY: u32 = 0x00;
const CFG_SIZE_MAX: u32 = 0x08;
const CFG_BLK_SIZE: u32 = 0x14;

/// Feature bits this driver reads. RO is the only one it must honour -- writing
/// a read-only device is refused rather than attempted. BLK_SIZE advertises a
/// logical block size other than 512, which this driver does not implement, so
/// it is deliberately NOT accepted: leaving the bit unset keeps the device on
/// the 512-byte sectors the block protocol is defined in.
const FEATURE_BLK_SIZE: u64 = 1 << 6;
/// The device bounds the bytes of one data segment by `size_max`. Accepted, so
/// a large read is cut to what the device takes rather than refused by it.
const FEATURE_SIZE_MAX: u64 = 1 << 1;
const FEATURE_RO: u64 = 1 << 5;
/// The device supports VIRTIO_BLK_T_FLUSH. Without it the device has no volatile
/// write cache to commit, so a flush request is unnecessary rather than
/// unavailable (virtio 1.2, 5.2.4).
const FEATURE_FLUSH: u64 = 1 << 9;

/// Request types, and the status byte the device writes back.
const REQ_TYPE_IN: u32 = 0; // device -> memory (a disk read)
const REQ_TYPE_OUT: u32 = 1; // memory -> device (a disk write)
const REQ_TYPE_FLUSH: u32 = 4; // commit the device's write cache to media
const REQ_STATUS_OK: u8 = 0;
/// Sentinel written into a slot's status byte before its chain is published.
/// The device overwrites it, so seeing it after a completion means the device
/// reported the chain without touching its status -- a device bug, reported as
/// an I/O error rather than mistaken for success.
const REQ_STATUS_UNSET: u8 = 0xFF;

/// This driver serves exactly one disk, so its backend-local unit identifies the
/// DEVICE rather than a drive on it -- and it is taken from where the device
/// sits on the bus, `(slot << 3) | function`, which is the same packing the
/// BDF uses and fits a unit's eight bits exactly (5 bits of slot, 3 of
/// function).
///
/// A constant 0 would have been simpler and was wrong: a second virtio-blk
/// device would claim the same unit, and therefore the same `block` class
/// instance, and its registration would be refused. The bus address is
/// intrinsic to the device and stable for a machine configuration, so it does
/// not depend on which driver probed first -- which is the whole reason the
/// identity is derived rather than allocated.
///
/// TODO: the bus number is dropped, so two devices at the same slot on
/// different buses still collide. A unit is a byte, so carrying the bus needs
/// the device manager's record to widen -- the same change that would let two
/// IDE controllers be told apart.
fn blockUnit() u32 {
    return ((g_dev.slot & 0x1F) << 3) | (g_dev.function & 0x07);
}

/// This disk's descriptor: the driver's own record of what the device is.
///
/// IDENTIFY does not lend this out. It writes a copy into the buffer the CALLER
/// owns and lent for the request, because the client holds a transfer buffer's
/// lifecycle (docs/architecture/12-dma-transfers.md). A server that lent its own
/// buffer could never free it: release is owner-only, no hostcall transfers
/// ownership, and nothing tells a server when a client has finished reading.
var g_desc: driver.BlockDescriptor = .{};
/// Staging buffer for DEVMGR_PUBLISH_BLOCK_DEVICE, lent READ to device-manager.
/// This driver owns it because it is the CLIENT there -- the same rule, applied
/// to the other direction. Held for the process lifetime because the publish is
/// fire-and-forget and carries no acknowledgement.
var g_publish_bid: i32 = -1;
var g_desc_devmgr_granted: bool = false;

/// `block:virtio-blk:<unit>` -- this device's canonical id, and the string the
/// class instance below is the fingerprint of. Written into the descriptor
/// rather than returned, because the id has nowhere else to live.
///
/// Returns false if the id does not fit, which must fail the registration: a
/// truncated canonical id is a DIFFERENT device's name, and the fingerprint
/// derived from it would address the wrong disk.
fn buildCanonicalId(out: *[driver.BLOCK_ID_MAX]u8) bool {
    const prefix = "block:virtio-blk:";
    var n: usize = 0;
    for (prefix) |c| {
        if (n + 1 >= out.len) return false;
        out[n] = c;
        n += 1;
    }
    var digits: [10]u8 = undefined;
    var value = blockUnit();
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

/// Length of the NUL-terminated canonical id staged in the descriptor.
fn canonicalIdSlice() []const u8 {
    var n: usize = 0;
    while (n < g_desc.canonical_id.len and g_desc.canonical_id[n] != 0) : (n += 1) {}
    return g_desc.canonical_id[0..n];
}

/// The `block` class instance: an opaque fingerprint of the canonical id, not an
/// encoding of (backend, unit). Attributes are read from the descriptor, which
/// can grow a field where a packed instance could only be redefined.
fn blockClassInstance() u32 {
    return driver.blockFingerprint(canonicalIdSlice());
}

/// Fill the descriptor and stage it in its own transfer buffer. Returns false if
/// the id does not fit or the buffer cannot be acquired or written, either of
/// which must stop both the publish and the class registration.
fn buildDescriptor() bool {
    g_desc = .{};
    g_desc.version = driver.BLOCK_DESCRIPTOR_VERSION;
    g_desc.backend = @intCast(abi.BLOCK_BACKEND_VIRTIO_BLK);
    g_desc.unit = blockUnit();
    g_desc.partition = 0; // a raw disk; partitions are the partition manager's
    g_desc.scheme = @intCast(abi.PARTITION_SCHEME_NONE);
    g_desc.fs_type = @intCast(abi.FS_TYPE_UNKNOWN); // this driver probes no superblock
    g_desc.sector_bytes = SECTOR_BYTES;
    g_desc.lba_start = 0;
    g_desc.lba_count = g_dev.capacity_sectors;
    g_desc.flags = @intCast(abi.BLOCK_DESCRIPTOR_FLAG_PRESENT);
    if (!buildCanonicalId(&g_desc.canonical_id)) return false;
    if (g_publish_bid < 0) {
        g_publish_bid = driver.bufferAcquire(@sizeOf(driver.BlockDescriptor)) orelse return false;
    }
    return driver.bufferWrite(g_publish_bid, descBytes(), 0);
}

/// The descriptor as raw bytes, which is how it travels in either direction.
fn descBytes() []const u8 {
    return @as([*]const u8, @ptrCast(&g_desc))[0..@sizeOf(driver.BlockDescriptor)];
}

/// virtio-blk defines exactly one queue, index 0, the requestq. MAX_QUEUE caps
/// the queue size this driver accepts from the device.
const REQUEST_QUEUE: u16 = 0;
const MAX_QUEUE: u16 = 256;

/// Fixed 512-byte sector, which is what the block IPC protocol is defined in.
const SECTOR_BYTES: u32 = 512;
/// Sectors one request may move. A transfer buffer is one physically
/// contiguous range, so a run of up to 64 KiB is one data range. A device that
/// advertises a smaller maximum segment (VIRTIO_BLK_F_SIZE_MAX) moves fewer and
/// reports the count it moved.
const XFER_MAX_SECTORS: u32 = driver.BLOCK_ZC_MAX_SECTORS;
/// Data descriptors one chain may carry, beside its header and status byte.
/// A transfer is split into segments of at most `size_max` bytes, so a run is
/// cut to DATA_SEGMENTS_MAX segments.
const DATA_SEGMENTS_MAX: u32 = vring.MAX_CHAIN - 2;
/// Pages of the staging region (`g_stage`), and the sectors a staged transfer
/// may move: one 16 KiB filesystem block, the largest WFS uses. A transfer
/// whose client buffer this driver cannot map for DMA moves through it, cut to
/// that many sectors, and the reply reports the count.
const STAGE_PAGES: u32 = 4;
const STAGE_SECTORS: u32 = STAGE_PAGES * 4096 / SECTOR_BYTES;

/// Requests that may be on the queue at once. Each holds three descriptors and
/// one SLOT_STRIDE-byte span of the scratch page, so the ceiling is the scratch
/// page rather than the 256-entry ring.
const MAX_INFLIGHT: usize = 8;
/// Bytes of scratch per slot: a 16-byte header at the start and a status byte
/// at SLOT_STATUS_OFF. They are separate descriptors and only need to be
/// distinct; the gap keeps a device that overruns the header off the status.
const SLOT_STRIDE: u32 = 128;
const SLOT_STATUS_OFF: u32 = 64;

/// Idle poll interval, and how many of them an in-flight request may survive
/// before the device is declared lost. 8 x 250 ms is the same ~2 second ceiling
/// the driver's earlier blocking wait used.
///
/// The interval exists ONLY to age requests: completions arrive as interrupts,
/// so a driver with nothing outstanding would be woken for no reason. The loop
/// is therefore left parking indefinitely until the first request is accepted,
/// and put back that way once the last one retires -- see `armIdleTimer`.
const POLL_INTERVAL_MS: i32 = 250;
const MAX_IDLE_TICKS: u16 = 8;
/// A flush's deadline, in the same POLL_INTERVAL_MS ticks. Far longer than a
/// transfer's, because the two are bounded by different things: a read or write
/// moves the sectors it names, while VIRTIO_BLK_T_FLUSH commits whatever the
/// device has accumulated and is bounded by that, not by the request. Expiry is
/// not a failed request -- `quiesce` resets the device and errors everything
/// outstanding, so a flush that is merely slow would cost the filesystem its
/// disk for the rest of the boot.
const MAX_FLUSH_IDLE_TICKS: u16 = 240;

/// The deadline a slot is aged against, by what it asked the device to do.
fn slotDeadline(slot: *const Slot) u16 {
    return if (slot.msg_type == op.BLOCK_IPC_FLUSH_REQ) MAX_FLUSH_IDLE_TICKS else MAX_IDLE_TICKS;
}

/// The 16-byte request header, laid out as the device reads it.
const ReqHeader = extern struct {
    type: u32,
    ioprio: u32,
    sector: u64,
};

const Device = struct {
    present: bool = false,
    ready: bool = false,
    read_only: bool = false,
    /// VIRTIO_BLK_F_FLUSH was negotiated. When it was not, the device has no
    /// volatile write cache and a flush request is answered without one.
    flush_supported: bool = false,
    bus: u32 = 0,
    slot: u32 = 0,
    function: u32 = 0,
    device_id: u32 = 0,
    irq: u32 = 0,
    /// The request queue's doorbell offset in region 0.
    notify_off: u32 = 0,
    /// Sectors one data segment may hold (VIRTIO_BLK_F_SIZE_MAX); 0 when the
    /// device sets no bound.
    max_segment_sectors: u32 = 0,
    /// Device size in 512-byte sectors, clamped to what fits an IPC argument.
    capacity_sectors: u32 = 0,
    /// True when the device reports more sectors than an IPC argument can
    /// carry, so IDENTIFY reports a truncated capacity.
    capacity_truncated: bool = false,
    /// True once `pci-bus` has programmed the device's MSI-X table entry. The
    /// device then no longer drives INTx.
    msix_enabled: bool = false,
    /// Kernel vector behind table entry MSIX_ENTRY_QUEUE.
    msix_vector: u32 = 0,
    /// True while a routed INTx line is the completion source, so an ack is owed
    /// for every event.
    irq_routed: bool = false,
};

/// Where one request is in its life. A slot moves free -> pending -> in_flight
/// -> complete -> free. Only the root task advances it out of `pending` or
/// `complete`; only the message handler advances it out of `in_flight`.
const SlotState = enum { free, pending, in_flight, complete };

const Slot = struct {
    state: SlotState = .free,
    /// Who to answer, and with which request id.
    source: i32 = 0,
    request_id: i32 = 0,
    msg_type: i32 = 0,
    /// Decoded request.
    lba: u32 = 0,
    count: u32 = 0,
    /// Device address of the transfer's data: the client's pages, or the
    /// staging region for a staged transfer (set when it is submitted).
    data_phys: u64 = 0,
    /// Borrow mapped for DMA, unmapped once the transfer is done; 0 for a
    /// staged transfer and for a flush.
    borrow: i32 = 0,
    borrow_bytes: u32 = 0,
    /// The transfer moves through the staging region: the client's transfer
    /// buffer `buffer_id` at `dst_offset` is copied in before a write is
    /// submitted and out after a read completes.
    staged: bool = false,
    buffer_id: i32 = 0,
    dst_offset: u32 = 0,
    /// Head descriptor while the chain is on the queue.
    chain_head: u16 = 0,
    /// Idle intervals this request has survived, for the deadline in `rootTask`.
    idle_ticks: u16 = 0,
    /// Outcome to report, set when the completion is observed.
    result: i32 = 0,
};

var g_dev: Device = .{};
var g_proc_endpoint: i32 = -1;
var g_pci_endpoint: i32 = -1;
var g_devmgr_endpoint: i32 = -1;
var g_queue: vring.Queue = undefined;
var g_queue_ready: bool = false;

/// Bring-up after `prepare`, one loop request at a time: find pci-bus, bind an
/// MSI-X vector through it (or route the pin and have it arm INTx), set the
/// queue up on that interrupt, find the device-manager inventory, register
/// class "block", publish the disk, announce readiness. Each answer is matched
/// by its sender and request id. The disk is registered only once the
/// function can move data.
const Bringup = enum { lookup_pci, msi_query, msi_bind, intx, lookup_devmgr, register, done, failed };
var g_bringup: Bringup = .lookup_pci;
const REQ_LOOKUP_PCI: i32 = 0x7C01;
const REQ_MSI_QUERY: i32 = 0x7C02;
const REQ_MSI_BIND: i32 = 0x7C03;
const REQ_INTX: i32 = 0x7C04;
const REQ_LOOKUP_DEVMGR: i32 = 0x7C05;
const REQ_REGISTER: i32 = 0x7C06;
var g_msi: driver.MsiDesc = undefined;
var g_register: driver.ClassRegister = .{};
/// Device status once features are negotiated; FAILED is added to it when a
/// later step cannot finish.
const STATUS_NEGOTIATED: u8 = virtio.STATUS_ACKNOWLEDGE | virtio.STATUS_DRIVER | virtio.STATUS_FEATURES_OK;
/// Features the device offered, for the ready line.
var g_features_offered: u64 = 0;
/// Non-zero once the driver must end, with this status: pci-bus refused to arm
/// the function, or the request could not be sent. The function cannot be
/// armed, and the supervisor's restart is the retry. The root task answers
/// every outstanding slot and then returns it.
var g_end_status: i32 = 0;
/// Pinned region holding each slot's request header and status byte. Everything
/// else a request touches is the client's memory.
var g_scratch: driver.Region = undefined;
/// Staging memory for a transfer whose client buffer cannot be mapped for DMA
/// -- one outside this driver's DMA windows, or above the 2 GiB a device
/// address must fit in. It is this driver's own region, so the device is only
/// ever pointed at memory the driver owns or at a grant the kernel mapped; one
/// staged transfer holds it at a time (`g_stage_slot`).
var g_stage: driver.Region = undefined;
var g_stage_slot: ?usize = null;
var g_slots: [MAX_INFLIGHT]Slot = @splat(.{});

/// The future the root task parks on when every slot is idle, and the promise
/// the message and timeout handlers settle to wake it.
var g_wake_future: co.Future = .{};
var g_wake_promise: co.Promise = .{};
/// True while the root task is parked on `g_wake_future`, so a handler only
/// settles a promise someone is actually waiting on.
var g_root_parked: bool = false;

// --- async service contract ------------------------------------------------

/// Definition of one async WASM guest, mirroring `wasmos_sys_wasm_async_config_t`.
/// The runtime, root task, event loop and reply endpoint are scratch state the
/// libsys runner fills in; only `resume`, `prepare` and `user` are inputs.
const AsyncServiceConfig = extern struct {
    runtime: co.Runtime = .{},
    root: co.Coroutine = .{},
    event_loop: co.EventLoop = .{},
    reply_endpoint: i32 = 0,
    @"resume": ?co.TaskResume = null,
    prepare: ?*const fn (?*anyopaque, i32, i32, i32, i32) callconv(.c) void = null,
    user: ?*anyopaque = null,
};

/// The single global the libsys `async_initialize` entry runs. A driver defines
/// `wasmos_async_service`; an application would define `wasmos_async_app`.
export var wasmos_async_service: AsyncServiceConfig = .{
    .@"resume" = rootTask,
    .prepare = prepare,
};

fn loop() *co.EventLoop {
    return &wasmos_async_service.event_loop;
}

/// The endpoint the runner created: the loop's receiver, this driver's service
/// endpoint, and the interrupt's destination, all the same one. See the header.
fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

/// Turn the loop's idle timer on while requests are outstanding and off again
/// when none are, so an idle driver parks indefinitely instead of waking on a
/// timer that has nothing to age.
fn armIdleTimer(on: bool) void {
    loop().poll_timeout_ms = if (on) POLL_INTERVAL_MS else 0;
}

// --- device access ---------------------------------------------------------

/// vring doorbell: tell the device the request queue has new available buffers.
fn notifyQueue(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    virtio.notify(g_dev.notify_off, REQUEST_QUEUE);
}

fn setStatusBit(bits: u8) void {
    virtio.setStatus(bits);
}

/// Read the device's 64-bit capacity as one consistent snapshot of the device
/// configuration; null when it cannot be read.
fn readCapacity() ?u64 {
    var raw: [8]u8 = undefined;
    if (!virtio.deviceRead(CFG_CAPACITY, &raw)) return null;
    return @as(u64, raw[0]) | (@as(u64, raw[1]) << 8) | (@as(u64, raw[2]) << 16) |
        (@as(u64, raw[3]) << 24) | (@as(u64, raw[4]) << 32) | (@as(u64, raw[5]) << 40) |
        (@as(u64, raw[6]) << 48) | (@as(u64, raw[7]) << 56);
}

/// The logical block size the device advertises (VIRTIO_BLK_F_BLK_SIZE), for
/// the log only; 0 when it cannot be read.
fn readBlkSize() u32 {
    return readU32(CFG_BLK_SIZE);
}

/// A little-endian 32-bit config field; 0 when it cannot be read.
fn readU32(offset: u32) u32 {
    var raw: [4]u8 = undefined;
    if (!virtio.deviceRead(offset, &raw)) return 0;
    return @as(u32, raw[0]) | (@as(u32, raw[1]) << 8) | (@as(u32, raw[2]) << 16) |
        (@as(u32, raw[3]) << 24);
}

// --- probe -----------------------------------------------------------------

fn isVirtioBlk(vendor_id: u32, device_id: u32) bool {
    if (vendor_id != PCI_VENDOR_VIRTIO) return false;
    return device_id == PCI_DEVICE_BLK_LEGACY or device_id == PCI_DEVICE_BLK_MODERN;
}

/// Take the device identity from the startup arguments the device manager packs
/// for a PCI-rule spawn. That is the only probe path: the driver is spawned for
/// exactly that device and may read no other function's config space. Returns
/// false when the arguments name no usable device.
fn probeFromStartupArgs() bool {
    const args = driver.startupArgs();
    if (args.len == 0) return false;

    const pci = driver.findArg(args, "pci=") orelse return false;
    const vendor = driver.findArg(args, "vendor=") orelse return false;
    const device = driver.findArg(args, "device=") orelse return false;
    const irq = driver.findArg(args, "irq=") orelse return false;

    // "BB:SS.FF" — the separators are checked so a malformed field cannot be
    // read as a valid address by accident.
    if (pci.len < 8 or pci[2] != ':' or pci[5] != '.') return false;
    const bus = driver.parseHex(pci, 2) orelse return false;
    const slot = driver.parseHex(pci[3..], 2) orelse return false;
    const function = driver.parseHex(pci[6..], 2) orelse return false;
    const vendor_id = driver.parseHex(vendor, 4) orelse return false;
    const device_id = driver.parseHex(device, 4) orelse return false;
    const irq_line = driver.parseHex(irq, 2) orelse return false;

    if (!isVirtioBlk(vendor_id, device_id)) return false;

    g_dev.present = true;
    g_dev.bus = bus;
    g_dev.slot = slot;
    g_dev.function = function;
    g_dev.device_id = device_id;
    g_dev.irq = irq_line;
    return true;
}

// --- bring-up --------------------------------------------------------------

fn bdfOf() u32 {
    return (g_dev.bus << 8) | (g_dev.slot << 3) | g_dev.function;
}

fn bringupFailed(what: []const u8) void {
    g_bringup = .failed;
    var line = driver.Line{};
    _ = line.str("[virtio-blk] ").str(what);
    line.end();
}

fn sendLookup(name: []const u8, request_id: i32) bool {
    const packed_name = driver.packName16(name);
    return driver.send(g_proc_endpoint, endpoint(), op.SVC_IPC_LOOKUP_REQ, request_id, packed_name[0], packed_name[1], packed_name[2], packed_name[3]) == 0;
}

/// A name the process manager resolved, or -1 for one nobody registered.
fn lookedUp(msg: *const co.IpcMessage) i32 {
    return if (@as(u32, @bitCast(msg.arg0)) == 0xFFFFFFFF) -1 else msg.arg0;
}

/// "pci" resolved. Its absence is not fatal: the pin is used as the firmware
/// left it.
fn onPciLookedUp(msg: *const co.IpcMessage) void {
    g_pci_endpoint = lookedUp(msg);
    if (g_pci_endpoint < 0) {
        driver.log("[virtio-blk] pci service unavailable; msi-x disabled");
        return fallbackToIntx();
    }
    g_bringup = .msi_query;
    if (driver.send(g_pci_endpoint, endpoint(), op.PCI_IPC_MSI_QUERY, REQ_MSI_QUERY, @intCast(bdfOf()), 0, 0, 0) != 0) {
        fallbackToIntx();
    }
}

/// One kernel MSI vector for the completion interrupt, programmed by pci-bus
/// into the device's MSI-X table. The kernel owns the vector namespace but
/// never touches the device, pci-bus owns config space but allocates no
/// vectors, and this driver only carries the opaque address/data pair between
/// them. Anything short of a bound vector falls back to the pin.
fn onMsiQueried(msg: *const co.IpcMessage) void {
    if (msg.type != op.PCI_IPC_RESP or msg.arg0 != PCI_MSI_KIND_MSIX or msg.arg1 < 1) return fallbackToIntx();
    // Bound to the loop's endpoint, so a completion arrives as an ordinary
    // message the loop dispatches to onMessage.
    g_msi = driver.msiAlloc(endpoint()) orelse return fallbackToIntx();
    g_bringup = .msi_bind;
    const entry: i32 = @intCast((bdfOf() << 8) | MSIX_ENTRY_QUEUE);
    if (driver.send(
        g_pci_endpoint,
        endpoint(),
        op.PCI_IPC_MSI_BIND,
        REQ_MSI_BIND,
        entry,
        @bitCast(g_msi.address_lo),
        @bitCast(g_msi.address_hi),
        @bitCast(g_msi.data),
    ) != 0) {
        driver.msiFree(g_msi.vector);
        fallbackToIntx();
    }
}

fn onMsiBound(msg: *const co.IpcMessage) void {
    if (msg.type != op.PCI_IPC_RESP) {
        driver.msiFree(g_msi.vector);
        return fallbackToIntx();
    }
    g_dev.msix_vector = g_msi.vector;
    g_dev.msix_enabled = true;
    var line = driver.Line{};
    _ = line.str("[virtio-blk] msix enabled vector=").dec(g_dev.msix_vector);
    line.end();
    finishDevice();
}

/// The pin. Routing it is what keeps the line from re-firing forever: the
/// device asserts on every completion and nothing else clears it; it is routed
/// to the loop's endpoint like everything else this driver waits on. Then
/// pci-bus arms the function: the kernel quiesced it when a previous driver of
/// it ended -- bus mastering off, INTx disabled -- and the device was reset by
/// feature negotiation in `prepare`, so it names none of the previous driver's
/// frames once it can master again. Without a pci service the function keeps
/// the firmware's state.
fn fallbackToIntx() void {
    driver.log("[virtio-blk] msix unavailable; falling back to intx");
    if (g_dev.irq != driver.pci_irq_not_routed and driver.irqRoute(g_dev.irq, endpoint())) {
        g_dev.irq_routed = true;
        var line = driver.Line{};
        _ = line.str("[virtio-blk] irq routed line=").dec(g_dev.irq);
        line.end();
    } else {
        // No vector and no line: completions have no signal at all, and the
        // idle timer is the only thing that will move a request -- straight to
        // its deadline. Say so rather than appear healthy.
        driver.log("[virtio-blk] irq route failed; completions have no signal");
    }
    if (g_pci_endpoint < 0) {
        driver.log("[virtio-blk] no pci service; intx left as the firmware set it");
        return finishDevice();
    }
    g_bringup = .intx;
    if (driver.send(g_pci_endpoint, endpoint(), op.PCI_IPC_INTX_ENABLE_REQ, REQ_INTX, @intCast(bdfOf()), 0, 0, 0) != 0) {
        endDriver("intx enable request could not be sent");
    }
}

/// pci-bus refused to arm the function, or could not be asked: it cannot move
/// data, and the supervisor's restart is the retry.
fn endDriver(why: []const u8) void {
    g_bringup = .failed;
    quiesce(why);
    g_end_status = status.WASMOS_ERR_DRIVER_DEVICE_INIT;
    wakeRoot();
}

fn onIntxEnabled(msg: *const co.IpcMessage) void {
    if (msg.type != op.PCI_IPC_RESP) {
        var line = driver.Line{};
        _ = line.str("[virtio-blk] pci-bus refused intx enable status=0x").hex(@as(u32, @bitCast(msg.arg1)), 8);
        line.end();
        return endDriver("pci-bus refused intx enable");
    }
    driver.log("[virtio-blk] function armed for intx");
    finishDevice();
}

/// A pci-bus answer for the bring-up step it belongs to.
fn onPciAnswer(msg: *const co.IpcMessage) void {
    if (msg.source != g_pci_endpoint) return;
    switch (g_bringup) {
        .msi_query => if (msg.request_id == REQ_MSI_QUERY) onMsiQueried(msg),
        .msi_bind => if (msg.request_id == REQ_MSI_BIND) onMsiBound(msg),
        .intx => if (msg.request_id == REQ_INTX) onIntxEnabled(msg),
        else => {},
    }
}

/// A process-manager lookup answer for the bring-up step it belongs to.
fn onLookup(msg: *const co.IpcMessage) void {
    if (msg.source != g_proc_endpoint) return;
    if (g_bringup == .lookup_pci and msg.request_id == REQ_LOOKUP_PCI) return onPciLookedUp(msg);
    if (g_bringup == .lookup_devmgr and msg.request_id == REQ_LOOKUP_DEVMGR) return onDevmgrLookedUp(msg);
}

/// Configure the request virtqueue over a pinned DMA region and hand it to the
/// device, bound to its MSI-X entry when MSI-X is live. Returns the queue size,
/// or null on failure.
fn setupQueue() ?u16 {
    var qsize = virtio.queueSize(REQUEST_QUEUE);
    if (qsize == 0) return null;
    if (qsize > MAX_QUEUE) qsize = MAX_QUEUE; // a modern device accepts a smaller size

    const queue = vring.Queue.create() orelse return null;
    const ring_bytes = vring.size(qsize, virtio.VRING_ALIGN);
    const pages: u32 = @intCast((ring_bytes + 0xFFF) / 0x1000);
    const region = driver.regionAlloc(pages, driver.REGION_CACHE_WB) orelse return null;
    if (!queue.layout(region.base, region.phys, region.bytes, qsize, virtio.VRING_ALIGN)) return null;
    queue.setNotify(notifyQueue, null);

    const entry: u16 = if (g_dev.msix_enabled) MSIX_ENTRY_QUEUE else virtio.MSI_NO_VECTOR;
    g_dev.notify_off = virtio.queueEnable(REQUEST_QUEUE, queue, entry) orelse {
        driver.log("[virtio-blk] msix queue vector refused");
        return null;
    };
    g_queue = queue;
    g_queue_ready = true;
    return qsize;
}

/// The local part of bring-up, in `prepare`: locate the device's structures and
/// negotiate features, which resets the device first -- so a previous
/// instance's DMA is stopped before pci-bus turns bus mastering back on.
fn negotiateDevice() bool {
    if (!g_dev.present) return false;
    if (!virtio.probe(bdfOf(), VIRTIO_BAR, VIRTIO_REGION)) {
        driver.log("[virtio-blk] no virtio-modern structures in BAR 4");
        return false;
    }

    // Accept the read-only bit, FLUSH and SIZE_MAX. Every other feature either changes a
    // layout this driver does not implement (BLK_SIZE) or is an optimisation it
    // does not use, and an unaccepted feature is simply one the device must not
    // rely on.
    //
    // FLUSH is accepted because a filesystem journal barrier needs it: ordering
    // a request after its reply only guarantees the device SAW the writes in
    // that order, and a volatile write cache can still lose the earlier ones.
    const features = virtio.negotiate(FEATURE_RO | FEATURE_FLUSH | FEATURE_SIZE_MAX) orelse {
        driver.log("[virtio-blk] feature negotiation failed");
        return false;
    };
    g_features_offered = features.offered;
    g_dev.read_only = (features.accepted & FEATURE_RO) != 0;
    g_dev.flush_supported = (features.accepted & FEATURE_FLUSH) != 0;
    if ((features.accepted & FEATURE_SIZE_MAX) != 0) {
        g_dev.max_segment_sectors = readU32(CFG_SIZE_MAX) / SECTOR_BYTES;
        if (g_dev.max_segment_sectors == 0) g_dev.max_segment_sectors = 1;
    }
    return true;
}

/// The interrupt is settled: set the queue up on it, read the capacity, and
/// only then declare DRIVER_OK. A failure leaves the device in the FAILED state
/// and not-ready; the root task still answers every request, with NOT_READY.
/// On success the bring-up goes on to registration.
fn finishDevice() void {
    const qsize = setupQueue() orelse return deviceFailed("queue setup failed");
    // One page of pinned scratch, carved into MAX_INFLIGHT slots.
    g_scratch = driver.regionAlloc(1, driver.REGION_CACHE_WB) orelse return deviceFailed("no memory for the scratch page");
    g_stage = driver.regionAlloc(STAGE_PAGES, driver.REGION_CACHE_WB) orelse return deviceFailed("no memory for the staging region");
    const capacity = readCapacity() orelse return deviceFailed("device configuration unreadable");
    if (capacity > 0xFFFFFFFF) {
        g_dev.capacity_sectors = 0xFFFFFFFF;
        g_dev.capacity_truncated = true;
    } else {
        g_dev.capacity_sectors = @intCast(capacity);
    }

    setStatusBit(STATUS_NEGOTIATED | virtio.STATUS_DRIVER_OK);
    g_dev.ready = true;

    var line = driver.Line{};
    _ = line.str("[virtio-blk] ready qsize=").dec(qsize);
    _ = line.str(" capacity=").dec(g_dev.capacity_sectors).str(" sectors");
    _ = line.str(" inflight=").dec(MAX_INFLIGHT);
    if (g_dev.read_only) _ = line.str(" read-only");
    if ((g_features_offered & FEATURE_BLK_SIZE) != 0) {
        _ = line.str(" blk_size=").dec(readBlkSize());
    }
    line.end();
    if (g_dev.capacity_truncated) {
        driver.log("[virtio-blk] capacity exceeds 32 bits; reporting the addressable prefix");
    }

    // Stage the descriptor first: the class instance is a fingerprint of the
    // canonical id it holds, so registering before it exists would claim the
    // instance of the empty string.
    if (!buildDescriptor()) return bringupFailed("descriptor staging failed; disk not registered");
    // The device-manager inventory is resolved BEFORE the class registration.
    // The registration makes partition-manager and volume-manager probe this
    // disk at once, and the process manager may meanwhile be reading a module
    // through fs-manager, whose backend waits on partition-manager: nothing
    // after the registration may wait on the process manager.
    g_bringup = .lookup_devmgr;
    if (!sendLookup("devmgr.inv", REQ_LOOKUP_DEVMGR)) {
        g_devmgr_endpoint = -1;
        register();
    }
}

fn deviceFailed(what: []const u8) void {
    setStatusBit(STATUS_NEGOTIATED | virtio.STATUS_FAILED);
    bringupFailed(what);
}

fn onDevmgrLookedUp(msg: *const co.IpcMessage) void {
    g_devmgr_endpoint = lookedUp(msg);
    register();
}

/// Register the disk ON the loop's endpoint, so client requests, interrupts and
/// replies all arrive at the one place the loop drains. The concrete name is
/// the canonical id, unique per device (see the file header); the class is what
/// a client looks up, so it finds whichever block backend is present without
/// naming this driver.
fn register() void {
    g_bringup = .register;
    if (!g_register.start(g_proc_endpoint, endpoint(), endpoint(), canonicalIdSlice(), "block", blockClassInstance(), REQ_REGISTER)) {
        bringupFailed("service registration could not be sent");
    }
}

/// Registered: publish the disk and announce readiness, neither waiting on an
/// answer.
fn onRegistered(msg: *const co.IpcMessage) void {
    g_register.release();
    if (msg.type != op.SVC_IPC_REGISTER_RESP) return bringupFailed("service registration failed");
    g_bringup = .done;
    publishBlockDevice(g_devmgr_endpoint);
    if (driver.notifyReadyNowait(g_proc_endpoint) != 0) driver.log("[virtio-blk] ready notification failed");
}

/// Abandon the device after its queue state can no longer be trusted, and
/// refuse every later request with NOT_READY.
///
/// A published chain belongs to the DEVICE until it reports it on the used
/// ring, and there is no way to withdraw one. Freeing such a chain would hand
/// its descriptors to the next request while the device can still complete the
/// old one -- and because the data descriptor addresses the CALLER's block
/// buffer, the late write would land in another client's memory. So no chain is
/// freed here.
///
/// Resetting the device is what makes that impossible rather than merely
/// unlikely: writing 0 to the status register is the one operation that revokes
/// the queue, after which the device must not touch any of the memory it was
/// configured with. FAILED is written first because that is what the bit is
/// for. Every outstanding slot is then answered, so no client is left waiting.
fn quiesce(why: []const u8) void {
    g_dev.ready = false;
    g_queue_ready = false;
    setStatusBit(virtio.STATUS_FAILED);
    setStatusBit(0);
    for (&g_slots) |*slot| {
        if (slot.state == .in_flight or slot.state == .pending) {
            slot.result = status.WASMOS_ERR_VIRTIO_BLK_IO_ERROR;
            slot.state = .complete;
        }
    }
    var line = driver.Line{};
    _ = line.str("[virtio-blk] device abandoned: ").str(why);
    line.end();
}

// --- slots -----------------------------------------------------------------

fn slotHeader(index: usize) *ReqHeader {
    const off: u32 = @as(u32, @intCast(index)) * SLOT_STRIDE;
    return @ptrCast(@alignCast(g_scratch.base + off));
}

/// The device writes a slot's status byte, so it is reached through a volatile
/// view: between publish and completion it changes underneath this code.
fn slotStatus(index: usize) *volatile u8 {
    const off: u32 = @as(u32, @intCast(index)) * SLOT_STRIDE + SLOT_STATUS_OFF;
    return @ptrCast(g_scratch.base + off);
}

fn slotHeaderPhys(index: usize) u64 {
    return g_scratch.phys + @as(u64, @intCast(index)) * SLOT_STRIDE;
}

fn slotStatusPhys(index: usize) u64 {
    return g_scratch.phys + @as(u64, @intCast(index)) * SLOT_STRIDE + SLOT_STATUS_OFF;
}

fn claimSlot() ?usize {
    for (&g_slots, 0..) |*slot, i| {
        if (slot.state == .free) {
            slot.* = .{ .state = .pending };
            return i;
        }
    }
    return null;
}

/// The slot whose chain the device just reported, or null when the head names
/// no request this driver has outstanding.
fn slotForChain(head: u16) ?usize {
    for (&g_slots, 0..) |*slot, i| {
        if (slot.state == .in_flight and slot.chain_head == head) return i;
    }
    return null;
}

fn anyOutstanding() bool {
    for (&g_slots) |*slot| {
        if (slot.state != .free) return true;
    }
    return false;
}

// --- request handling ------------------------------------------------------

fn sendError(dest: i32, request_id: i32, code: i32) void {
    _ = driver.send(dest, endpoint(), op.BLOCK_IPC_ERROR, request_id, code, 0, 0, 0);
}

/// Validate the sector range every transfer request carries. Returns 0 when the
/// range is servable, or the packed code to refuse it with.
fn checkRange(lba: i32, count: i32, max_sectors: u32) i32 {
    if (!g_dev.present or !g_dev.ready) return status.WASMOS_ERR_VIRTIO_BLK_NOT_READY;
    if (count <= 0 or count > @as(i32, @intCast(max_sectors)) or lba < 0) {
        return status.WASMOS_ERR_VIRTIO_BLK_BAD_REQUEST;
    }
    // A request past the end of the device is a caller error, not something to
    // hand the device and let it refuse: answering here is what puts the reason
    // in the reply.
    const end: u64 = @as(u64, @intCast(lba)) + @as(u64, @intCast(count));
    if (end > g_dev.capacity_sectors) return status.WASMOS_ERR_VIRTIO_BLK_BAD_REQUEST;
    return 0;
}

/// Whether a request's descriptor buffer (arg0) is one its sender lent this
/// driver READ, answering BAD_REQUEST or NOT_LENT when it is not. The kernel
/// would admit the read on any READ grant this driver holds, so without the
/// check one client could have this driver act on a descriptor another client
/// wrote.
fn requestLent(msg: *const co.IpcMessage) bool {
    if (msg.arg0 <= 0) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_VIRTIO_BLK_BAD_REQUEST);
        return false;
    }
    _ = driver.bufferLentBorrow(msg.arg0, msg.source, driver.BUFFER_GRANT_READ) catch {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NOT_LENT);
        return false;
    };
    return true;
}

/// BLOCK_IPC_IDENTIFY_REQ: describe this disk. The answer is a block descriptor
/// in a transfer buffer lent to the caller READ-only -- arg1 the buffer id, arg2
/// the byte offset, arg3 the size -- rather than geometry packed into the
/// arguments, because the set of things a caller must know about a disk is
/// open-ended and four argument words are not.
///
/// arg0 of the request names a unit, which this backend ignores: a virtio-blk
/// device is one disk, and a second disk is a second device with its own driver
/// instance.
fn handleIdentify(msg: *const co.IpcMessage) void {
    if (!g_dev.present or !g_dev.ready) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_VIRTIO_BLK_NOT_READY);
        return;
    }
    // Write into the CLIENT's buffer, which it acquired and lent with WRITE for
    // this request and releases afterwards. This driver lends nothing. The
    // buffer must be one the SENDER lent: the kernel would admit the write on
    // any WRITE grant this driver holds, and a filesystem's staging buffer is
    // one, so a buffer id alone would let any app overwrite a staged block.
    const client_bid = msg.arg1;
    if (client_bid <= 0) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
        return;
    }
    _ = driver.bufferLentBorrow(client_bid, msg.source, driver.BUFFER_GRANT_WRITE) catch {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NOT_LENT);
        return;
    };
    if (!driver.bufferWrite(client_bid, descBytes(), 0)) {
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

/// BLOCK_IPC_FLUSH_REQ: commit the device's write cache, so a caller that orders
/// its writes can rely on that order surviving power loss.
///
/// A device that did not offer VIRTIO_BLK_F_FLUSH has no volatile write cache,
/// so the guarantee already holds and the reply is sent without touching the
/// queue. Answering success there is not a shortcut: there is nothing to commit.
///
/// That fast path speaks for the DEVICE, not for this driver's queue: a write
/// still sitting in a slot has not reached the device at all, so a client that
/// pipelines writes and then flushes would be told "committed" too early. WFS,
/// the only client, issues one block operation at a time (wfs_block_t.in_flight),
/// so no such write can exist here.
/// TODO: drain the outstanding slots before answering, so the reply means what
/// abi/opcodes.yaml says it means for a client that does pipeline.
///
/// The request descriptor is not read: it exists to name a target device, and
/// this backend serves exactly one disk -- the same reason it ignores the unit
/// in an IDENTIFY. It must still be in a buffer the sender lent
/// (`requestLent`), as every request's is.
fn acceptFlush(msg: *const co.IpcMessage) void {
    if (!requestLent(msg)) return;
    if (!g_dev.flush_supported) {
        _ = driver.send(msg.source, endpoint(), op.BLOCK_IPC_FLUSH_RESP, msg.request_id, 0, 0, 0, 0);
        return;
    }
    const index = claimSlot() orelse {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_VIRTIO_BLK_QUEUE_FULL);
        return;
    };
    const slot = &g_slots[index];
    slot.source = msg.source;
    slot.request_id = msg.request_id;
    slot.msg_type = msg.type;
    // A flush carries no data descriptor and no sector: the header's `sector`
    // field is reserved for it (virtio 1.2, 5.2.6).
    slot.lba = 0;
    slot.count = 0;
    slot.data_phys = 0;
    slot.borrow = 0;
    slot.borrow_bytes = 0;
    slot.staged = false;
    slot.buffer_id = 0;
    slot.dst_offset = 0;
    slot.result = 0;
    slot.idle_ticks = 0;
    slot.state = .pending;
    wakeRoot();
}

/// BLOCK_IPC_READ_REQ / BLOCK_IPC_WRITE_REQ: a wasmos_block_request_t in a
/// buffer the CALLER owns and has borrowed to this endpoint --
/// arg0 = buffer_id, arg1 = byte offset, arg2 = size.
///
/// The data moves to or from a transfer buffer the sender lent this endpoint
/// (BLOCK_DST_XFER_BUFFER): straight into its pages by DMA when the kernel maps
/// the grant for this device, through the staging region otherwise.
fn acceptTransfer(msg: *const co.IpcMessage) void {
    const is_write = msg.type == op.BLOCK_IPC_WRITE_REQ;
    if (is_write and g_dev.read_only) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_VIRTIO_BLK_READ_ONLY);
        return;
    }
    if (!requestLent(msg)) return;
    var req: driver.BlockRequest = .{};
    if (msg.arg1 < 0 or msg.arg2 < @as(i32, @intCast(@sizeOf(driver.BlockRequest))) or
        !driver.bufferRead(msg.arg0, &req, msg.arg1))
    {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_VIRTIO_BLK_BAD_REQUEST);
        return;
    }
    if (req.version != driver.BLOCK_REQUEST_VERSION) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_VERSION);
        return;
    }
    // Refuse a request aimed at some other device. This backend serves exactly
    // one disk, so it COULD ignore the target and be right by luck -- and that is
    // the reason to check: a proxy that forwarded a partition's instance instead
    // of the disk's would be silently serviced against the whole device, and the
    // bug would surface as corruption somewhere else entirely. Zero means "the
    // only device you serve", which a client that never looked up a class sends.
    if (req.target != 0 and req.target != blockClassInstance()) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT);
        return;
    }
    // This device addresses 32-bit LBAs; the request carries 64 because a disk
    // may be larger than this driver can reach. Refuse with a reason rather than
    // truncate an address.
    if (req.lba > 0xFFFFFFFF) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_VIRTIO_BLK_BAD_REQUEST);
        return;
    }
    // The destination is a transfer buffer the sender lent, and nothing else:
    // a physical address names memory without granting it, so a device pointed
    // at one writes -- or, for a write, reads onto disk -- wherever a client
    // chose.
    if (req.dst_kind != driver.BLOCK_DST_XFER_BUFFER) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_DESTINATION_KIND);
        return;
    }
    const check = checkRange(@intCast(req.lba), @intCast(req.sector_count), XFER_MAX_SECTORS);
    if (check != 0) {
        sendError(msg.source, msg.request_id, check);
        return;
    }
    // The grant the kernel says the SENDER made, with the right this transfer
    // needs -- WRITE to land a read, READ to take a write from. Never the borrow
    // id the request names: that would let one client name another's grant.
    const right = if (is_write) driver.BUFFER_GRANT_READ else driver.BUFFER_GRANT_WRITE;
    const borrow = driver.bufferLentBorrow(req.dst_buffer_id, msg.source, right) catch {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NOT_LENT);
        return;
    };
    // The run is split into segments of at most `size_max` (submit), so the
    // device's bound cuts it to DATA_SEGMENTS_MAX of them; the reply's count
    // says how much moved and the requester continues.
    var count: u32 = req.sector_count;
    if (g_dev.max_segment_sectors != 0 and count > g_dev.max_segment_sectors * DATA_SEGMENTS_MAX) {
        count = g_dev.max_segment_sectors * DATA_SEGMENTS_MAX;
    }

    // Resolve the destination BEFORE claiming a slot, so a refused mapping does
    // not have to unwind one. A grant the kernel will not map for this device --
    // outside the driver's DMA windows, or above what a device address can
    // carry -- does not refuse the transfer: it moves through the staging region
    // instead, cut to what that holds. The mapping holds the frames it covers
    // until the unmap at completion, so a client that releases the buffer or
    // exits while the chain is on the queue leaves them allocated until then
    // (docs/architecture/12-dma-transfers.md).
    const dir = if (is_write) driver.DMA_DIR_TO_DEVICE else driver.DMA_DIR_FROM_DEVICE;
    var data_phys: u32 = 0;
    var mapped: i32 = 0;
    var borrow_bytes: u32 = 0;
    if (driver.dmaMapBorrow(borrow, req.dst_offset, count * SECTOR_BYTES, dir)) |addr| {
        data_phys = addr;
        mapped = borrow;
        borrow_bytes = count * SECTOR_BYTES;
        if (is_write) driver.dmaSyncBorrow(borrow, 0, borrow_bytes, driver.DMA_SYNC_TO_DEVICE);
    } else if (count > STAGE_SECTORS) {
        count = STAGE_SECTORS;
    }

    const index = claimSlot() orelse {
        if (mapped != 0) driver.dmaUnmapBorrow(mapped);
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_VIRTIO_BLK_QUEUE_FULL);
        return;
    };
    const slot = &g_slots[index];
    slot.source = msg.source;
    slot.request_id = msg.request_id;
    slot.msg_type = msg.type;
    slot.lba = @intCast(req.lba);
    slot.count = @intCast(count);
    slot.data_phys = data_phys;
    slot.borrow = mapped;
    slot.borrow_bytes = borrow_bytes;
    slot.staged = mapped == 0;
    slot.buffer_id = req.dst_buffer_id;
    slot.dst_offset = req.dst_offset;
}

/// Service a completion interrupt: ack it where one is owed, then reap every
/// chain the device has reported.
///
/// Both halves of an INTx ack matter. Reading the virtio ISR de-asserts the
/// level-triggered line at the DEVICE, and irqAck unmasks it at the kernel,
/// which keeps a dispatched line masked until every driver sharing it has
/// acked. An MSI vector is edge-triggered and exclusively owned, so neither
/// applies to it.
fn serviceCompletions() void {
    if (g_dev.irq_routed) {
        // Reading ISR is itself the de-assertion; the value is not wanted.
        _ = virtio.isr();
        driver.irqAck(g_dev.irq);
    }
    if (!g_queue_ready) return;

    while (g_queue.getUsed(null)) |head| {
        const index = slotForChain(head) orelse {
            // The device reported a chain this driver has no record of, so the
            // ring is out of step and no descriptor can be trusted -- recycling
            // one the device still owns corrupts a client's buffer.
            quiesce("used ring reported a chain that was not in flight");
            return;
        };
        // The device has given the chain back, so its descriptors and the
        // buffers they name are the driver's again.
        g_queue.freeChain(head);
        const slot = &g_slots[index];
        slot.result = if (slotStatus(index).* == REQ_STATUS_OK)
            0
        else
            status.WASMOS_ERR_VIRTIO_BLK_IO_ERROR;
        slot.state = .complete;
    }
}

/// Wake the root task, if it is parked. Handlers run on the runner's stack
/// rather than in a coroutine, so this is how work reaches the task.
fn wakeRoot() void {
    if (!g_root_parked) return;
    g_root_parked = false;
    _ = g_wake_promise.resolve(0);
}

/// Every message the loop could not match to an in-flight request id. Runs from
/// `poll`, so it does the cheap part -- accept or refuse a request, reap
/// completions -- and leaves the virtqueue work to the root task it wakes.
fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    switch (msg.type) {
        op.BLOCK_IPC_IDENTIFY_REQ => handleIdentify(msg),
        op.BLOCK_IPC_READ_REQ, op.BLOCK_IPC_WRITE_REQ => acceptTransfer(msg),
        op.BLOCK_IPC_FLUSH_REQ => acceptFlush(msg),
        IPC_IRQ_EVENT_TYPE, IPC_MSI_EVENT_TYPE => serviceCompletions(),
        op.SVC_IPC_LOOKUP_RESP => onLookup(msg),
        op.PCI_IPC_RESP, op.PCI_IPC_ERROR => onPciAnswer(msg),
        else => {
            // The process manager's answer to the class registration, which
            // may be a refusal of any type.
            if (g_bringup == .register and msg.source == g_proc_endpoint and msg.request_id == REQ_REGISTER) {
                return onRegistered(msg);
            }
            // A message with no reply address is a stray notification, not a
            // request to refuse.
            if (msg.source >= 0) {
                sendError(msg.source, msg.request_id, status.WASMOS_ERR_VIRTIO_BLK_UNSUPPORTED_REQUEST);
            }
            return;
        },
    }
    wakeRoot();
}

/// An idle interval elapsed with nothing delivered. Ages every outstanding
/// request and wakes the root task, which is what enforces the deadline.
fn onTimeout(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    for (&g_slots) |*slot| {
        if (slot.state == .in_flight or slot.state == .pending) slot.idle_ticks += 1;
    }
    wakeRoot();
}

// --- root task -------------------------------------------------------------

/// The first `sectors` sectors of the staging region.
fn stageBytes(sectors: u32) []u8 {
    return g_stage.base[0 .. sectors * SECTOR_BYTES];
}

/// Whether pending slot `index` may be submitted now. A staged slot must hold
/// the staging region, which one transfer holds at a time, and a staged write
/// takes its data from the client before the device can read it. A client
/// buffer that can no longer be read completes the slot with
/// WASMOS_ERR_BLOCK_DEV_NOT_LENT, which the caller sees as a slot no longer
/// pending.
fn stageReady(index: usize) bool {
    const slot = &g_slots[index];
    if (!slot.staged) return true;
    if (g_stage_slot) |holder| return holder == index;
    g_stage_slot = index;
    if (slot.msg_type == op.BLOCK_IPC_WRITE_REQ and
        !driver.bufferReadBytes(slot.buffer_id, stageBytes(slot.count), @intCast(slot.dst_offset)))
    {
        slot.result = status.WASMOS_ERR_BLOCK_DEV_NOT_LENT;
        slot.state = .complete;
        return false;
    }
    return true;
}

/// Put one pending slot's chain on the queue. Returns false when the ring has no
/// room, which is ordinary backpressure: the slot stays pending and is retried
/// after a completion frees descriptors.
fn submit(index: usize) bool {
    const slot = &g_slots[index];
    if (slot.staged) slot.data_phys = g_stage.phys;
    const is_flush = slot.msg_type == op.BLOCK_IPC_FLUSH_REQ;
    const is_write = slot.msg_type == op.BLOCK_IPC_WRITE_REQ;
    const req_type: u32 = if (is_flush) REQ_TYPE_FLUSH else if (is_write) REQ_TYPE_OUT else REQ_TYPE_IN;

    slotHeader(index).* = .{ .type = req_type, .ioprio = 0, .sector = slot.lba };
    slotStatus(index).* = REQ_STATUS_UNSET;

    var bufs: [vring.MAX_CHAIN]vring.Buf = undefined;
    var n: usize = 0;
    bufs[n] = .{ .addr = slotHeaderPhys(index), .len = @sizeOf(ReqHeader), .flags = 0 };
    n += 1;
    // A flush has no data: header and status only. A zero-length data
    // descriptor is not something the device is required to accept.
    if (!is_flush) {
        // The data range is physically contiguous; it is described in segments
        // of at most `size_max` bytes when the device sets that bound. The
        // direction flag is the whole difference between a read and a write.
        const seg_bytes: u32 = if (g_dev.max_segment_sectors != 0)
            g_dev.max_segment_sectors * SECTOR_BYTES
        else
            slot.count * SECTOR_BYTES;
        const flags: u16 = if (req_type == REQ_TYPE_IN) vring.DESC_F_WRITE else 0;
        var off: u32 = 0;
        const total: u32 = slot.count * SECTOR_BYTES;
        while (off < total) {
            if (n + 1 >= bufs.len) return false; // bounded by the handler; never taken
            const len = @min(seg_bytes, total - off);
            bufs[n] = .{ .addr = slot.data_phys + off, .len = len, .flags = flags };
            n += 1;
            off += len;
        }
    }
    bufs[n] = .{ .addr = slotStatusPhys(index), .len = 1, .flags = vring.DESC_F_WRITE };
    n += 1;

    const head = g_queue.allocChain(bufs[0..n]) orelse return false;
    slot.chain_head = head;
    slot.state = .in_flight;
    g_queue.publish(head);
    return true;
}

/// Answer one finished slot and release it.
fn complete(index: usize) void {
    const slot = &g_slots[index];
    if (slot.borrow > 0) {
        // Sync before unmapping and on the failure path too: the device may have
        // written part of the range before erroring out. The offset is relative
        // to the MAPPING, which already starts at the destination offset, so
        // passing that again would run off the end.
        if (slot.msg_type == op.BLOCK_IPC_READ_REQ) {
            driver.dmaSyncBorrow(slot.borrow, 0, slot.borrow_bytes, driver.DMA_SYNC_FROM_DEVICE);
        }
        driver.dmaUnmapBorrow(slot.borrow);
    }
    if (g_stage_slot == index) {
        // A staged read reaches the client only now, through the object the
        // sender lent: copied, because its pages could not be mapped.
        if (slot.result == 0 and slot.msg_type == op.BLOCK_IPC_READ_REQ and
            !driver.bufferWrite(slot.buffer_id, stageBytes(slot.count), slot.dst_offset))
        {
            slot.result = status.WASMOS_ERR_BLOCK_DEV_NOT_LENT;
        }
        g_stage_slot = null;
    }
    if (slot.result != 0) {
        sendError(slot.source, slot.request_id, slot.result);
    } else {
        _ = driver.send(
            slot.source,
            endpoint(),
            switch (slot.msg_type) {
                op.BLOCK_IPC_WRITE_REQ => op.BLOCK_IPC_WRITE_RESP,
                op.BLOCK_IPC_FLUSH_REQ => op.BLOCK_IPC_FLUSH_RESP,
                else => op.BLOCK_IPC_READ_RESP,
            },
            slot.request_id,
            0,
            @intCast(slot.count),
            0,
            0,
        );
    }
    slot.state = .free;
}

/// The driver's only coroutine: answer finished requests, put pending ones on
/// the queue, enforce the deadline, and park when there is nothing to do.
///
/// Stackless, so it keeps no state across a yield beyond the slot table -- it
/// re-enters at the top every time and re-derives what to do from the slots.
/// That is why there is no step counter: the slot states ARE the program
/// counter, and they are the same state the handlers manipulate.
///
/// It never returns `complete`: a driver has no finishing condition, and the
/// runner pumps only while the root task is alive.
fn rootTask(user: ?*anyopaque, out_value: *usize) callconv(.c) i32 {
    _ = user;
    _ = out_value;

    var progressed = false;
    var published = false;
    var expired = false;

    if (g_end_status != 0) {
        for (&g_slots, 0..) |*slot, i| {
            if (slot.state == .complete) complete(i);
        }
        return g_end_status;
    }

    for (&g_slots, 0..) |*slot, i| {
        switch (slot.state) {
            .complete => {
                complete(i);
                progressed = true;
            },
            .pending => {
                if (slot.idle_ticks >= slotDeadline(slot)) {
                    expired = true;
                } else if (g_queue_ready and stageReady(i) and submit(i)) {
                    published = true;
                    progressed = true;
                } else if (slot.state == .complete) {
                    progressed = true;
                }
            },
            .in_flight => {
                if (slot.idle_ticks >= slotDeadline(slot)) expired = true;
            },
            .free => {},
        }
    }
    // One doorbell for the whole batch: publishing several chains and ringing
    // once is the point of separating publish from kick.
    if (published) g_queue.kick();

    // A request the device never reported past its deadline means the driver has
    // lost track of a chain the device may still be working on, so the queue
    // cannot be reused -- see quiesce.
    if (expired) {
        quiesce("a request went unreported past its deadline");
        return co.TaskResult.yielded;
    }

    // The timer exists only to age outstanding requests; with none, park
    // indefinitely rather than wake for nothing.
    armIdleTimer(anyOutstanding());

    // Re-enter rather than park while that pass changed something: a completion
    // may have freed descriptors a pending slot was waiting for.
    if (progressed) return co.TaskResult.yielded;

    // Nothing to do. Park on a future the handlers settle, so the runner polls --
    // and its poll parks on the loop's select set, which is what makes an idle
    // driver sleep instead of spin.
    g_wake_future.init(&g_wake_promise);
    g_root_parked = true;
    switch (g_wake_future.awaitValue()) {
        .pending => return co.TaskResult.yielded,
        else => {
            // The future settled before the await, or the runtime refused it.
            // Either way nothing is parked, so loop rather than claim to be.
            g_root_parked = false;
            return co.TaskResult.yielded;
        },
    }
}

// --- entry -----------------------------------------------------------------

/// Announce this disk to the device-manager inventory, which is the registry a
/// block rule matches against -- so without this the disk exists as a service
/// but no filesystem can be mounted on it.
///
/// The announcement is a block descriptor in a transfer buffer lent to
/// device-manager READ-only: arg0 the buffer id, arg1 the byte offset, arg2 the
/// size. The descriptor's canonical_id is what the inventory keys on; backend
/// and unit are attributes inside it rather than its name.
///
/// Fire-and-forget, matching the ATA publisher: the inventory is a notification
/// and the device manager owns what it does with it. `devmgr` was resolved
/// before the class registration (see finishDevice); -1 means it could not be,
/// and the disk is not published.
fn publishBlockDevice(devmgr: i32) void {
    if (!g_dev.ready or g_publish_bid < 0) return;
    if (devmgr < 0) {
        driver.log("[virtio-blk] devmgr inventory unavailable; disk not published");
        return;
    }
    if (!g_desc_devmgr_granted) {
        if (driver.bufferBorrow(devmgr, g_publish_bid, driver.BUFFER_GRANT_READ) == null) {
            driver.log("[virtio-blk] descriptor borrow to device-manager failed");
            return;
        }
        g_desc_devmgr_granted = true;
    }
    _ = driver.send(
        devmgr,
        endpoint(),
        op.DEVMGR_PUBLISH_BLOCK_DEVICE,
        0,
        g_publish_bid,
        0,
        @intCast(@sizeOf(driver.BlockDescriptor)),
        0,
    );
    var line = driver.Line{};
    _ = line.str("[virtio-blk] published id=").str(canonicalIdSlice());
    _ = line.str(" instance=").dec(blockClassInstance()).str(" sectors=").dec(g_dev.capacity_sectors);
    line.end();
}

fn prepare(user: ?*anyopaque, arg0: i32, arg1: i32, arg2: i32, arg3: i32) callconv(.c) void {
    _ = user;
    _ = arg0;
    _ = arg1;
    _ = arg2;
    _ = arg3;

    loop().default_on_message = @ptrCast(&onMessage);
    loop().on_timeout = @ptrCast(&onTimeout);
    armIdleTimer(false);

    g_proc_endpoint = driver.procEndpoint();
    if (g_proc_endpoint < 0 or endpoint() < 0) return bringupFailed("no process-manager endpoint");
    if (!probeFromStartupArgs()) return bringupFailed("startup args name no virtio-blk device");
    var probe = driver.Line{};
    _ = probe.str("[virtio-blk] probe ok bus=").dec(g_dev.bus).str(" slot=").dec(g_dev.slot);
    _ = probe.str(" dev=0x").hex(g_dev.device_id, 4).str(" modern");
    probe.end();
    if (!negotiateDevice()) return bringupFailed("device init failed");
    if (!sendLookup("pci", REQ_LOOKUP_PCI)) {
        driver.log("[virtio-blk] pci lookup could not be sent; msi-x disabled");
        fallbackToIntx();
    }
}

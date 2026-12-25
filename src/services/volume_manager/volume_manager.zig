//! volume_manager.zig — publishes every mountable thing as a `volume`.
//!
//! What it is
//! ----------
//! A `block` class CLIENT of every storage device, and the `volume` class
//! PROVIDER of every filesystem found on one. A volume is a thing with a
//! filesystem on it: a formatted raw disk is one, a formatted partition is one,
//! and above this layer partition-ness is not visible.
//!
//! Why the block class is not enough
//! ---------------------------------
//! `block` answers "what storage exists", which does not settle what can be
//! MOUNTED in either direction — a partition-table entry may hold no filesystem,
//! and a disk with no table may hold one. So a rule that wants a filesystem has
//! to name a disk and a unit, which is the thing mount policy is trying to stop
//! doing. See docs/architecture/37-volume-manager.md.
//!
//! What it does NOT do
//! -------------------
//! It does not mount, and it is not in the I/O path. The descriptor names the
//! `block` device underneath and a client reads THAT directly; nothing is
//! proxied here. The partition manager proxies because it must rebase every
//! transfer onto a window, and this has no such job — which is why it ships as a
//! service rather than a driver.
//!
//! A table suppresses a volume
//! ---------------------------
//! A device carrying a GPT or an MBR holds partitions, not a filesystem, and
//! publishes no volume of its own — its partitions are separate `block` devices
//! and get their own. Without that rule a partitioned disk and the partition on
//! it would both be mountable things covering the same sectors.
//!
//! "No superblock matched" is NOT that rule. An unrecognised format reads
//! exactly like a blank disk, and both are legitimate things to select with
//! `ATTR{fstype}=="unknown"`, so a device with no table and no recognised
//! filesystem still publishes. Only a TABLE suppresses.
//!
//! Discovery
//! ---------
//! Subscribe to `block` first, enumerate second — the order that leaves no gap,
//! copied from the partition manager along with the two arrivals it drops: our
//! own endpoint, and an instance already known. See
//! docs/architecture/36-partition-manager-and-block-identity.md §2.
const std = @import("std");
const wasmos_io = @import("wasmos_io.zig");
const driver = @import("driver.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");
const abi = @import("wasmos_constants.zig");
const rec = @import("recognise.zig");
const be = @import("backends.zig");

// std.log, std.debug.print and panics print to the console (wasmos_io.zig).
pub const std_options = wasmos_io.guest.std_options;
pub const std_options_debug_io = wasmos_io.guest.io;
pub const panic = wasmos_io.guest.panic;
const log = std.log.scoped(.@"volume-manager");

/// Volumes published. One per mountable device; the bound is this service's own
/// state, not a property of the system.
const MAX_VOLUMES: usize = 16;
/// Backends lent the probe buffers. One entry per backend PROCESS, not per
/// device.
const MAX_BACKENDS: usize = 8;

const SECTOR_BYTES: u32 = 512;

const Volume = struct {
    /// This volume's own class instance: the fingerprint of its canonical id.
    instance: u32 = 0,
    desc: driver.VolumeDescriptor = .{},
    in_use: bool = false,
};

var g_volumes: [MAX_VOLUMES]Volume = @splat(.{});
var g_volume_count: usize = 0;

var g_proc_endpoint: i32 = -1;
/// The device manager's inventory endpoint, resolved once and kept. Negative
/// when it could not be resolved, which downgrades publishing to class
/// registration alone -- and with it every `SUBSYSTEM=="volume"` rule, because
/// rules match the INVENTORY, not the class.
var g_devmgr: i32 = -1;

/// Backend endpoints this process has lent its probe buffers to. Grants are per
/// PROCESS, so one entry covers every device a backend serves and a second
/// attempt would be refused as ALREADY_BORROWED. An entry is forgotten when a
/// device it serves is REMOVEd: a supervised driver comes back on a new
/// endpoint that needs its own grant. A backend still serving another device is
/// lent to again on its next probe, which the kernel refuses as
/// ALREADY_BORROWED and leaves its grant as it was.
var g_backends: be.Table(MAX_BACKENDS) = .{};

/// Devices seen under `block` but not yet probed. Queued rather than probed in
/// the handler: a probe is synchronous and a message handler must not block the
/// loop it runs on.
const Arrival = struct {
    instance: u32 = 0,
    endpoint: i32 = -1,
    in_use: bool = false,
    /// A RESCAN re-probes a device already in the table, which an arrival from
    /// the class never does.
    force: bool = false,
    /// Who to answer once the probe has run, and with which request id. A probe
    /// is synchronous and happens on the root task, so a RESCAN cannot be
    /// answered from the handler that received it -- the answer is the result.
    /// Negative when nothing is waiting, which is every arrival from the class.
    reply_to: i32 = -1,
    reply_id: i32 = 0,
};
var g_pending: [MAX_VOLUMES]Arrival = @splat(.{});

/// The root task parks on this and a handler settles it. Returning `yielded`
/// WITHOUT awaiting is not parking: the coroutine stays runnable, the runner
/// never reaches its poll, and the process spins at full CPU instead of
/// sleeping.
var g_wake_future: co.Future = .{};
var g_wake_promise: co.Promise = .{};
var g_root_parked: bool = false;
var g_next_request_id: i32 = 0x7400;

/// Buffer a backend writes a block descriptor into when we IDENTIFY a device.
var g_ident_bid: i32 = -1;
/// Buffer holding the read request we send downstream, reused for every probe.
var g_req_bid: i32 = -1;
/// Buffer the device manager reads published volume descriptors out of: one slot
/// per volume, lent READ for the life of the process.
///
/// Slotted rather than reused, and lent rather than merely written, because a
/// publish is fire-and-forget: the receiver reads the bytes at a moment of its
/// choosing, so a single slot rewritten by the next publish hands it whichever
/// descriptor arrived last, and a buffer it was never lent it cannot read at
/// all. The partition manager shipped without either and every publish was
/// refused at the read while class registration still succeeded -- so it looked
/// cosmetic while every rule addressed an empty registry.
var g_publish_bid: i32 = -1;
/// Buffer a prefix read lands in, PREFIX_BYTES long. Lent WRITE to the endpoint
/// being read for that one read and revoked after it (readPrefix), not once per
/// backend like the request buffers: a borrower holds one borrow per object, and
/// the partition manager reborrows a partition read's destination to the disk
/// beneath it -- a disk already holding its own grant of this buffer would
/// refuse that reborrow.
var g_prefix_bid: i32 = -1;

/// The prefix every recogniser shares, read once per device. Static rather than
/// a stack local: the Zig shadow stack is 8 KiB (see scripts/sdk/BUILD.py)
/// and 4 KiB of it would leave no room for the descriptors beside it. Probing is
/// single-threaded and non-reentrant, so one copy is enough.
var g_prefix: [rec.PREFIX_BYTES]u8 = @splat(0);

fn nextRequestId() i32 {
    g_next_request_id += 1;
    if (g_next_request_id < 0) g_next_request_id = 0x7400;
    return g_next_request_id;
}

fn idSlice(id: []const u8) []const u8 {
    var n: usize = 0;
    while (n < id.len and id[n] != 0) : (n += 1) {}
    return id[0..n];
}

/// Build a volume's canonical id: `volume:` prefixed to the backing device's.
/// Returns false if it does not fit, which must fail the registration — a
/// truncated id fingerprints to a different value than anyone looking for it
/// would compute.
fn buildVolumeId(device_id: []const u8, out: *[driver.VOLUME_ID_MAX]u8) bool {
    const prefix = "volume:";
    for (out) |*b| b.* = 0;
    if (device_id.len == 0) return false;
    if (prefix.len + device_id.len + 1 > out.len) return false;
    var n: usize = 0;
    for (prefix) |c| {
        out[n] = c;
        n += 1;
    }
    for (device_id) |c| {
        out[n] = c;
        n += 1;
    }
    return true;
}

// --- talking to a device (synchronous, probe only) ---------------------------

/// IDENTIFY a block device into `out`.
fn identifyDevice(endpoint_id: i32, instance: u32, out: *driver.BlockDescriptor) bool {
    if (g_ident_bid < 0) return false;
    const reply = driver.call(
        endpoint_id,
        driver.privateReplyEndpoint(),
        op.BLOCK_IPC_IDENTIFY_REQ,
        nextRequestId(),
        @intCast(instance),
        g_ident_bid,
        0,
        0,
    ) orelse return false;
    if (reply.type != op.BLOCK_IPC_IDENTIFY_RESP or reply.arg0 != 0) return false;
    if (reply.arg1 < @as(i32, @intCast(@sizeOf(driver.BlockDescriptor)))) return false;
    return driver.bufferRead(g_ident_bid, out, 0);
}

/// Read the recogniser prefix from a device's OWN LBA 0 into `g_prefix`.
///
/// "Its own LBA 0" is load-bearing. The partition manager rebases every
/// forwarded transfer onto the partition's window, so a descriptor's `lba_start`
/// says where the volume SITS and is never an address a client sends. Seeking to
/// it here would read past the superblock this is looking for.
fn readPrefix(endpoint_id: i32, instance: u32, sectors_available: u64) bool {
    if (g_req_bid < 0 or g_prefix_bid < 0) return false;
    const want: u32 = @intCast(rec.PREFIX_BYTES / SECTOR_BYTES);
    const count: u32 = if (sectors_available < want) @intCast(sectors_available) else want;
    if (count == 0) return false;

    var req = driver.BlockRequest{};
    req.target = instance;
    req.lba = 0;
    req.sector_count = count;
    req.dst_kind = driver.BLOCK_DST_XFER_BUFFER;
    req.dst_buffer_id = g_prefix_bid;

    const raw: [*]const u8 = @ptrCast(&req);
    const borrow = driver.bufferBorrow(endpoint_id, g_prefix_bid, driver.BUFFER_GRANT_WRITE) orelse return false;
    req.dst_borrow_id = borrow;
    if (!driver.bufferWrite(g_req_bid, raw[0..@sizeOf(driver.BlockRequest)], 0)) {
        driver.bufferUnborrow(borrow);
        return false;
    }
    // TODO(#139): this read blocks the whole service until the device answers;
    // a device that needs this service to answer first (or never answers) stalls
    // every request queued behind it. It belongs on a future, not driver.call.
    const reply = driver.call(
        endpoint_id,
        driver.privateReplyEndpoint(),
        op.BLOCK_IPC_READ_REQ,
        nextRequestId(),
        g_req_bid,
        0,
        @intCast(@sizeOf(driver.BlockRequest)),
        0,
    );
    driver.bufferUnborrow(borrow);
    const r = reply orelse return false;
    if (r.type != op.BLOCK_IPC_READ_RESP or r.arg0 != 0) return false;
    // A server may move fewer sectors than asked and say so; the prefix then
    // ends where the data does, and the rest stays zero.
    if (r.arg1 <= 0 or r.arg1 > @as(i32, @intCast(count))) return false;
    const moved: u32 = @intCast(r.arg1);

    for (&g_prefix) |*b| b.* = 0;
    return driver.bufferReadBytes(g_prefix_bid, g_prefix[0 .. moved * SECTOR_BYTES], 0);
}

// --- publishing --------------------------------------------------------------

fn publishVolume(vol: *Volume, slot: usize) void {
    if (driver.registerService(
        g_proc_endpoint,
        endpoint(),
        "volume",
        "volume",
        vol.instance,
        nextRequestId(),
    ) == null) {
        log.err("class register failed id={s}", .{idSlice(&vol.desc.canonical_id)});
        return;
    }

    if (g_devmgr >= 0 and g_publish_bid >= 0 and slot < MAX_VOLUMES) {
        const offset: u32 = @intCast(slot * @sizeOf(driver.VolumeDescriptor));
        const raw: [*]const u8 = @ptrCast(&vol.desc);
        if (driver.bufferWrite(g_publish_bid, raw[0..@sizeOf(driver.VolumeDescriptor)], offset)) {
            _ = driver.send(
                g_devmgr,
                endpoint(),
                op.DEVMGR_PUBLISH_VOLUME,
                0,
                g_publish_bid,
                @intCast(offset),
                @intCast(@sizeOf(driver.VolumeDescriptor)),
                0,
            );
        }
    }

    const has_label = (vol.desc.flags & @as(u32, @intCast(abi.VOLUME_DESCRIPTOR_FLAG_HAS_LABEL))) != 0;
    const has_uuid = (vol.desc.flags & @as(u32, @intCast(abi.VOLUME_DESCRIPTOR_FLAG_HAS_UUID))) != 0;
    log.info("volume id={s} fstype={s}{s}{s}{s}{f} sectors={d} instance={d}", .{
        idSlice(&vol.desc.canonical_id),
        fsTypeName(vol.desc.fs_type),
        if (has_label) " label=" else "",
        if (has_label) idSlice(&vol.desc.label) else "",
        if (has_uuid) " uuid=" else "",
        UuidText{ .desc = &vol.desc, .present = has_uuid },
        vol.desc.lba_count,
        vol.instance,
    });
}

/// A volume's uuid in the spelling ATTR{uuid} takes: lower-case hex,
/// hyphenated at the canonical GUID groups when the format's identity is that
/// wide. A rule selects a volume by this value, and nothing else on the system
/// prints it: a FAT serial otherwise has to be read out of the boot sector by
/// hand, and a WFS uuid recovered from whatever mkfs_wfs printed at format
/// time. Lower case deliberately: mkfs_wfs prints a uuid in lower case, and a
/// rule's value gets pasted from one report or the other. The rule parser
/// accepts either case, so this is about the two reports agreeing on sight,
/// not about what parses. Formats as nothing when `present` is false.
const UuidText = struct {
    desc: *const driver.VolumeDescriptor,
    present: bool,

    pub fn format(self: UuidText, w: *std.Io.Writer) std.Io.Writer.Error!void {
        if (!self.present) return;
        const d = self.desc;
        var i: usize = 0;
        while (i < d.uuid_len and i < d.uuid.len) : (i += 1) {
            if (d.uuid_len == 16 and (i == 4 or i == 6 or i == 8 or i == 10)) try w.writeByte('-');
            try w.print("{x:0>2}", .{d.uuid[i]});
        }
    }
};

fn fsTypeName(fs_type: u32) []const u8 {
    if (fs_type == @as(u32, @intCast(abi.FS_TYPE_FAT))) return "fat";
    if (fs_type == @as(u32, @intCast(abi.FS_TYPE_WFS))) return "wfs";
    return "unknown";
}

// --- probing -----------------------------------------------------------------

fn volumeKnown(backing: u32) bool {
    return volumeSlotFor(backing) != null;
}

/// The slot holding the volume on `backing`, or null.
///
/// Returned as an INDEX rather than a pointer because probeDevice needs the slot
/// number to address the publish buffer, where each volume owns one descriptor's
/// worth of space.
fn volumeSlotFor(backing: u32) ?usize {
    var i: usize = 0;
    while (i < g_volume_count) : (i += 1) {
        if (g_volumes[i].in_use and g_volumes[i].desc.backing_instance == backing) return i;
    }
    return null;
}

fn grantBackend(ep: i32) void {
    switch (g_backends.note(ep)) {
        .lend => {},
        .known => return,
        .full => {
            log.warn("backend table full; a block driver was not lent our buffers", .{});
            return;
        },
    }
    _ = driver.bufferBorrow(ep, g_ident_bid, driver.BUFFER_GRANT_WRITE);
    _ = driver.bufferBorrow(ep, g_req_bid, driver.BUFFER_GRANT_READ);
}

/// Probe one `block` device and publish a volume for it, unless it holds a
/// partition table.
/// Probe one device and publish or update the volume on it.
///
/// Returns whether a volume is present on the device afterwards, which is what a
/// RESCAN reports back. A device carrying a partition table, or a filesystem
/// nothing recognises, is not a failure -- it simply has no volume of its own.
fn probeDevice(instance: u32, provider_endpoint: i32) bool {
    const existing = volumeSlotFor(instance);
    if (existing == null and g_volume_count >= MAX_VOLUMES) {
        log.warn("volume table full; a device went unprobed", .{});
        return false;
    }
    grantBackend(provider_endpoint);

    var dev = driver.BlockDescriptor{};
    if (!identifyDevice(provider_endpoint, instance, &dev)) return false;
    if (dev.version != driver.BLOCK_DESCRIPTOR_VERSION) return false;
    if (!readPrefix(provider_endpoint, instance, dev.lba_count)) {
        log.warn("prefix read failed on {s}", .{idSlice(&dev.canonical_id)});
        return false;
    }

    // A table means partitions, and a partition is its own `block` device with
    // its own volume. Publishing here too would make the disk and the partition
    // on it two mountable things over the same sectors.
    const scheme = rec.detectScheme(g_prefix[0..]);
    if (scheme != .none) {
        log.info("device probed id={s} holds a {s}; its partitions are the volumes, volumes={d}", .{
            idSlice(&dev.canonical_id),
            if (scheme == .gpt) "gpt" else "mbr",
            g_volume_count,
        });
        // TODO: a device that GAINED a table still advertises the volume it had
        // before, because retiring one means unregistering it from the class and
        // telling the device manager, and neither has an unregister path. Until
        // then a rescan can change what a volume IS but not make one go away.
        return existing != null;
    }

    const verdict = rec.recognise(g_prefix[0..]);

    const slot = existing orelse g_volume_count;
    var vol = &g_volumes[slot];
    // The CLAIM belongs to whoever holds the volume, not to the probe, so a
    // re-probe must not clear it -- the tool that asked for this rescan is
    // usually the one that will mount the volume next, and a lost claim would
    // let something else format it underneath.
    const held: u32 = vol.desc.flags & @as(u32, @intCast(abi.VOLUME_DESCRIPTOR_FLAG_CLAIMED));
    vol.* = .{};

    var desc = driver.VolumeDescriptor{};
    desc.fs_type = verdict.fs_type;
    desc.backing_instance = instance;
    desc.flags = @intCast(abi.VOLUME_DESCRIPTOR_FLAG_PRESENT);
    desc.lba_start = 0;
    desc.lba_count = dev.lba_count;
    desc.sector_bytes = if (dev.sector_bytes != 0) dev.sector_bytes else SECTOR_BYTES;
    if (verdict.has_label) {
        desc.flags |= @as(u32, @intCast(abi.VOLUME_DESCRIPTOR_FLAG_HAS_LABEL));
        const n = if (verdict.label.len < desc.label.len) verdict.label.len else desc.label.len;
        var i: usize = 0;
        while (i < n) : (i += 1) desc.label[i] = verdict.label[i];
    }
    if (verdict.has_uuid) {
        desc.flags |= @as(u32, @intCast(abi.VOLUME_DESCRIPTOR_FLAG_HAS_UUID));
        desc.uuid = verdict.uuid;
        desc.uuid_len = verdict.uuid_len;
    }
    if ((dev.flags & @as(u32, @intCast(abi.BLOCK_DESCRIPTOR_FLAG_READ_ONLY))) != 0) {
        desc.flags |= @as(u32, @intCast(abi.VOLUME_DESCRIPTOR_FLAG_READ_ONLY));
    }
    if (!buildVolumeId(idSlice(&dev.canonical_id), &desc.canonical_id)) return false;
    desc.flags |= held;

    vol.desc = desc;
    vol.instance = driver.blockFingerprint(idSlice(&desc.canonical_id));
    if (vol.instance == 0) return false;
    vol.in_use = true;
    if (existing == null) g_volume_count += 1;
    // Re-publishing is an UPDATE: the class instance is a fingerprint of a
    // canonical id derived from the device, so a re-probe produces the same one,
    // and the registry treats a repeat from the same owner as an update that
    // emits no arrival event.
    publishVolume(vol, slot);

    // The running total, reported HERE rather than by the caller because this is
    // where the device's canonical id is in hand. A class instance is a
    // fingerprint of that id, so a line carrying only the instance cannot be
    // tied to the device every other service names -- and every other service
    // names it by id.
    //
    // `ready volumes=` carries no total: this service starts from the initfs,
    // ahead of every disk driver, so its startup sweep finds nothing and each
    // device is probed as it registers.
    log.info("device {s} id={s} fs={s} volumes={d}", .{
        if (existing != null) "re-probed" else "probed",
        idSlice(&dev.canonical_id),
        fsTypeName(desc.fs_type),
        g_volume_count,
    });
    return true;
}

// --- discovery ---------------------------------------------------------------

fn noteArrival(instance: u32, provider_endpoint: i32) void {
    queueArrival(instance, provider_endpoint, false, -1, 0);
}

/// Queue a probe and wake the root task.
///
/// `force` re-probes a device already in the table, which only a RESCAN does.
/// `reply_to` is answered once the probe has run; an arrival from the class
/// passes -1, because nothing is waiting on it.
fn queueArrival(instance: u32, provider_endpoint: i32, force: bool, reply_to: i32, reply_id: i32) void {
    // Our own endpoint serves the `volume` class, not `block`, so it can never
    // appear here -- unlike the partition manager, which publishes INTO the class
    // it subscribes to. Checked anyway: the cost is one comparison and the
    // failure it prevents is IDENTIFYing ourselves and blocking forever.
    // Our own endpoint serves the `volume` class, so it never arrives under
    // `block`; a rescan passes -1 because its provider is resolved on the root
    // task, and must not be caught by this.
    if (provider_endpoint >= 0 and provider_endpoint == endpoint()) {
        if (reply_to >= 0) sendError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
        return;
    }
    if (!force and volumeKnown(instance)) return;
    for (&g_pending) |*a| {
        // An arrival already queued for this device covers a rescan of it too,
        // but only once it has been upgraded to one: a queued RESCAN must not be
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
    for (&g_pending) |*a| {
        if (a.in_use) continue;
        a.* = .{
            .instance = instance,
            .endpoint = provider_endpoint,
            .in_use = true,
            .force = force,
            .reply_to = reply_to,
            .reply_id = reply_id,
        };
        if (g_root_parked) {
            g_root_parked = false;
            _ = g_wake_promise.resolve(0);
        }
        return;
    }
    log.warn("arrival queue full; a device went unprobed", .{});
    if (reply_to >= 0) sendError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_QUEUE_FULL);
}

/// Probe every queued arrival. Runs on the root task, which is this process's
/// own thread of control: a probe is synchronous, and running it from the
/// message handler would block the loop that handler was dispatched from.
fn drainArrivals() void {
    for (&g_pending) |*a| {
        if (!a.in_use) continue;
        const instance = a.instance;
        var provider_endpoint = a.endpoint;
        const force = a.force;
        const reply_to = a.reply_to;
        const reply_id = a.reply_id;
        // Cleared BEFORE the probe, which is synchronous and pumps this
        // process's loop: a handler running inside it may queue another arrival,
        // and it must not find this slot still occupied by the one being served.
        a.* = .{};
        if (!force and volumeKnown(instance)) {
            if (reply_to >= 0) {
                _ = driver.send(reply_to, endpoint(), op.VOLUME_IPC_RESP, reply_id, 0, 1, 0, 0);
            }
            continue;
        }
        if (provider_endpoint < 0) {
            // A rescan queued without one. Resolved here rather than in the
            // handler because the lookup blocks.
            provider_endpoint = findBlockProvider(instance) orelse {
                if (reply_to >= 0) {
                    sendError(reply_to, reply_id, status.WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT);
                }
                continue;
            };
        }
        const present = probeDevice(instance, provider_endpoint);
        if (reply_to >= 0) {
            _ = driver.send(
                reply_to,
                endpoint(),
                op.VOLUME_IPC_RESP,
                reply_id,
                0,
                if (present) 1 else 0,
                0,
                0,
            );
        }
    }
}

/// Subscribe to the `block` class, then probe every device already registered.
/// Subscription FIRST: a device registering between the two fires an event that
/// is waiting when the loop starts, where subscribing afterwards would lose it.
/// Resolve the device manager's inventory endpoint and lend it the publish
/// buffer. Resolved once; the result, including a failure, stands for the life
/// of the process.
fn resolveDevmgr() void {
    const ep = driver.lookupService(g_proc_endpoint, "devmgr.inv", nextRequestId(), 64) orelse {
        log.warn("devmgr inventory unavailable; volumes unpublished to it", .{});
        return;
    };
    if (g_publish_bid < 0 or
        driver.bufferBorrow(ep, g_publish_bid, driver.BUFFER_GRANT_READ) == null)
    {
        log.warn("publish buffer grant failed; volumes unpublished to devmgr", .{});
        return;
    }
    g_devmgr = ep;
}

fn discoverVolumes() void {
    resolveDevmgr();

    if (!driver.subscribeClass(g_proc_endpoint, endpoint(), "block", nextRequestId())) {
        log.warn("block class subscribe failed; later devices go unprobed", .{});
    }

    var providers: [MAX_VOLUMES]driver.ClassEntry = undefined;
    const total = driver.lookupClass(g_proc_endpoint, "block", providers[0..], nextRequestId()) orelse {
        log.warn("block class lookup failed; no devices probed", .{});
        return;
    };
    const found: usize = @intCast(total);
    const seen: usize = if (found < providers.len) found else providers.len;
    if (found > providers.len) {
        log.warn("{d} block providers present, probing the first {d}", .{ found, providers.len });
    }

    var i: usize = 0;
    while (i < seen) : (i += 1) {
        if (volumeKnown(providers[i].instance)) continue;
        _ = probeDevice(providers[i].instance, @intCast(providers[i].endpoint));
    }
}

// --- serving -----------------------------------------------------------------

fn findVolume(instance: u32) ?*Volume {
    for (&g_volumes) |*v| {
        if (v.in_use and v.instance == instance) return v;
    }
    return null;
}

fn sendError(dest: i32, request_id: i32, code: i32) void {
    _ = driver.send(dest, endpoint(), op.VOLUME_IPC_ERROR, request_id, code, 0, 0, 0);
}

/// Answer IDENTIFY by writing a descriptor into the CLIENT's buffer, exactly as
/// a block backend answers for a disk.
fn handleIdentify(msg: *const co.IpcMessage) void {
    const vol = findVolume(@bitCast(msg.arg0)) orelse {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT);
        return;
    };
    if (msg.arg1 <= 0) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
        return;
    }
    // Only a buffer the SENDER lent: the kernel would admit the write on any
    // WRITE grant this service holds, so a buffer id alone would let one client
    // overwrite another's.
    _ = driver.bufferLentBorrow(msg.arg1, msg.source, driver.BUFFER_GRANT_WRITE) catch {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NOT_LENT);
        return;
    };
    const raw: [*]const u8 = @ptrCast(&vol.desc);
    if (!driver.bufferWrite(msg.arg1, raw[0..@sizeOf(driver.VolumeDescriptor)], 0)) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NO_DESCRIPTOR);
        return;
    }
    _ = driver.send(
        msg.source,
        endpoint(),
        op.VOLUME_IPC_IDENTIFY_RESP,
        msg.request_id,
        0,
        @intCast(@sizeOf(driver.VolumeDescriptor)),
        0,
        0,
    );
}

/// Record or release a mount claim. Advisory: this service is not in the I/O
/// path, so a tool that does not ask is not stopped. It is what `fsck` and
/// `mkfs` consult before touching a volume that may be mounted.
fn handleClaim(msg: *const co.IpcMessage) void {
    const vol = findVolume(@bitCast(msg.arg0)) orelse {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT);
        return;
    };
    const bit: u32 = @intCast(abi.VOLUME_DESCRIPTOR_FLAG_CLAIMED);
    if (msg.arg1 != 0) vol.desc.flags |= bit else vol.desc.flags &= ~bit;
    _ = driver.send(msg.source, endpoint(), op.VOLUME_IPC_RESP, msg.request_id, 0, 0, 0, 0);
}

/// Re-probe a device and update the volume on it.
///
/// arg0 is the DEVICE's `block` class instance, not the volume's: a caller that
/// has just written a filesystem knows which disk it wrote, and the volume it
/// wants to exist afterwards may not exist yet.
///
/// Answered from drainArrivals, not here. A probe is synchronous and runs on the
/// root task, so answering from this handler would mean either blocking the loop
/// the handler was dispatched from or reporting a result nothing had produced.
fn handleRescan(msg: *const co.IpcMessage) void {
    const instance: u32 = @bitCast(msg.arg0);
    if (instance == 0) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_BLOCK_DEV_BAD_REQUEST);
        return;
    }
    // The provider is NOT resolved here. Looking it up means a class lookup
    // against the process manager, which blocks -- and a handler that blocks
    // stops this service dispatching the IDENTIFY and CLAIM requests it exists
    // to answer, for as long as the process manager takes. The root task already
    // does the blocking half of a probe; the lookup belongs beside it.
    queueArrival(instance, -1, true, msg.source, msg.request_id);
}

/// The endpoint serving `instance` in the `block` class, or null.
///
/// Called from the ROOT task only: a class lookup waits for the process
/// manager's reply.
///
/// Looked up per rescan rather than remembered from the arrival that first
/// probed the device: a backend can be restarted, and a rescan naming a stale
/// endpoint would block on a reply nothing will send.
fn findBlockProvider(instance: u32) ?i32 {
    var providers: [MAX_VOLUMES]driver.ClassEntry = undefined;
    const found = driver.lookupClass(g_proc_endpoint, "block", providers[0..], nextRequestId()) orelse
        return null;
    const total: usize = if (found < 0) 0 else @intCast(found);
    const seen: usize = if (total < providers.len) total else providers.len;
    var i: usize = 0;
    while (i < seen) : (i += 1) {
        if (providers[i].instance == instance) return @intCast(providers[i].endpoint);
    }
    return null;
}

/// An existence event for the `block` class: arg0 names the kind, arg1 the
/// instance, arg2 the provider's endpoint, arg3 its pid.
///
/// A REMOVE retires no volume: a volume is a record of what a device holds, and
/// a supervised driver that ends comes back serving the same content under the
/// same instance, so its volume stays as it was and the device's return finds
/// it already recorded. REMOVE only forgets the backend's grants, which ended
/// with it. Retiring a volume means unregistering it and telling every
/// consumer, which is a teardown path with no caller today.
/// TODO: retire a volume when its backing device is gone for good.
fn handleClassEvent(msg: *const co.IpcMessage) void {
    if (msg.arg0 == @as(i32, @intCast(abi.SVC_CLASS_EVENT_REMOVE))) {
        g_backends.forget(msg.arg2);
        return;
    }
    if (msg.arg0 != @as(i32, @intCast(abi.SVC_CLASS_EVENT_ADD))) return;
    noteArrival(@bitCast(msg.arg1), msg.arg2);
}

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    switch (msg.type) {
        op.VOLUME_IPC_IDENTIFY_REQ => handleIdentify(msg),
        op.VOLUME_IPC_CLAIM_REQ => handleClaim(msg),
        op.VOLUME_IPC_RESCAN_REQ => handleRescan(msg),
        op.SVC_IPC_CLASS_EVENT => handleClassEvent(msg),
        else => {},
    }
}

// --- async service contract --------------------------------------------------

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

fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

fn prepare(user: ?*anyopaque, arg0: i32, arg1: i32, arg2: i32, arg3: i32) callconv(.c) void {
    _ = user;
    _ = arg0;
    _ = arg1;
    _ = arg2;
    _ = arg3;

    loop().default_on_message = @ptrCast(&onMessage);
    g_proc_endpoint = driver.procEndpoint();

    g_prefix_bid = driver.bufferAcquire(rec.PREFIX_BYTES) orelse {
        log.err("prefix buffer unavailable; cannot read a superblock", .{});
        return;
    };
    g_ident_bid = driver.bufferAcquire(@sizeOf(driver.BlockDescriptor)) orelse {
        log.err("descriptor buffer unavailable", .{});
        return;
    };
    g_req_bid = driver.bufferAcquire(@sizeOf(driver.BlockRequest)) orelse {
        log.err("request buffer unavailable", .{});
        return;
    };
    g_publish_bid = driver.bufferAcquire(
        MAX_VOLUMES * @sizeOf(driver.VolumeDescriptor),
    ) orelse {
        log.err("publish buffer unavailable", .{});
        return;
    };

    discoverVolumes();

    log.info("ready volumes={d}", .{g_volume_count});

    driver.notifyReady(g_proc_endpoint);
}

/// Probes devices that arrive after bring-up, and otherwise parks. A stackless
/// task resumes from the TOP, so draining before the await is what makes this a
/// loop rather than a one-shot.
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

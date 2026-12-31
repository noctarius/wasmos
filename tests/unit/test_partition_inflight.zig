//! Unit tests for the partition manager's in-flight transfer table
//! (src/drivers/block/partition/inflight.zig).
//!
//! The partition manager forwards a client's transfer to the disk beneath the
//! partition by staging a rewritten request descriptor in a buffer it owns and
//! lends to the disk. The disk reads that descriptor when it reaches the
//! message, which may be after the partition manager has forwarded more
//! transfers. These cases stage descriptors into byte arrays standing in for
//! the lent buffers, and read one back the way the disk would.
const std = @import("std");
const inf = @import("inflight");

const gpa = std.testing.allocator;

/// Stands in for sizeof(wasmos_block_request_t); the table depends only on it
/// being the stride.
const DESC: u32 = 48;

/// A table and the downstream request buffers it was given, standing in for
/// the transfer buffers the driver acquires: buffer id `i + 1` is `bufs[i]`.
const Env = struct {
    table: inf.Table = inf.Table.init(DESC),
    bufs: std.ArrayList([]u8) = .empty,

    fn deinit(env: *Env) void {
        env.table.deinit(gpa);
        for (env.bufs.items) |b| gpa.free(b);
        env.bufs.deinit(gpa);
    }

    fn acquire(env: *Env, bytes: u32) !i32 {
        const b = try gpa.alloc(u8, bytes);
        @memset(b, 0);
        env.bufs.append(gpa, b) catch |err| {
            gpa.free(b);
            return err;
        };
        return @intCast(env.bufs.items.len);
    }

    /// A free entry, growing the table by a chunk when every entry is live,
    /// the way the driver does.
    fn claim(env: *Env) !*inf.Inflight {
        if (env.table.claim()) |e| return e;
        const bytes = env.table.nextChunkBytes();
        const id = try env.acquire(bytes);
        try env.table.grow(gpa, id, bytes);
        return env.table.claim() orelse error.TableFull;
    }

    /// The bytes a disk reads for `e`'s descriptor.
    fn slot(env: *Env, e: *const inf.Inflight) []u8 {
        const buf = env.bufs.items[@intCast(e.req_buffer - 1)];
        return buf[e.req_offset .. e.req_offset + DESC];
    }

    fn stage(env: *Env, e: *const inf.Inflight, fill: u8) void {
        @memset(env.slot(e), fill);
    }
};

fn allEqual(bytes: []const u8, value: u8) bool {
    for (bytes) |b| {
        if (b != value) return false;
    }
    return true;
}

/// A live entry's descriptor slot: the buffer it is staged in and its offset
/// there. It spans DESC bytes.
const Slot = struct { buffer: i32, offset: u32 };

fn slotOf(e: *const inf.Inflight) Slot {
    return .{ .buffer = e.req_buffer, .offset = e.req_offset };
}

fn overlaps(a: Slot, b: Slot) bool {
    if (a.buffer != b.buffer) return false;
    return a.offset < b.offset + DESC and b.offset < a.offset + DESC;
}

fn expectDisjoint(live: []const *inf.Inflight) !void {
    for (live, 0..) |a, i| {
        for (live[i + 1 ..]) |b| {
            try std.testing.expect(a != b);
            try std.testing.expect(!overlaps(slotOf(a), slotOf(b)));
        }
    }
}

// Regression: 2026-11-16-partmgr-shared-request-slot -- every forwarded
// transfer staged its descriptor at offset 0 of one buffer, so a second
// transfer forwarded before the disk had read the first rewrote it: the first
// request was served with the second's disk, LBA and destination borrow. With
// /boot and /user both partitions, /boot's FAT read /user's sectors into its
// one-sector cache under its root-directory LBA, every later lookup hit that
// poisoned entry, and the boot panicked init_no_sysinit after 512 NOT_FOUNDs.
test "staging a second transfer leaves the first one's descriptor intact" {
    var env = Env{};
    defer env.deinit();

    const a = try env.claim();
    env.stage(a, 0xAA);
    a.down_request_id = 1;
    a.in_use = true;

    const b = try env.claim();
    try std.testing.expect(a != b);
    env.stage(b, 0xBB);
    b.down_request_id = 2;
    b.in_use = true;

    // The disk now reaches the FIRST message and reads its descriptor.
    try std.testing.expect(allEqual(env.slot(a), 0xAA));
    try std.testing.expect(allEqual(env.slot(b), 0xBB));
}

test "an answered transfer's entry is reused with the same slot" {
    var env = Env{};
    defer env.deinit();

    var live: [8]*inf.Inflight = undefined;
    for (&live, 0..) |*slot, i| {
        const e = try env.claim();
        e.down_request_id = @intCast(100 + i);
        e.in_use = true;
        slot.* = e;
    }

    const answered = env.table.findByDownId(103) orelse return error.NotFound;
    try std.testing.expect(answered == live[3]);
    const where = slotOf(answered);
    answered.in_use = false;

    const next = try env.claim();
    try std.testing.expect(next == answered);
    try std.testing.expectEqual(where, slotOf(next));
    try std.testing.expect(env.table.findByDownId(103) == null);
}

// Regression: 2026-11-22-block-transfer-lost-across-a-driver-restart -- a
// transfer forwarded to a disk driver that ended was failed with
// WASMOS_ERR_BLOCK_DEV_GONE although its successor served the same disk a
// moment later. A held entry keeps its descriptor slot, is found again per
// disk, and is never matched by a reply from the driver that ended.
test "a held transfer keeps its slot and answers no late reply" {
    var env = Env{};
    defer env.deinit();

    const e = try env.claim();
    env.stage(e, 0xCC);
    e.down_request_id = 41;
    e.down_borrow_id = 9;
    e.server = 30;
    e.disk = 1;
    e.in_use = true;
    const where = slotOf(e);

    try std.testing.expect(!env.table.anyHeld());
    inf.Table.hold(e);
    try std.testing.expect(env.table.anyHeld());
    try std.testing.expect(env.table.findByDownId(41) == null);
    try std.testing.expect(env.table.findByDownId(0) == null);
    try std.testing.expectEqual(@as(i32, -1), e.down_borrow_id);
    try std.testing.expectEqual(where, slotOf(e));
    try std.testing.expect(allEqual(env.slot(e), 0xCC));

    try std.testing.expect(env.table.nextHeld(0) == null);
    try std.testing.expect(env.table.nextHeld(1) == e);

    // Resent: on the wire again under a new id, and found by it.
    e.held = false;
    e.down_request_id = 42;
    try std.testing.expect(env.table.findByDownId(42) == e);
    try std.testing.expect(env.table.nextHeld(1) == null);
    try std.testing.expect(!env.table.anyHeld());
}

test "held transfers are found per disk until each is resent or freed" {
    var env = Env{};
    defer env.deinit();

    var live: [3]*inf.Inflight = undefined;
    for (&live, 0..) |*slot, i| {
        const e = try env.claim();
        e.down_request_id = @intCast(10 + i);
        e.disk = if (i == 1) 2 else 3;
        e.in_use = true;
        slot.* = e;
    }
    for (live) |e| inf.Table.hold(e);

    var resent: usize = 0;
    while (env.table.nextHeld(3)) |e| {
        e.held = false;
        e.down_request_id = @intCast(100 + resent);
        resent += 1;
    }
    try std.testing.expectEqual(@as(usize, 2), resent);
    try std.testing.expect(env.table.nextHeld(2) == live[1]);
    live[1].in_use = false;
    try std.testing.expect(env.table.nextHeld(2) == null);
    try std.testing.expect(!env.table.anyHeld());
}

// --- growth ------------------------------------------------------------------

/// Transfers kept in flight at once by the growth cases: enough that the table
/// grows several times over.
const MANY: usize = 64;

// Regression: #1276 -- the table held a fixed 8 entries across every disk and
// partition, so the 9th concurrent transfer was refused BLOCK_DEV_NOT_READY:
// fs-fat alone keeps 8 in flight per mount, and /boot, /user and a WFS volume
// all share the table, so one filesystem starved the others and each refusal
// reached its fs driver as a failed transfer.
test "the table grows past any fixed count, each live transfer in a disjoint slot" {
    var env = Env{};
    defer env.deinit();

    var live: [MANY]*inf.Inflight = undefined;
    for (&live, 0..) |*slot, i| {
        const e = env.claim() catch |err| {
            std.debug.print("claim {d} of {d} refused: {s}\n", .{ i + 1, MANY, @errorName(err) });
            return err;
        };
        env.stage(e, @intCast(i + 1));
        e.down_request_id = @intCast(i + 1);
        e.in_use = true;
        slot.* = e;
    }
    try std.testing.expect(env.bufs.items.len > 1);
    try expectDisjoint(&live);
    // Staging the later transfers, in buffers acquired after the first ones
    // were sent, left every earlier descriptor as it was.
    for (live, 0..) |e, i| {
        try std.testing.expect(allEqual(env.slot(e), @intCast(i + 1)));
        try std.testing.expect(env.table.findByDownId(@intCast(i + 1)) == e);
    }
}

// Regression: #1276 -- a slot is the bytes a disk reads when it reaches the
// message, so it may pass to another transfer only once its own is answered.
test "a slot passes to another transfer only after its entry is released" {
    var env = Env{};
    defer env.deinit();

    var live: [MANY]*inf.Inflight = undefined;
    for (&live, 0..) |*slot, i| {
        const e = try env.claim();
        e.down_request_id = @intCast(i + 1);
        e.in_use = true;
        slot.* = e;
    }

    // Everything live: the next transfer gets a slot no live one holds.
    const extra = try env.claim();
    for (live) |e| {
        try std.testing.expect(extra != e);
        try std.testing.expect(!overlaps(slotOf(extra), slotOf(e)));
    }
    extra.in_use = true;

    // One answered: its slot is the one handed out next.
    const answered = live[MANY / 2];
    const freed = slotOf(answered);
    answered.in_use = false;
    const next = try env.claim();
    try std.testing.expect(next == answered);
    try std.testing.expectEqual(freed, slotOf(next));
}

// Regression: #1276 -- a held transfer's descriptor is resent to the disk's
// next driver from where it is staged, so growing the table for new transfers
// must neither move a held entry's slot nor hand it to anyone else.
test "held transfers keep their slots while the table grows" {
    var env = Env{};
    defer env.deinit();

    var held: [MANY / 4]*inf.Inflight = undefined;
    var held_slots: [MANY / 4]Slot = undefined;
    for (&held, &held_slots, 0..) |*slot, *where, i| {
        const e = try env.claim();
        env.stage(e, 0xEE);
        e.down_request_id = @intCast(i + 1);
        e.disk = 1;
        e.in_use = true;
        inf.Table.hold(e);
        slot.* = e;
        where.* = slotOf(e);
    }

    var live: [MANY]*inf.Inflight = undefined;
    for (&live, 0..) |*slot, i| {
        const e = try env.claim();
        env.stage(e, 0x11);
        e.down_request_id = @intCast(1000 + i);
        e.in_use = true;
        slot.* = e;
    }

    for (held, held_slots) |e, where| {
        try std.testing.expect(e.held);
        try std.testing.expectEqual(where, slotOf(e));
        try std.testing.expect(allEqual(env.slot(e), 0xEE));
        for (live) |l| try std.testing.expect(!overlaps(where, slotOf(l)));
    }
    var resent: usize = 0;
    while (env.table.nextHeld(1)) |e| {
        e.held = false;
        e.down_request_id = @intCast(5000 + resent);
        resent += 1;
    }
    try std.testing.expectEqual(held.len, resent);
}

// Regression: #1276 -- memory is the table's only bound, so running out of it
// is the only refusal, and a refused growth leaves the table as it was rather
// than half grown.
test "a growth the allocator refuses leaves the table unchanged" {
    var env = Env{};
    defer env.deinit();

    const e = try env.claim();
    e.in_use = true;
    const before = env.table.capacity;
    while (env.table.claim()) |free| free.in_use = true;

    var failing = std.testing.FailingAllocator.init(gpa, .{ .fail_index = 1 });
    const bytes = env.table.nextChunkBytes();
    const id = try env.acquire(bytes);
    try std.testing.expectError(error.OutOfMemory, env.table.grow(failing.allocator(), id, bytes));
    try std.testing.expectEqual(before, env.table.capacity);
    try std.testing.expect(env.table.claim() == null);

    try std.testing.expectError(error.BufferTooSmall, env.table.grow(gpa, id, DESC - 1));
    try std.testing.expect(env.table.claim() == null);

    // With memory back, the same buffer grows it.
    try env.table.grow(gpa, id, bytes);
    try std.testing.expect(env.table.capacity > before);
    const next = env.table.claim() orelse return error.NoEntry;
    try std.testing.expectEqual(id, next.req_buffer);
}

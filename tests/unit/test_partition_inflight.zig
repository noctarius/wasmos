//! Unit tests for the partition manager's in-flight transfer table
//! (src/drivers/block/partition/inflight.zig).
//!
//! The partition manager forwards a client's transfer to the disk beneath the
//! partition by staging a rewritten request descriptor in a buffer it owns and
//! lends to the disk. The disk reads that descriptor when it reaches the
//! message, which may be after the partition manager has forwarded more
//! transfers. These cases run the table against a model of the kernel's
//! transfer-buffer registry, stage descriptors into its buffers, and read one
//! back the way the disk would.
const std = @import("std");
const inf = @import("inflight");

const gpa = std.testing.allocator;

/// Stands in for sizeof(wasmos_block_request_t); the table depends only on it
/// being the stride.
const DESC: u32 = 48;
/// Stands in for one transfer-buffer page. Four slots and a tail too short
/// for a fifth, so growth happens often and a partial slot is never carved.
const CHUNK: u32 = DESC * 4 + DESC / 2;
const PER_CHUNK: usize = 4;

/// Codes the model kernel answers with. The table passes them through
/// untouched, so their values only have to be negative and distinct.
const ALREADY_BORROWED: i32 = -100;
const INACTIVE_BORROW: i32 = -101;
const REFUSED: i32 = -102;

/// The kernel's transfer-buffer registry, as far as the table can observe
/// it: buffers acquired and released, and borrows lent, unborrowed and
/// revoked, with one active borrow per object per borrower (doc 12).
const Kernel = struct {
    const Buf = struct { id: i32, bytes: []u8, released: bool = false };
    const Borrow = struct { id: i32, endpoint: i32, buffer: i32, active: bool = true };

    bufs: std.ArrayList(Buf) = .empty,
    borrows: std.ArrayList(Borrow) = .empty,
    /// Sizes asked of `acquire`, in order.
    acquired: std.ArrayList(u32) = .empty,
    lend_calls: usize = 0,
    already_borrowed: usize = 0,
    inactive_unborrows: usize = 0,
    /// The code the next `acquire` / `lend` is refused with, once.
    refuse_acquire: ?i32 = null,
    refuse_lend: ?i32 = null,

    fn deinit(k: *Kernel) void {
        for (k.bufs.items) |b| gpa.free(b.bytes);
        k.bufs.deinit(gpa);
        k.borrows.deinit(gpa);
        k.acquired.deinit(gpa);
    }

    fn of(ctx: ?*anyopaque) *Kernel {
        return @ptrCast(@alignCast(ctx.?));
    }

    fn acquire(ctx: ?*anyopaque, bytes: u32) i32 {
        const k = of(ctx);
        k.acquired.append(gpa, bytes) catch @panic("test heap");
        if (k.refuse_acquire) |code| {
            k.refuse_acquire = null;
            return code;
        }
        const mem = gpa.alloc(u8, bytes) catch @panic("test heap");
        @memset(mem, 0);
        k.bufs.append(gpa, .{ .id = @intCast(k.bufs.items.len + 1), .bytes = mem }) catch @panic("test heap");
        return @intCast(k.bufs.items.len);
    }

    fn release(ctx: ?*anyopaque, buffer_id: i32) void {
        const k = of(ctx);
        k.bufs.items[@intCast(buffer_id - 1)].released = true;
        for (k.borrows.items) |*b| {
            if (b.buffer == buffer_id) b.active = false;
        }
    }

    fn lend(ctx: ?*anyopaque, endpoint: i32, buffer_id: i32) i32 {
        const k = of(ctx);
        k.lend_calls += 1;
        if (k.refuse_lend) |code| {
            k.refuse_lend = null;
            return code;
        }
        if (k.activeLends(endpoint, buffer_id) != 0) {
            k.already_borrowed += 1;
            return ALREADY_BORROWED;
        }
        // Borrow ids are never reissued.
        const id: i32 = @intCast(k.borrows.items.len + 1);
        k.borrows.append(gpa, .{ .id = id, .endpoint = endpoint, .buffer = buffer_id }) catch @panic("test heap");
        return id;
    }

    fn unlend(ctx: ?*anyopaque, borrow_id: i32) i32 {
        const k = of(ctx);
        for (k.borrows.items) |*b| {
            if (b.id == borrow_id and b.active) {
                b.active = false;
                return 0;
            }
        }
        k.inactive_unborrows += 1;
        return INACTIVE_BORROW;
    }

    /// The process owning `endpoint` ends: the kernel revokes every borrow
    /// it holds (doc 12, "Deterministic teardown").
    fn exitProcess(k: *Kernel, endpoint: i32) void {
        for (k.borrows.items) |*b| {
            if (b.endpoint == endpoint) b.active = false;
        }
    }

    fn activeLends(k: *const Kernel, endpoint: i32, buffer_id: i32) usize {
        var n: usize = 0;
        for (k.borrows.items) |b| {
            if (b.active and b.endpoint == endpoint and b.buffer == buffer_id) n += 1;
        }
        return n;
    }

    fn activeLendsTo(k: *const Kernel, endpoint: i32) usize {
        var n: usize = 0;
        for (k.borrows.items) |b| {
            if (b.active and b.endpoint == endpoint) n += 1;
        }
        return n;
    }
};

/// A table over a model kernel. Set up in place (`setUp`): the table holds a
/// pointer to the kernel.
const Env = struct {
    kernel: Kernel = .{},
    table: inf.Table = undefined,

    fn setUp(env: *Env) void {
        env.* = .{};
        env.table = inf.Table.init(gpa, .{
            .ctx = &env.kernel,
            .acquire = Kernel.acquire,
            .release = Kernel.release,
            .lend = Kernel.lend,
            .unlend = Kernel.unlend,
        }, DESC, CHUNK);
    }

    fn deinit(env: *Env) void {
        env.table.deinit();
        env.kernel.deinit();
    }

    fn claim(env: *Env) !*inf.Inflight {
        return env.table.claim();
    }

    /// The bytes a disk reads for `e`'s descriptor.
    fn slot(env: *Env, e: *const inf.Inflight) []u8 {
        const buf = env.kernel.bufs.items[@intCast(e.req_buffer - 1)].bytes;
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

/// Claim `out.len` entries and mark each live.
fn claimLive(env: *Env, out: []*inf.Inflight) !void {
    for (out, 0..) |*slot, i| {
        const e = try env.claim();
        e.down_request_id = @intCast(i + 1);
        e.in_use = true;
        slot.* = e;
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
    var env: Env = undefined;
    env.setUp();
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
    var env: Env = undefined;
    env.setUp();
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
    var env: Env = undefined;
    env.setUp();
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
    var env: Env = undefined;
    env.setUp();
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
/// grows many times over.
const MANY: usize = 64;

// Regression: #1276 -- the table held a fixed 8 entries across every disk and
// partition, so the 9th concurrent transfer was refused BLOCK_DEV_NOT_READY.
// Each filesystem driver keeps one block transfer in flight per mount, and
// every partition-backed mount shares this one table, as do raw clients such
// as the volume manager and blkinfo; a busy system's transfers were refused
// and each refusal reached its fs driver as a failed transfer.
test "the table grows past any fixed count, each live transfer in a disjoint slot" {
    var env: Env = undefined;
    env.setUp();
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
    try std.testing.expect(env.kernel.bufs.items.len > 1);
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
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [MANY]*inf.Inflight = undefined;
    try claimLive(&env, &live);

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
    var env: Env = undefined;
    env.setUp();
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

// Regression: #1276 -- each growth asked for one transfer buffer twice the
// size of the last, and a transfer buffer is one contiguous allocation (doc
// 12), so past some size the table stopped growing from fragmentation while
// memory was still free. Every chunk is one page however large the table is.
test "every growth asks for one page, never a larger buffer" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [MANY]*inf.Inflight = undefined;
    try claimLive(&env, &live);

    try std.testing.expectEqual(MANY / PER_CHUNK, env.kernel.acquired.items.len);
    for (env.kernel.acquired.items) |bytes| try std.testing.expectEqual(CHUNK, bytes);
    try std.testing.expectEqual(MANY, env.table.capacity);
    for (live) |e| try std.testing.expect(e.req_offset + DESC <= CHUNK);
}

// Regression: #1276 -- memory is the table's only bound, so running out of it
// is the only refusal; a refused growth leaves the table as it was, holding no
// buffer it cannot use, and answers the kernel's own code.
test "a refused growth leaves the table unchanged and answers why" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [PER_CHUNK]*inf.Inflight = undefined;
    try claimLive(&env, &live);
    const before = env.table.capacity;

    env.kernel.refuse_acquire = REFUSED;
    try std.testing.expectError(error.Refused, env.claim());
    try std.testing.expectEqual(REFUSED, env.table.refusal);
    try std.testing.expectEqual(before, env.table.capacity);

    // The heap refuses: no buffer is acquired for entries that do not exist.
    var failing = std.testing.FailingAllocator.init(gpa, .{ .fail_index = 1 });
    env.table.allocator = failing.allocator();
    const asked = env.kernel.acquired.items.len;
    try std.testing.expectError(error.OutOfMemory, env.claim());
    try std.testing.expectEqual(asked, env.kernel.acquired.items.len);
    try std.testing.expectEqual(before, env.table.capacity);
    env.table.allocator = gpa;

    // With memory back it grows.
    const next = try env.claim();
    try std.testing.expect(env.table.capacity > before);
    for (live) |e| try std.testing.expect(!overlaps(slotOf(next), slotOf(e)));
}

// --- lends -------------------------------------------------------------------

test "a chunk is lent once per endpoint" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const a = try env.claim();
    a.in_use = true;
    const b = try env.claim();
    b.in_use = true;
    try std.testing.expectEqual(a.req_buffer, b.req_buffer);

    try env.table.lendTo(a, 30);
    try env.table.lendTo(b, 30);
    try env.table.lendTo(a, 30);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.lend_calls);
    try env.table.lendTo(b, 31);
    try std.testing.expectEqual(@as(usize, 2), env.kernel.lend_calls);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLends(30, a.req_buffer));
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLends(31, a.req_buffer));
    try std.testing.expectEqual(@as(usize, 0), env.kernel.already_borrowed);
}

// Regression: #1276 -- a chunk's buffer was lent to every known backend when
// the chunk was made, and a refused lend was logged and the chunk kept. The
// backend was known, so it was never lent the chunk again, and every transfer
// later staged there failed NOT_LENT at the disk -- only under load, once
// that chunk was in use.
test "a refused lend fails only that transfer, and the next one to the endpoint lends again" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const a = try env.claim();
    a.in_use = true;
    const b = try env.claim();
    b.in_use = true;

    env.kernel.refuse_lend = REFUSED;
    try std.testing.expectError(error.Refused, env.table.lendTo(a, 30));
    try std.testing.expectEqual(REFUSED, env.table.refusal);
    try std.testing.expect(!a.chunk.?.lentTo(30));
    try std.testing.expectEqual(@as(usize, 0), env.kernel.activeLends(30, a.req_buffer));

    // Another endpoint is not affected.
    try env.table.lendTo(b, 31);

    // The next transfer to the same endpoint lends, and the lend takes.
    try env.table.lendTo(b, 30);
    try std.testing.expect(b.chunk.?.lentTo(30));
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLends(30, b.req_buffer));
}

// Regression: #1276 -- a backend forgotten while its process lived (its disk's
// instance REMOVEd without the process ending) kept its borrow of every chunk,
// and the ADD that followed lent them again: refused ALREADY_BORROWED, and the
// refusal ignored.
test "forgetting a live endpoint unborrows its lends, and lending to it again is a first lend" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [PER_CHUNK + 1]*inf.Inflight = undefined;
    try claimLive(&env, &live);
    const first = live[0];
    const second = live[PER_CHUNK];
    try std.testing.expect(first.req_buffer != second.req_buffer);
    try env.table.lendTo(first, 30);
    try env.table.lendTo(second, 30);
    try env.table.lendTo(first, 31);
    try std.testing.expectEqual(@as(usize, 2), env.kernel.activeLendsTo(30));

    env.table.forgetEndpoint(30);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.activeLendsTo(30));
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLendsTo(31));
    try std.testing.expect(!first.chunk.?.lentTo(30));
    try std.testing.expect(first.chunk.?.lentTo(31));

    try env.table.lendTo(first, 30);
    try env.table.lendTo(second, 30);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.already_borrowed);
    try std.testing.expectEqual(@as(usize, 2), env.kernel.activeLendsTo(30));
}

test "forgetting an ended endpoint drops the lends the kernel revoked" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const a = try env.claim();
    a.in_use = true;
    try env.table.lendTo(a, 30);

    env.kernel.exitProcess(30);
    env.table.forgetEndpoint(30);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.inactive_unborrows);
    try std.testing.expect(!a.chunk.?.lentTo(30));

    // A successor on a new endpoint is lent the chunk afresh.
    try env.table.lendTo(a, 40);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLendsTo(40));
}

// --- the client pays -----------------------------------------------------------
//
// A client's outstanding transfers are bounded by what it owns: a READ or WRITE
// holds the byte range of the client's buffer it names until it is answered,
// and a second one of the same client naming an overlapping range is refused
// BUSY. A FLUSH of a client that has one outstanding for the same disk joins
// it. Without that, a client sending READs in a loop while its disk's driver
// restarts grew the table until memory ran out, and every other client --
// /boot's filesystem among them -- was then refused NO_MEMORY.

/// Opaque request types: the table compares them, never decodes them.
const READ: i32 = 1;
const FLUSH: i32 = 3;

fn transfer(ctx: i32, ep: i32, id: i32, buffer: i32, offset: u64, bytes: u64) inf.Request {
    return .{
        .client = ep,
        .client_request_id = id,
        .client_ctx = ctx,
        .disk = 0,
        .req_type = READ,
        .dst_buffer = buffer,
        .dst_offset = offset,
        .dst_bytes = bytes,
    };
}

fn flush(ctx: i32, ep: i32, id: i32, disk: usize) inf.Request {
    return .{
        .client = ep,
        .client_request_id = id,
        .client_ctx = ctx,
        .disk = disk,
        .req_type = FLUSH,
        .flush = true,
    };
}

/// Admit `r` as a new entry and mark it live, as the driver does once it is
/// forwarded or held.
fn admitLive(env: *Env, r: inf.Request) !*inf.Inflight {
    const e = switch (try env.table.admit(r)) {
        .entry => |e| e,
        .joined => return error.Joined,
    };
    e.in_use = true;
    return e;
}

fn liveCount(env: *Env) usize {
    var n: usize = 0;
    var it = env.table.iterator();
    while (it.next()) |e| {
        if (e.in_use) n += 1;
    }
    return n;
}

// Regression: #1276 -- one client could grow the table without limit while a
// disk was held, and its neighbours were refused once memory ran out.
test "an overlapping destination of the same client is refused until the first is answered" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitLive(&env, transfer(7, 70, 1, 5, 0, 4096));
    try std.testing.expectError(error.Busy, env.table.admit(transfer(7, 70, 2, 5, 2048, 4096)));
    try std.testing.expectError(error.Busy, env.table.admit(transfer(7, 71, 3, 5, 0, 512)));
    try std.testing.expectEqual(@as(usize, 1), liveCount(&env));

    env.table.release(first);
    const second = try admitLive(&env, transfer(7, 70, 2, 5, 2048, 4096));
    try std.testing.expectEqual(@as(i32, 2), second.client_request_id);
}

test "disjoint ranges of one buffer are both admitted" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    _ = try admitLive(&env, transfer(7, 70, 1, 5, 0, 4096));
    _ = try admitLive(&env, transfer(7, 70, 2, 5, 4096, 4096));
    _ = try admitLive(&env, transfer(7, 70, 3, 6, 0, 4096));
    try std.testing.expectEqual(@as(usize, 3), liveCount(&env));
}

test "the same range from two clients is admitted for each" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    _ = try admitLive(&env, transfer(7, 70, 1, 5, 0, 4096));
    _ = try admitLive(&env, transfer(8, 80, 1, 5, 0, 4096));
    try std.testing.expectEqual(@as(usize, 2), liveCount(&env));
}

// Regression: #1276 -- holding is exactly when a looping client grew the table:
// a held transfer keeps its range, so it bounds the client as a live one does.
test "a held transfer still holds its range" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitLive(&env, transfer(7, 70, 1, 5, 0, 4096));
    inf.Table.hold(first);
    try std.testing.expectError(error.Busy, env.table.admit(transfer(7, 70, 2, 5, 0, 4096)));
    try std.testing.expectEqual(@as(usize, 1), liveCount(&env));
}

// Regression: #1276 -- a FLUSH names no range, so it would bound nothing; a
// second one of the same client for the same disk joins the first instead of
// taking an entry, and both are answered by its one completion.
test "a second FLUSH joins the first, and both are answered once" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitLive(&env, flush(7, 70, 1, 2));
    switch (try env.table.admit(flush(7, 71, 2, 2))) {
        .joined => |e| try std.testing.expect(e == first),
        .entry => return error.NotJoined,
    }
    try std.testing.expectEqual(@as(usize, 1), liveCount(&env));

    // The same endpoint already waits on it: refused, not joined twice.
    try std.testing.expectError(error.Busy, env.table.admit(flush(7, 71, 3, 2)));
    try std.testing.expectError(error.Busy, env.table.admit(flush(7, 70, 4, 2)));
    // Another disk, or another client, gets its own.
    _ = try admitLive(&env, flush(7, 70, 5, 3));
    _ = try admitLive(&env, flush(8, 80, 1, 2));
    try std.testing.expectEqual(@as(usize, 3), liveCount(&env));

    // Its completion answers each waiter exactly once.
    var answered: [2]struct { ep: i32, id: i32 } = undefined;
    var n: usize = 0;
    var it = first.recipients();
    while (it.next()) |r| : (n += 1) {
        if (n >= answered.len) return error.AnsweredTwice;
        answered[n] = .{ .ep = r.endpoint, .id = r.request_id };
    }
    try std.testing.expectEqual(@as(usize, 2), n);
    try std.testing.expectEqual(@as(i32, 70), answered[0].ep);
    try std.testing.expectEqual(@as(i32, 1), answered[0].id);
    try std.testing.expectEqual(@as(i32, 71), answered[1].ep);
    try std.testing.expectEqual(@as(i32, 2), answered[1].id);

    // Released, it is gone with its joiners: the next FLUSH starts afresh.
    env.table.release(first);
    const next = try admitLive(&env, flush(7, 71, 6, 2));
    var again = next.recipients();
    var m: usize = 0;
    while (again.next()) |_| m += 1;
    try std.testing.expectEqual(@as(usize, 1), m);
}

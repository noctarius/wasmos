//! Unit tests for the partition manager's in-flight transfer table
//! (src/drivers/block/partition/inflight.zig).
//!
//! The partition manager forwards a client's transfer to the disk beneath the
//! partition by staging a rewritten request descriptor in a buffer it owns and
//! lends to the disk. The disk reads that descriptor when it reaches the
//! message, which may be after the partition manager has forwarded more
//! transfers. These cases run the table against a model of the kernel's
//! transfer-buffer registry and endpoint ownership, stage descriptors into its
//! buffers, and read one back the way the disk would.
const std = @import("std");
const inf = @import("inflight");

const gpa = std.testing.allocator;

/// Stands in for sizeof(wasmos_block_request_t); the table depends only on it
/// being the stride.
const DESC: u32 = 48;
/// Stands in for one transfer-buffer page. Four slots and a tail too short
/// for a fifth, so chunks fill often and a partial slot is never carved.
const CHUNK: u32 = DESC * 4 + DESC / 2;
const PER_CHUNK: usize = 4;

/// Codes the model kernel answers with. The table passes them through
/// untouched, so their values only have to be negative and distinct.
const ALREADY_BORROWED: i32 = -100;
const INACTIVE_BORROW: i32 = -101;
const REFUSED: i32 = -102;
const NOENT: i32 = -103;
const FULL: i32 = -104;
const DMA_MAPPED: i32 = -105;

/// The kernel's transfer-buffer registry and endpoint ownership, as far as the
/// table can observe them: buffers acquired and released (a release revokes
/// every borrow of the buffer), borrows lent, unborrowed and revoked, with one
/// active borrow per object per borrowing CONTEXT (doc 12), an unborrow the
/// kernel refuses leaving its borrow active, and a context's end revoking its
/// borrows and releasing its endpoints. Peer awaits are answered, not
/// recorded: a context's end is delivered by the case calling `releaseClient`.
const Kernel = struct {
    const Buf = struct { id: i32, bytes: []u8, released: bool = false };
    const Borrow = struct { id: i32, ctx: i32, buffer: i32, active: bool = true };
    const Endpoint = struct { ep: i32, ctx: i32 };

    bufs: std.ArrayList(Buf) = .empty,
    borrows: std.ArrayList(Borrow) = .empty,
    endpoints: std.ArrayList(Endpoint) = .empty,
    /// Sizes asked of `acquire`, in order.
    acquired: std.ArrayList(u32) = .empty,
    lend_calls: usize = 0,
    unlend_calls: usize = 0,
    already_borrowed: usize = 0,
    inactive_unborrows: usize = 0,
    /// The code the next `acquire` / `lend` / `unlend` is refused with, once.
    refuse_acquire: ?i32 = null,
    refuse_lend: ?i32 = null,
    refuse_unlend: ?i32 = null,
    /// The code every peer await is answered with while set.
    refuse_await: ?i32 = null,
    await_calls: usize = 0,

    fn deinit(k: *Kernel) void {
        for (k.bufs.items) |b| gpa.free(b.bytes);
        k.bufs.deinit(gpa);
        k.borrows.deinit(gpa);
        k.endpoints.deinit(gpa);
        k.acquired.deinit(gpa);
    }

    fn of(ctx: ?*anyopaque) *Kernel {
        return @ptrCast(@alignCast(ctx.?));
    }

    /// `ep` is an endpoint of the context `ctx`.
    fn own(k: *Kernel, ep: i32, ctx: i32) void {
        k.endpoints.append(gpa, .{ .ep = ep, .ctx = ctx }) catch @panic("test heap");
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

    fn owner(ctx: ?*anyopaque, endpoint: i32) i32 {
        const k = of(ctx);
        for (k.endpoints.items) |e| {
            if (e.ep == endpoint) return e.ctx;
        }
        return NOENT;
    }

    fn lend(ctx: ?*anyopaque, endpoint: i32, buffer_id: i32) i32 {
        const k = of(ctx);
        k.lend_calls += 1;
        if (k.refuse_lend) |code| {
            k.refuse_lend = null;
            return code;
        }
        const grantee = owner(ctx, endpoint);
        if (grantee <= 0) return grantee;
        if (k.activeLends(grantee, buffer_id) != 0) {
            k.already_borrowed += 1;
            return ALREADY_BORROWED;
        }
        const id: i32 = @intCast(k.borrows.items.len + 1);
        k.borrows.append(gpa, .{ .id = id, .ctx = grantee, .buffer = buffer_id }) catch @panic("test heap");
        return id;
    }

    fn unlend(ctx: ?*anyopaque, borrow_id: i32) i32 {
        const k = of(ctx);
        k.unlend_calls += 1;
        if (k.refuse_unlend) |code| {
            k.refuse_unlend = null;
            return code;
        }
        for (k.borrows.items) |*b| {
            if (b.id == borrow_id and b.active) {
                b.active = false;
                return 0;
            }
        }
        k.inactive_unborrows += 1;
        return INACTIVE_BORROW;
    }

    fn awaitEnd(ctx: ?*anyopaque, endpoint: i32) i32 {
        const k = of(ctx);
        _ = endpoint;
        k.await_calls += 1;
        return k.refuse_await orelse 0;
    }

    /// The context `ctx` ends: its endpoints are released, then its borrows
    /// revoked, in the kernel's order (process.c).
    fn exitContext(k: *Kernel, ctx: i32) void {
        var i: usize = 0;
        while (i < k.endpoints.items.len) {
            if (k.endpoints.items[i].ctx == ctx) {
                _ = k.endpoints.swapRemove(i);
            } else i += 1;
        }
        for (k.borrows.items) |*b| {
            if (b.ctx == ctx) b.active = false;
        }
    }

    fn activeLends(k: *const Kernel, ctx: i32, buffer_id: i32) usize {
        var n: usize = 0;
        for (k.borrows.items) |b| {
            if (b.active and b.ctx == ctx and b.buffer == buffer_id) n += 1;
        }
        return n;
    }

    fn activeLendsTo(k: *const Kernel, ctx: i32) usize {
        var n: usize = 0;
        for (k.borrows.items) |b| {
            if (b.active and b.ctx == ctx) n += 1;
        }
        return n;
    }

    fn buffersHeld(k: *const Kernel) usize {
        var n: usize = 0;
        for (k.bufs.items) |b| {
            if (!b.released) n += 1;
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
            .owner = Kernel.owner,
            .await_end = Kernel.awaitEnd,
            .noent = NOENT,
        }, DESC, CHUNK);
    }

    fn deinit(env: *Env) void {
        env.table.deinit();
        env.kernel.deinit();
    }

    /// A claimed entry, activated: in use until released.
    fn claim(env: *Env) !*inf.Inflight {
        const e = try env.table.claim();
        env.table.activate(e);
        return e;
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

/// An entry's descriptor slot: the buffer it is staged in and its offset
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

/// Claim `out.len` entries, in use, each on the wire under its index + 1.
fn claimLive(env: *Env, out: []*inf.Inflight) !void {
    for (out, 0..) |*slot, i| {
        const e = try env.claim();
        env.table.sent(e, @intCast(i + 1), -1, 30);
        slot.* = e;
    }
}

fn liveCount(env: *Env) usize {
    var n: usize = 0;
    var it = env.table.iterator();
    while (it.next()) |e| {
        if (e.in_use) n += 1;
    }
    return n;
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
    const b = try env.claim();
    try std.testing.expect(a != b);
    env.stage(b, 0xBB);

    // The disk now reaches the FIRST message and reads its descriptor.
    try std.testing.expect(allEqual(env.slot(a), 0xAA));
    try std.testing.expect(allEqual(env.slot(b), 0xBB));
}

test "an answered transfer's entry is reused with the same slot" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [8]*inf.Inflight = undefined;
    try claimLive(&env, &live);

    const answered = env.table.findByDownId(4) orelse return error.NotFound;
    try std.testing.expect(answered == live[3]);
    const where = slotOf(answered);
    env.table.release(answered);

    const next = try env.claim();
    try std.testing.expect(next == answered);
    try std.testing.expectEqual(where, slotOf(next));
    try std.testing.expect(env.table.findByDownId(4) == null);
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
    env.table.sent(e, 41, 9, 30);
    e.disk = 1;
    const where = slotOf(e);

    try std.testing.expect(!env.table.anyHeld());
    env.table.hold(e);
    try std.testing.expect(env.table.anyHeld());
    try std.testing.expect(env.table.findByDownId(41) == null);
    try std.testing.expect(env.table.findByDownId(0) == null);
    try std.testing.expectEqual(@as(i32, -1), e.down_borrow_id);
    try std.testing.expectEqual(where, slotOf(e));
    try std.testing.expect(allEqual(env.slot(e), 0xCC));

    try std.testing.expect(env.table.nextHeld(0) == null);
    try std.testing.expect(env.table.nextHeld(1) == e);

    // Resent: on the wire again under a new id, and found by it.
    env.table.sent(e, 42, -1, 31);
    try std.testing.expect(env.table.findByDownId(42) == e);
    try std.testing.expect(env.table.nextHeld(1) == null);
    try std.testing.expect(!env.table.anyHeld());
}

test "held transfers are found per disk until each is resent or freed" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [3]*inf.Inflight = undefined;
    try claimLive(&env, &live);
    for (live, 0..) |e, i| e.disk = if (i == 1) 2 else 3;
    for (live) |e| env.table.hold(e);

    var resent: usize = 0;
    while (env.table.nextHeld(3)) |e| {
        env.table.sent(e, @intCast(100 + resent), -1, 31);
        resent += 1;
    }
    try std.testing.expectEqual(@as(usize, 2), resent);
    try std.testing.expect(env.table.nextHeld(2) == live[1]);
    env.table.release(live[1]);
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
        env.table.sent(e, @intCast(i + 1), -1, 30);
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

// A slot is the bytes a disk reads when it reaches the message, so it passes
// to another transfer only once its own is answered.
test "a slot passes to another transfer only after its entry is released" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [MANY]*inf.Inflight = undefined;
    try claimLive(&env, &live);

    // Everything in use: the next transfer gets a slot no live one holds.
    const extra = try env.claim();
    for (live) |e| {
        try std.testing.expect(extra != e);
        try std.testing.expect(!overlaps(slotOf(extra), slotOf(e)));
    }

    // One answered: its slot is the one handed out next.
    const answered = live[MANY / 2];
    const freed = slotOf(answered);
    env.table.release(answered);
    const next = try env.claim();
    try std.testing.expect(next == answered);
    try std.testing.expectEqual(freed, slotOf(next));
}

// A held transfer's descriptor is resent to the disk's next driver from where
// it is staged, so growing the table for new transfers neither moves a held
// entry's slot nor hands it to anyone else.
test "held transfers keep their slots while the table grows" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var held: [MANY / 4]*inf.Inflight = undefined;
    var held_slots: [MANY / 4]Slot = undefined;
    for (&held, &held_slots) |*slot, *where| {
        const e = try env.claim();
        env.stage(e, 0xEE);
        e.disk = 1;
        env.table.hold(e);
        slot.* = e;
        where.* = slotOf(e);
    }

    var live: [MANY]*inf.Inflight = undefined;
    for (&live, 0..) |*slot, i| {
        const e = try env.claim();
        env.stage(e, 0x11);
        env.table.sent(e, @intCast(1000 + i), -1, 30);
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
        env.table.sent(e, @intCast(5000 + resent), -1, 31);
        resent += 1;
    }
    try std.testing.expectEqual(held.len, resent);
}

// A transfer buffer is one contiguous allocation (doc 12), so a chunk is one
// page however large the table is: growth never needs a larger contiguous
// buffer than the last.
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

// Memory is the table's only bound, so running out of it is the only refusal;
// a refused growth leaves the table as it was, holding no buffer it cannot
// use, and answers the kernel's own code.
test "a refused growth leaves the table unchanged and answers why" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [PER_CHUNK]*inf.Inflight = undefined;
    try claimLive(&env, &live);
    const before = env.table.capacity;

    env.kernel.refuse_acquire = REFUSED;
    try std.testing.expectError(error.Refused, env.table.claim());
    try std.testing.expectEqual(REFUSED, env.table.refusal);
    try std.testing.expectEqual(before, env.table.capacity);

    // The heap refuses: no buffer is acquired for entries that do not exist.
    var failing = std.testing.FailingAllocator.init(gpa, .{ .fail_index = 1 });
    env.table.allocator = failing.allocator();
    const asked = env.kernel.acquired.items.len;
    try std.testing.expectError(error.OutOfMemory, env.table.claim());
    try std.testing.expectEqual(asked, env.kernel.acquired.items.len);
    try std.testing.expectEqual(before, env.table.capacity);
    env.table.allocator = gpa;

    // With memory back it grows.
    const next = try env.claim();
    try std.testing.expect(env.table.capacity > before);
    for (live) |e| try std.testing.expect(!overlaps(slotOf(next), slotOf(e)));
}

// --- shrinking ---------------------------------------------------------------

// The table follows the transfers outstanding now: once a burst is answered
// its chunks are freed down to one spare, their buffers released, and slots
// handed out afterwards are disjoint as before.
// Regression: #1292 -- the table never shrank, and every message walked its
// whole capacity after a burst.
test "after a burst is answered the chunks shrink to one spare" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    env.kernel.own(30, 3);
    var live: [MANY]*inf.Inflight = undefined;
    try claimLive(&env, &live);
    // The second chunk is lent; the first to empty stays as the spare.
    try env.table.lendTo(live[PER_CHUNK], 30);
    try std.testing.expectEqual(MANY / PER_CHUNK, env.table.chunks);

    // Keep one transfer, in the last chunk; answer the rest.
    for (live[0 .. MANY - 1]) |e| env.table.release(e);
    try std.testing.expectEqual(@as(usize, 2), env.table.chunks);
    try std.testing.expectEqual(@as(usize, 2), env.kernel.buffersHeld());
    // The second chunk's buffer was released, which revoked its lend.
    try std.testing.expectEqual(@as(usize, 0), env.kernel.activeLendsTo(3));
    try std.testing.expect(env.table.findByDownId(MANY) == live[MANY - 1]);

    env.table.release(live[MANY - 1]);
    try std.testing.expectEqual(@as(usize, 1), env.table.chunks);
    try std.testing.expectEqual(PER_CHUNK, env.table.capacity);

    var again: [MANY]*inf.Inflight = undefined;
    for (&again, 0..) |*slot, i| {
        const e = try env.claim();
        env.stage(e, @intCast(i + 1));
        slot.* = e;
    }
    try expectDisjoint(&again);
    for (again, 0..) |e, i| try std.testing.expect(allEqual(env.slot(e), @intCast(i + 1)));
}

test "a chunk with a held or queued entry is kept" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    var live: [PER_CHUNK * 3]*inf.Inflight = undefined;
    try claimLive(&env, &live);
    env.table.hold(live[0]);
    env.table.queue(live[PER_CHUNK]);
    for (live) |e| {
        if (e != live[0] and e != live[PER_CHUNK]) env.table.release(e);
    }
    // Two chunks keep an entry each; the third is the spare.
    try std.testing.expectEqual(@as(usize, 3), env.table.chunks);
    try std.testing.expect(env.table.nextHeld(0) == live[0]);
    try std.testing.expect(env.table.anyHeld());
    env.table.release(live[0]);
    try std.testing.expect(!env.table.anyHeld());
    try std.testing.expectEqual(@as(usize, 2), env.table.chunks);
}

// --- lends -------------------------------------------------------------------

// The kernel allows one borrow of an object per borrowing context, so a chunk
// is lent once per backend however many of its endpoints a transfer is sent
// to; a second lend would be refused ALREADY_BORROWED.
// Regression: #1292 -- lends were recorded per endpoint, so a second endpoint
// of one backend process was lent again and refused ALREADY_BORROWED.
test "a chunk is lent once per backend context, across its endpoints" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();
    env.kernel.own(30, 3);
    env.kernel.own(31, 3);
    env.kernel.own(40, 4);

    const a = try env.claim();
    const b = try env.claim();
    try std.testing.expectEqual(a.req_buffer, b.req_buffer);

    try env.table.lendTo(a, 30);
    try env.table.lendTo(b, 30);
    try env.table.lendTo(a, 31);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.lend_calls);
    try env.table.lendTo(b, 40);
    try std.testing.expectEqual(@as(usize, 2), env.kernel.lend_calls);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLends(3, a.req_buffer));
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLends(4, a.req_buffer));
    try std.testing.expectEqual(@as(usize, 0), env.kernel.already_borrowed);
}

test "a refused lend fails only that transfer, and the next one to the backend lends again" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();
    env.kernel.own(30, 3);
    env.kernel.own(40, 4);

    const a = try env.claim();
    const b = try env.claim();

    env.kernel.refuse_lend = REFUSED;
    try std.testing.expectError(error.Refused, env.table.lendTo(a, 30));
    try std.testing.expectEqual(REFUSED, env.table.refusal);
    try std.testing.expect(!a.chunk.?.lentTo(3));
    try std.testing.expectEqual(@as(usize, 0), env.kernel.activeLends(3, a.req_buffer));

    // Another backend is not affected.
    try env.table.lendTo(b, 40);

    // The next transfer to the same backend lends, and the lend takes.
    try env.table.lendTo(b, 30);
    try std.testing.expect(b.chunk.?.lentTo(3));
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLends(3, b.req_buffer));
}

test "a lend to an endpoint with no owner is refused with the kernel's code" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const a = try env.claim();
    try std.testing.expectError(error.Refused, env.table.lendTo(a, 99));
    try std.testing.expectEqual(NOENT, env.table.refusal);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.lend_calls);
}

// A backend forgotten while its process lives (its disk's instance REMOVEd
// without the process ending) still holds its borrow of every chunk; the
// forget unborrows them, so the ADD that follows lends afresh.
test "forgetting a live endpoint unborrows its lends, and lending to it again is a first lend" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();
    env.kernel.own(30, 3);
    env.kernel.own(40, 4);

    var live: [PER_CHUNK + 1]*inf.Inflight = undefined;
    try claimLive(&env, &live);
    const first = live[0];
    const second = live[PER_CHUNK];
    try std.testing.expect(first.req_buffer != second.req_buffer);
    try env.table.lendTo(first, 30);
    try env.table.lendTo(second, 30);
    try env.table.lendTo(first, 40);
    try std.testing.expectEqual(@as(usize, 2), env.kernel.activeLendsTo(3));

    env.table.forgetEndpoint(30, null);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.activeLendsTo(3));
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLendsTo(4));
    try std.testing.expect(!first.chunk.?.lentTo(3));
    try std.testing.expect(first.chunk.?.lentTo(4));

    try env.table.lendTo(first, 30);
    try env.table.lendTo(second, 30);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.already_borrowed);
    try std.testing.expectEqual(@as(usize, 2), env.kernel.activeLendsTo(3));
}

// Regression: #1292 -- forgetting one endpoint of a backend unborrowed the lend
// its context shares with its other endpoints, so transfers on the wire to a
// disk the same process still served were read from a buffer no longer lent.
test "a lend shared by two endpoints of one backend outlives the first one forgotten" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();
    env.kernel.own(30, 3);
    env.kernel.own(31, 3);

    const a = try env.claim();
    try env.table.lendTo(a, 30);
    try env.table.lendTo(a, 31);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.lend_calls);

    // The driver stops serving 30 and still serves 31 of the same process.
    env.table.forgetEndpoint(30, 31);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLends(3, a.req_buffer));
    try std.testing.expect(a.chunk.?.lentTo(3));
    try env.table.lendTo(a, 31);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.lend_calls);

    // The last endpoint of that process forgotten: the lend is unborrowed.
    env.table.forgetEndpoint(31, null);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.activeLends(3, a.req_buffer));
    try std.testing.expect(!a.chunk.?.lentTo(3));
}

// A backend that ended had its borrows revoked by the kernel; its lends are
// dropped without an unborrow, which would name a borrow id that is no longer
// this process's grant.
// Regression: #1292 -- every forgotten lend was unborrowed on the stated
// ground that a borrow id is never reissued, which the kernel does not keep.
test "forgetting an ended endpoint drops its lends without an unborrow" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();
    env.kernel.own(30, 3);
    env.kernel.own(40, 4);

    const a = try env.claim();
    try env.table.lendTo(a, 30);

    env.kernel.exitContext(3);
    env.table.forgetEndpoint(30, null);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.unlend_calls);
    try std.testing.expect(!a.chunk.?.lentTo(3));

    // A successor, another context, is lent the chunk afresh.
    try env.table.lendTo(a, 40);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLendsTo(4));
}

// --- the client pays -----------------------------------------------------------

/// Opaque request types: the table compares them, never decodes them.
const READ: i32 = 1;
const FLUSH: i32 = 3;

fn transfer(ctx: i32, ep: i32, id: i32, buffer: i32) inf.Request {
    return .{
        .client = ep,
        .client_request_id = id,
        .client_ctx = ctx,
        .disk = 0,
        .req_type = READ,
        .dst_buffer = buffer,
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

var g_down_id: i32 = 1;

/// Admit `r`, which must take an entry to send, and put it on the wire.
fn admitSent(env: *Env, r: inf.Request) !*inf.Inflight {
    const e = switch (try env.table.admit(r)) {
        .send => |e| e,
        .queue => return error.Queued,
        .joined => return error.Joined,
    };
    env.table.activate(e);
    g_down_id += 1;
    env.table.sent(e, g_down_id, -1, 30);
    return e;
}

/// Answers collected by `Table.finish`, as many as it gives.
const Answers = struct {
    list: std.ArrayList(inf.Recipient) = .empty,

    fn deinit(self: *Answers) void {
        self.list.deinit(gpa);
    }

    fn record(self: *Answers, r: inf.Recipient) void {
        self.list.append(gpa, r) catch @panic("test heap");
    }

    fn len(self: *const Answers) usize {
        return self.list.items.len;
    }

    fn count(self: *const Answers, ep: i32, id: i32) usize {
        var k: usize = 0;
        for (self.list.items) |r| {
            if (r.endpoint == ep and r.request_id == id) k += 1;
        }
        return k;
    }
};

// The manager reborrows a client's buffer per transfer and forwards one
// transfer per buffer: the table refuses a second READ or WRITE on a buffer
// while one is outstanding, so a client's transfers are bounded by the buffers
// it owns.
// Regression: #1292 -- only an overlapping client-written byte range was
// refused, so one client with one buffer could hold transfers without bound and
// starve every other client with BLOCK_DEV_NO_MEMORY.
test "a second transfer on a buffer is refused until the first is answered" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, transfer(7, 70, 1, 5));
    try std.testing.expectError(error.Busy, env.table.admit(transfer(7, 70, 2, 5)));
    try std.testing.expectError(error.Busy, env.table.admit(transfer(7, 71, 3, 5)));
    try std.testing.expectEqual(@as(usize, 1), liveCount(&env));

    env.table.release(first);
    const second = try admitSent(&env, transfer(7, 70, 2, 5));
    try std.testing.expectEqual(@as(i32, 2), second.client_request_id);
}

test "transfers on different buffers of one client are each admitted" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    _ = try admitSent(&env, transfer(7, 70, 1, 5));
    _ = try admitSent(&env, transfer(7, 70, 2, 6));
    try std.testing.expectEqual(@as(usize, 2), liveCount(&env));
}

test "one buffer named by two clients is admitted for each" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    _ = try admitSent(&env, transfer(7, 70, 1, 5));
    _ = try admitSent(&env, transfer(8, 80, 1, 5));
    try std.testing.expectEqual(@as(usize, 2), liveCount(&env));
}

// Holding is when a looping client could otherwise grow the table: a held
// transfer keeps its buffer, so it bounds the client as one on the wire does.
// Regression: #1292 -- see the case above; a held disk is where a looping
// client grew the table.
test "a held transfer still holds its buffer" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, transfer(7, 70, 1, 5));
    env.table.hold(first);
    try std.testing.expectError(error.Busy, env.table.admit(transfer(7, 70, 2, 5)));
    try std.testing.expectEqual(@as(usize, 1), liveCount(&env));
}

// --- FLUSH ---------------------------------------------------------------------

// A FLUSH on the wire covers only what completed before it was sent, so a later
// FLUSH is queued behind it rather than answered by it.
// Regression: #1292 -- a FLUSH joined the client's FLUSH already on the wire
// and was answered by a flush that did not cover writes completed between.
test "a FLUSH arriving while one is in flight is queued, not answered by the first" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, flush(7, 70, 1, 2));
    const second = switch (try env.table.admit(flush(7, 70, 2, 2))) {
        .queue => |e| e,
        else => return error.NotQueued,
    };
    env.table.activate(second);
    env.table.queue(second);
    try std.testing.expect(second != first);
    try std.testing.expect(env.table.findByDownId(0) == null);

    var answers = Answers{};
    defer answers.deinit();
    const next = env.table.finish(first, &answers, Answers.record);
    try std.testing.expectEqual(@as(usize, 1), answers.len());
    try std.testing.expectEqual(@as(usize, 1), answers.count(70, 1));
    try std.testing.expectEqual(@as(usize, 0), answers.count(70, 2));
    // The queued FLUSH is now the caller's to send.
    try std.testing.expect(next == second);
}

// Regression: #1292 -- a second FLUSH from the same endpoint was refused BUSY
// as final, so writes completed after its first FLUSH could never be flushed.
test "FLUSHes joining a queued one are answered by its completion" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, flush(7, 70, 1, 2));
    const queued = switch (try env.table.admit(flush(7, 70, 2, 2))) {
        .queue => |e| e,
        else => return error.NotQueued,
    };
    env.table.activate(queued);
    env.table.queue(queued);
    for ([_]i32{ 3, 4 }) |id| {
        switch (try env.table.admit(flush(7, if (id == 3) 71 else 72, id, 2))) {
            .joined => |e| try std.testing.expect(e == queued),
            else => return error.NotJoined,
        }
    }
    // Another disk, or another client, is admitted on its own.
    _ = try admitSent(&env, flush(7, 70, 5, 3));
    _ = try admitSent(&env, flush(8, 80, 1, 2));
    try std.testing.expectEqual(@as(usize, 4), liveCount(&env));

    var a1 = Answers{};
    defer a1.deinit();
    const next = env.table.finish(first, &a1, Answers.record) orelse return error.NothingQueued;
    try std.testing.expect(next == queued);
    try std.testing.expectEqual(@as(usize, 1), a1.len());

    // Sent now: a further FLUSH queues behind it rather than joining. The
    // claimed entry is left unactivated, which reserves nothing.
    env.table.sent(next, 900, -1, 30);
    switch (try env.table.admit(flush(7, 70, 6, 2))) {
        .queue => {},
        else => return error.NotQueued,
    }

    var a2 = Answers{};
    defer a2.deinit();
    try std.testing.expect(env.table.finish(next, &a2, Answers.record) == null);
    try std.testing.expectEqual(@as(usize, 3), a2.len());
    try std.testing.expectEqual(@as(usize, 1), a2.count(70, 2));
    try std.testing.expectEqual(@as(usize, 1), a2.count(71, 3));
    try std.testing.expectEqual(@as(usize, 1), a2.count(72, 4));
}

/// Queue a FLUSH from `ep` behind the client's FLUSH on the wire.
fn admitQueued(env: *Env, r: inf.Request) !*inf.Inflight {
    const e = switch (try env.table.admit(r)) {
        .queue => |e| e,
        else => return error.NotQueued,
    };
    env.table.activate(e);
    env.table.queue(e);
    return e;
}

// Regression: #1292 -- with no refusal at all, an endpoint sending FLUSHes in a
// loop while one was queued or held added a joiner per FLUSH until it
// completed. A FLUSH that has not been submitted covers every write completed
// before a repeat from an endpoint already waiting on it, so the repeat adds
// nothing and is refused BUSY.
test "a repeat FLUSH from an endpoint already waiting on the unsent one is refused" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, flush(7, 70, 1, 2));
    const queued = try admitQueued(&env, flush(7, 71, 2, 2));
    switch (try env.table.admit(flush(7, 72, 3, 2))) {
        .joined => |e| try std.testing.expect(e == queued),
        else => return error.NotJoined,
    }
    // A joiner repeats, and so does the queued FLUSH's own sender.
    try std.testing.expectError(error.Busy, env.table.admit(flush(7, 72, 4, 2)));
    try std.testing.expectError(error.Busy, env.table.admit(flush(7, 71, 5, 2)));
    try std.testing.expectEqual(@as(usize, 1), queued.joiners.items.len);
    try std.testing.expectEqual(@as(usize, 2), liveCount(&env));

    // A held FLUSH has not been submitted either.
    env.table.hold(first);
    try std.testing.expectError(error.Busy, env.table.admit(flush(7, 70, 6, 2)));
    try std.testing.expectEqual(@as(usize, 0), first.joiners.items.len);
}

// Regression: #1292 -- a FLUSH on the wire does not cover a repeat from its own
// endpoint, so that repeat joins the queued FLUSH, and only a further one is
// refused: an endpoint waits on at most two FLUSHes per disk.
test "a repeat after the endpoint's FLUSH in flight joins the queued one" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, flush(7, 70, 1, 2));
    const queued = try admitQueued(&env, flush(7, 71, 2, 2));
    switch (try env.table.admit(flush(7, 70, 3, 2))) {
        .joined => |e| try std.testing.expect(e == queued),
        else => return error.NotJoined,
    }
    try std.testing.expectError(error.Busy, env.table.admit(flush(7, 70, 4, 2)));

    var a1 = Answers{};
    defer a1.deinit();
    try std.testing.expect(env.table.finish(first, &a1, Answers.record) == queued);
    try std.testing.expectEqual(@as(usize, 1), a1.len());
    try std.testing.expectEqual(@as(usize, 1), a1.count(70, 1));
    env.table.sent(queued, 900, -1, 30);
    var a2 = Answers{};
    defer a2.deinit();
    try std.testing.expect(env.table.finish(queued, &a2, Answers.record) == null);
    try std.testing.expectEqual(@as(usize, 2), a2.len());
    try std.testing.expectEqual(@as(usize, 1), a2.count(71, 2));
    try std.testing.expectEqual(@as(usize, 1), a2.count(70, 3));
}

// Regression: #1292 -- the refusal is per endpoint: every other endpoint of the
// same client still joins the unsent FLUSH.
test "another endpoint of the same client joins an unsent FLUSH" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, flush(7, 70, 1, 2));
    env.table.hold(first);
    for ([_]i32{ 71, 72, 73 }) |ep| {
        switch (try env.table.admit(flush(7, ep, 1, 2))) {
            .joined => |e| try std.testing.expect(e == first),
            else => return error.NotJoined,
        }
    }
    try std.testing.expectEqual(@as(usize, 3), first.joiners.items.len);
}

// A held FLUSH is resent whole to the disk's next driver, so it covers what
// completed before then and may be joined.
test "a held FLUSH is joined, and its completion answers each waiter once" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, flush(7, 70, 1, 2));
    env.table.hold(first);
    switch (try env.table.admit(flush(7, 71, 2, 2))) {
        .joined => |e| try std.testing.expect(e == first),
        else => return error.NotJoined,
    }
    try std.testing.expectEqual(@as(usize, 1), liveCount(&env));

    // Failed at the end of the hold, or by a resend that could not be made:
    // the same single pass answers both.
    var answers = Answers{};
    defer answers.deinit();
    try std.testing.expect(env.table.finish(first, &answers, Answers.record) == null);
    try std.testing.expectEqual(@as(usize, 2), answers.len());
    try std.testing.expectEqual(@as(usize, 1), answers.count(70, 1));
    try std.testing.expectEqual(@as(usize, 1), answers.count(71, 2));
    try std.testing.expect(!env.table.anyHeld());
    try std.testing.expectEqual(@as(usize, 0), liveCount(&env));
}

test "a held FLUSH that ends hands on the FLUSH queued behind it" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const first = try admitSent(&env, flush(7, 70, 1, 2));
    const queued = switch (try env.table.admit(flush(7, 70, 2, 2))) {
        .queue => |e| e,
        else => return error.NotQueued,
    };
    env.table.activate(queued);
    env.table.queue(queued);
    env.table.hold(first);

    var answers = Answers{};
    defer answers.deinit();
    try std.testing.expect(env.table.finish(first, &answers, Answers.record) == queued);
    try std.testing.expectEqual(@as(usize, 1), answers.count(70, 1));
    try std.testing.expectEqual(@as(usize, 0), answers.count(70, 2));
}

// --- release by owner ------------------------------------------------------------

// A client that ends takes its entries with it (doc 35, obligation 5), and no
// answer reaches its endpoint id, which another process may own by then.
// Regression: #1292 -- an ended client's held transfers stayed until rebind or
// hold expiry and were answered to an endpoint id another process may own.
test "a client's end frees what it holds or queues and orphans what is on the wire" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    const wire = try admitSent(&env, transfer(7, 70, 1, 5));
    const held = try admitSent(&env, transfer(7, 70, 2, 6));
    env.table.hold(held);
    const flushing = try admitSent(&env, flush(7, 70, 3, 2));
    const queued = switch (try env.table.admit(flush(7, 70, 4, 2))) {
        .queue => |e| e,
        else => return error.NotQueued,
    };
    env.table.activate(queued);
    env.table.queue(queued);
    // Another client's FLUSH, joined by another endpoint of that client.
    const other = try admitSent(&env, flush(8, 80, 1, 3));
    env.table.hold(other);
    _ = try env.table.admit(flush(8, 81, 2, 3));
    try std.testing.expectEqual(@as(usize, 5), liveCount(&env));

    env.table.releaseClient(7);
    // Held and queued: freed. On the wire: kept, orphaned.
    try std.testing.expect(!held.in_use);
    try std.testing.expect(!queued.in_use);
    // Only the other client's FLUSH is still held.
    try std.testing.expectEqual(@as(usize, 1), env.table.held_count);
    try std.testing.expect(wire.in_use and wire.orphaned);
    try std.testing.expect(flushing.in_use and flushing.orphaned);
    try std.testing.expect(other.in_use and !other.orphaned);

    // The orphan's reply answers nobody and frees it.
    var answers = Answers{};
    defer answers.deinit();
    try std.testing.expect(env.table.finish(wire, &answers, Answers.record) == null);
    try std.testing.expect(env.table.finish(flushing, &answers, Answers.record) == null);
    try std.testing.expectEqual(@as(usize, 0), answers.len());

    // The other client's held FLUSH still answers both its waiters.
    var b = Answers{};
    defer b.deinit();
    _ = env.table.finish(other, &b, Answers.record);
    try std.testing.expectEqual(@as(usize, 2), b.len());
    try std.testing.expectEqual(@as(usize, 1), b.count(80, 1));
    try std.testing.expectEqual(@as(usize, 1), b.count(81, 2));
    try std.testing.expectEqual(@as(usize, 0), liveCount(&env));
}

// --- the client's end ----------------------------------------------------------

// Regression: #1297 -- an await the kernel refused for any reason but NOENT
// (FULL, DENIED, INVAL) was ignored and the transfer admitted. The client's end
// was then never reported to the manager, so nothing released what it left
// held or queued, and that was answered to an endpoint id another process may
// own by then (doc 35, obligation 5).
test "a transfer whose client's end cannot be awaited is refused with the kernel's code" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    env.kernel.refuse_await = FULL;
    try std.testing.expectError(error.Refused, env.table.admit(transfer(7, 70, 1, 5)));
    try std.testing.expectEqual(FULL, env.table.refusal);
    try std.testing.expectError(error.Refused, env.table.admit(flush(7, 70, 2, 2)));
    try std.testing.expectEqual(FULL, env.table.refusal);
    try std.testing.expectEqual(@as(usize, 0), liveCount(&env));

    // A FLUSH that would join an unsent one is refused the same way, and the
    // FLUSH it would have joined answers nobody more.
    env.kernel.refuse_await = null;
    const first = try admitSent(&env, flush(7, 70, 3, 2));
    env.table.hold(first);
    env.kernel.refuse_await = FULL;
    try std.testing.expectError(error.Refused, env.table.admit(flush(7, 71, 4, 2)));
    try std.testing.expectEqual(@as(usize, 0), first.joiners.items.len);
}

test "a transfer from a client that has ended is dropped, not admitted" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    env.kernel.refuse_await = NOENT;
    try std.testing.expectError(error.ClientGone, env.table.admit(transfer(7, 70, 1, 5)));
    try std.testing.expectEqual(@as(usize, 0), liveCount(&env));
}

// Regression: #1297 -- an endpoint the kernel answered owner 0 for (a
// kernel-owned endpoint) was refused with `refusal` 0, which the driver's
// `forward` read as "sent": the transfer stayed on no wire and was never
// answered, and a rebind's resend loop spun on it.
test "a lend to an endpoint no context owns is refused with a negative code" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();
    env.kernel.own(50, 0);

    const a = try env.claim();
    try std.testing.expectError(error.Refused, env.table.lendTo(a, 50));
    try std.testing.expect(env.table.refusal < 0);
    try std.testing.expectEqual(NOENT, env.table.refusal);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.lend_calls);
}

// Regression: #1297 -- a client's entries were released per endpoint, as each
// endpoint's hangup arrived, although the hangup reports the whole context's
// end (arg1). Between its first and last hangup, an orphan's completion, a
// held FLUSH's joiner and a handed-on queued FLUSH were answered to its other
// endpoints, which are as dead and may be owned by another process by then.
test "a client's end releases what every one of its endpoints left" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();

    // Context 7 has three endpoints: a READ on the wire from 71; a FLUSH from
    // 70 held for disk 2, joined by 71; a FLUSH from 72 on the wire to disk 3
    // with 71's queued behind it; and on disk 4 a FLUSH held with one queued
    // behind it.
    const read = try admitSent(&env, transfer(7, 71, 1, 5));
    const held = try admitSent(&env, flush(7, 70, 2, 2));
    env.table.hold(held);
    switch (try env.table.admit(flush(7, 71, 3, 2))) {
        .joined => |e| try std.testing.expect(e == held),
        else => return error.NotJoined,
    }
    const wire = try admitSent(&env, flush(7, 72, 4, 3));
    const queued = try admitQueued(&env, flush(7, 71, 5, 3));
    const ahead = try admitSent(&env, flush(7, 70, 6, 4));
    const behind = try admitQueued(&env, flush(7, 72, 7, 4));
    env.table.hold(ahead);
    // Another client's held FLUSH.
    const other = try admitSent(&env, flush(8, 80, 1, 2));
    env.table.hold(other);
    try std.testing.expectEqual(@as(usize, 7), liveCount(&env));

    // The first hangup of context 7 arrives, naming any one of its endpoints.
    env.table.releaseClient(7);
    try std.testing.expect(!held.in_use);
    try std.testing.expect(!queued.in_use);
    try std.testing.expect(!ahead.in_use);
    try std.testing.expect(!behind.in_use);
    try std.testing.expect(read.in_use and read.orphaned);
    try std.testing.expect(wire.in_use and wire.orphaned);
    try std.testing.expect(other.in_use and !other.orphaned);
    try std.testing.expectEqual(@as(usize, 1), env.table.held_count);

    // The orphans' replies answer nobody and hand on nothing.
    var answers = Answers{};
    defer answers.deinit();
    try std.testing.expect(env.table.finish(read, &answers, Answers.record) == null);
    try std.testing.expect(env.table.finish(wire, &answers, Answers.record) == null);
    try std.testing.expectEqual(@as(usize, 0), answers.len());

    // Its later hangups find nothing left.
    env.table.releaseClient(7);
    try std.testing.expectEqual(@as(usize, 1), liveCount(&env));
    try std.testing.expect(env.table.nextHeld(2) == other);
}

// Regression: #1297 -- forgetting an endpoint dropped the record of a lend whose
// unborrow the kernel refused (DMA_MAPPED, doc 12: a borrow with a live mapping
// cannot be unborrowed). The lend stayed live with no record, so the next lend
// of that chunk to the same backend was refused ALREADY_BORROWED and failed its
// transfer.
test "a lend whose unborrow is refused stays recorded, and the next transfer uses it" {
    var env: Env = undefined;
    env.setUp();
    defer env.deinit();
    env.kernel.own(30, 3);
    env.kernel.own(31, 3);

    const a = try env.claim();
    try env.table.lendTo(a, 30);
    env.kernel.refuse_unlend = DMA_MAPPED;
    env.table.forgetEndpoint(30, null);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.unlend_calls);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.activeLends(3, a.req_buffer));
    try std.testing.expect(a.chunk.?.lentTo(3));

    // The backend serves a disk again through another endpoint: the live lend
    // is the one its transfers read through.
    try env.table.lendTo(a, 31);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.lend_calls);
    try std.testing.expectEqual(@as(usize, 0), env.kernel.already_borrowed);

    // The backend ends: the kernel revoked the lend, and its record goes with
    // the hangup of the endpoint it was made through, without an unborrow.
    env.kernel.exitContext(3);
    env.table.forgetEndpoint(30, null);
    try std.testing.expectEqual(@as(usize, 1), env.kernel.unlend_calls);
    try std.testing.expect(!a.chunk.?.lentTo(3));
}

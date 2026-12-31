//! inflight.zig — the transfers the partition manager has forwarded to a disk
//! and not yet seen answered.
//!
//! Each entry is everything one forwarded transfer needs until its reply: whom
//! to answer, under which id, which downstream borrow to drop, and WHERE ITS
//! REQUEST DESCRIPTOR IS STAGED. The last is the one that cannot be shared. A
//! backing driver reads a request descriptor when it reaches the message, not
//! when the message is sent, so a descriptor must stay untouched for as long as
//! its transfer is in flight. Every entry therefore owns a disjoint descriptor
//! slot, `req_offset` bytes into downstream request buffer `req_buffer`, for as
//! long as it is in use.
//!
//! An entry outlives the driver it was forwarded to. When a disk's driver ends,
//! its entries are HELD -- the descriptor stays staged, nothing is on the wire
//! -- and resent to the successor that serves the same disk, so a restart is
//! invisible to the client (abi/constants.yaml, block_hold).
//!
//! Chunks
//! ------
//! The table has no capacity of its own. It is a list of CHUNKS, each one
//! downstream request buffer of `chunk_bytes` -- one transfer-buffer page --
//! plus the entries whose slots lie in it. `claim` adds a chunk when every
//! entry is in use, so growing never needs a larger contiguous buffer than one
//! page, and the number of chunks has no bound: memory -- this module's heap
//! for the entries, the kernel's transfer-buffer memory for the buffers -- is
//! the only refusal.
//!
//! A chunk whose last entry is released is freed -- its buffer released, which
//! revokes every lend of it (doc 12: an owner's release cascade-revokes every
//! borrow), and its entries returned -- unless it is the only empty chunk,
//! which stays as a spare so a load hovering at a chunk boundary does not
//! acquire and release a buffer per transfer. The table therefore follows the
//! transfers outstanding now, and every walk of it is proportional to them.
//! Freeing is safe because nothing refers to an entry that is not in use: the
//! driver keeps no entry pointer across messages, finds an in-flight entry by
//! its downstream id, a held one by its disk, and a queued one by its client
//! and disk, and each of those is in use. A chunk is never moved, so an
//! entry's address and slot stay fixed for as long as it is in use, whatever
//! the table does around it: staging one transfer never touches the bytes a
//! live or held transfer's message points at. A slot passes to another
//! transfer only when its entry is released, once its reply has arrived or the
//! transfer has been answered with a failure.
//!
//! Lends
//! -----
//! A disk driver refuses a request read from a buffer its sender did not lend
//! it, so a chunk's buffer must be lent READ to every backend a transfer staged
//! in it is sent to. It is lent where that need arises -- `lendTo`, called by
//! the driver before each send -- and each chunk records its lends by the
//! context they were made to, because the kernel allows one borrow of an
//! object per borrowing CONTEXT (doc 12): two endpoints of one backend share
//! one lend. One the kernel refuses is not recorded, fails the transfer that
//! needed it with the kernel's code, and is made again by the next transfer to
//! that backend. When the driver stops serving an endpoint, `forgetEndpoint`
//! moves the lends made through it to another endpoint of the same process
//! the driver still serves, or, when it serves none, drops them, unborrowing
//! each whose context still owns the endpoint, so a later lend to that process
//! is a first one rather than a second borrow the kernel refuses
//! ALREADY_BORROWED.
//!
//! The client pays
//! ---------------
//! Nothing in the table is sized per client, and one client still cannot take
//! it over (doc 35, obligation 4: the neighbour still works):
//!
//! - A READ or WRITE naming a buffer on which the same client already has a
//!   READ or WRITE outstanding, in flight or held, is refused BUSY. The
//!   refusal is this relay's choice, not a kernel rule: a relay may hold one
//!   counted reborrow shared by several requests to the same downstream
//!   process (doc 12, "Rights"), but this one reborrows per request, so one
//!   transfer per buffer is what it forwards, and it is what bounds a client
//!   by the buffers it owns. The kernel does not yet bound the buffers one
//!   context may acquire (#1288).
//! - A FLUSH never joins one on the wire, which covers only what completed
//!   before it was sent. A FLUSH arriving while none of the client's is
//!   outstanding for that disk is sent; one arriving while one is in flight is
//!   QUEUED, staged and sent when the in-flight one completes; a further one
//!   joins the queued one, or a held one, neither of which has been submitted
//!   yet, and is answered by its completion. A FLUSH from an endpoint already
//!   waiting on that unsent FLUSH, as its sender or a joiner, is refused BUSY:
//!   the FLUSH it waits on covers every write completed before the repeat. So
//!   a client holds at most two FLUSH entries per disk, each endpoint waits on
//!   at most two FLUSHes per disk -- one in flight, one queued -- and the
//!   kernel bounds a context's endpoints (IPC_ENDPOINT_PER_CONTEXT_MAX,
//!   src/kernel/include/ipc.h); every FLUSH covers everything that
//!   completed before it arrived.
//!
//! "Same client" is the kernel's answer, the context owning the sender's
//! endpoint, never an id the client wrote.
//!
//! When a client ends, its entries go with it, every endpoint's at once (doc
//! 35, obligation 5; `releaseClient`): what is held or queued is freed
//! unanswered, what is in flight is orphaned and freed by its reply, and its
//! joins are dropped, so no answer reaches an endpoint id another process may
//! own by then. Its end reaches the driver because every request registers
//! it first (`admit`): a request whose await the kernel refuses is refused.
//!
//! Pure and separate from the driver so all of this is tested on the host
//! (tests/unit/test_partition_inflight.zig). The kernel calls are injected
//! (`Buffers`); the table makes no host call of its own.
const std = @import("std");

/// The kernel operations the table needs, injected by its user: the wasmos host
/// calls on the guest, a model of the kernel's registry on the host. Each
/// answers as the host call does: a non-negative id or 0 on success, a negative
/// code on failure.
pub const Buffers = struct {
    ctx: ?*anyopaque = null,
    /// xfer_buffer_acquire: a buffer of at least `bytes` bytes owned by the
    /// caller.
    acquire: *const fn (ctx: ?*anyopaque, bytes: u32) i32,
    /// xfer_buffer_release, which revokes every borrow of the buffer.
    release: *const fn (ctx: ?*anyopaque, buffer_id: i32) void,
    /// xfer_buffer_borrow with READ: lend `buffer_id` to the context owning
    /// `endpoint`, answering the borrow id.
    lend: *const fn (ctx: ?*anyopaque, endpoint: i32, buffer_id: i32) i32,
    /// xfer_buffer_unborrow of a lend this process made.
    unlend: *const fn (ctx: ?*anyopaque, borrow_id: i32) i32,
    /// ipc_endpoint_owner: the context owning `endpoint`, or a negative code
    /// when none does.
    owner: *const fn (ctx: ?*anyopaque, endpoint: i32) i32,
    /// ipc_peer_await from the driver's endpoint: the end of whoever owns the
    /// client's `endpoint` now is owed to the driver as a WASMOS_IPC_HANGUP.
    /// One record per endpoint pair, so registering it per request costs
    /// nothing more.
    await_end: *const fn (ctx: ?*anyopaque, endpoint: i32) i32,
    /// WASMOS_NOENT, the kernel's code for an endpoint with no live owner.
    noent: i32,
};

/// Whom to answer and under which id: the client that asked, or a FLUSH that
/// joined its request.
pub const Recipient = struct {
    endpoint: i32,
    request_id: i32,
};

pub const Inflight = struct {
    /// The requesting client's endpoint, and the request id it will match a
    /// reply against. Both belong to the client, not to us.
    client: i32 = -1,
    client_request_id: i32 = 0,
    /// The context owning `client`, as the kernel resolves it: who the
    /// transfer is charged to.
    client_ctx: i32 = 0,
    /// A FLUSH, which names no destination.
    flush: bool = false,
    /// The client's buffer the transfer lands in or is taken from, as the
    /// driver's lend check confirmed the client lent it; 0 for a FLUSH.
    dst_buffer: i32 = 0,
    /// FLUSHes of the same client and disk answered with this one's
    /// completion, after `client`.
    joiners: std.ArrayList(Recipient) = .empty,
    /// The id we used downstream, which is what the reply carries back; 0
    /// while the transfer is held or queued, since nothing is on the wire.
    down_request_id: i32 = 0,
    /// The disk the transfer is for, as an index into the driver's disk table.
    /// A held transfer is resent to whatever serves this disk next.
    disk: usize = 0,
    /// BLOCK_IPC_READ_REQ, BLOCK_IPC_WRITE_REQ or BLOCK_IPC_FLUSH_REQ, as the
    /// client sent it.
    req_type: i32 = 0,
    /// The client's grant of a zero-copy destination to this driver, or -1 for
    /// a FLUSH. Each forward reborrows it to the disk's current driver, so a
    /// resend reaches the client's pages too.
    up_borrow_id: i32 = -1,
    /// Waiting for the disk's next driver: staged, not sent, and answered by
    /// nothing until it is resent. Set and cleared through `Table.hold` and
    /// `Table.sent`, which keep the table's held count.
    held: bool = false,
    /// A FLUSH staged behind the client's FLUSH in flight for the same disk,
    /// sent when that one completes.
    queued: bool = false,
    /// The client ended while the transfer was on the wire: its reply frees
    /// the entry and answers nobody.
    orphaned: bool = false,
    /// The backing driver's endpoint the transfer went to. A driver that ends
    /// answers none of its transfers, so they are failed by this.
    server: i32 = -1,
    /// Sectors asked for after clamping, so a short transfer can be reported
    /// against what was actually requested.
    sectors: u32 = 0,
    resp_type: i32 = 0,
    /// The downstream borrow minted for the backing device on a transfer, or -1
    /// for a flush, which names no destination and needs no grant. Dropped when
    /// the reply arrives: a reborrow held past its transfer keeps the client's
    /// buffer lent to a device that is done with it, and the client's next
    /// request on the same buffer would be refused ALREADY_BORROWED.
    down_borrow_id: i32 = -1,
    /// The downstream request buffer this entry's descriptor is staged in, and
    /// the byte offset of its slot there. Both are assigned by the chunk that
    /// holds the entry and never change.
    req_buffer: i32 = -1,
    req_offset: u32 = 0,
    /// The chunk holding this entry.
    chunk: ?*Chunk = null,
    in_use: bool = false,

    /// Everyone this transfer's completion answers, each once: the client and
    /// every FLUSH that joined it, or nobody once the client has ended.
    pub fn recipients(e: *const Inflight) RecipientIterator {
        return .{ .entry = e, .index = if (e.orphaned) 1 else 0 };
    }

    /// Sent downstream and not yet answered.
    pub fn onWire(e: *const Inflight) bool {
        return e.in_use and !e.held and !e.queued;
    }
};

pub const RecipientIterator = struct {
    entry: *const Inflight,
    index: usize = 0,

    pub fn next(it: *RecipientIterator) ?Recipient {
        const e = it.entry;
        if (it.index == 0) {
            it.index = 1;
            return .{ .endpoint = e.client, .request_id = e.client_request_id };
        }
        if (it.index - 1 >= e.joiners.items.len) return null;
        it.index += 1;
        return e.joiners.items[it.index - 2];
    }
};

/// A transfer as the driver has validated it, for `admit`.
pub const Request = struct {
    client: i32,
    client_request_id: i32,
    /// The kernel's owner of `client`.
    client_ctx: i32,
    disk: usize,
    req_type: i32,
    flush: bool = false,
    /// The destination buffer, which the caller has checked the client lent
    /// it. Ignored for a FLUSH.
    dst_buffer: i32 = 0,
};

/// What `admit` made of a request.
pub const Admission = union(enum) {
    /// An entry to stage and send (or hold, while the disk has no driver).
    send: *Inflight,
    /// An entry to stage and leave unsent: a FLUSH queued behind the client's
    /// FLUSH in flight for the same disk (`Table.queue`).
    queue: *Inflight,
    /// The client's FLUSH, queued or held and not yet submitted, that this
    /// FLUSH joined; its completion answers this one too.
    joined: *Inflight,
};

/// A lend of a chunk's buffer: the context it was made to, the endpoint it
/// was made through, and the borrow id the kernel answered, which only this
/// process may unborrow.
pub const Lend = struct {
    ctx: i32,
    endpoint: i32,
    borrow_id: i32,
};

/// One downstream request buffer, the entries whose descriptor slots lie in
/// it (entry `i` at byte `i * desc_bytes`), and the lends made of it.
pub const Chunk = struct {
    buffer_id: i32,
    entries: []Inflight,
    /// Entries in use.
    live: usize = 0,
    lends: std.ArrayList(Lend) = .empty,
    prev: ?*Chunk = null,
    next: ?*Chunk = null,

    /// True once this chunk's buffer is lent to the context `ctx`.
    pub fn lentTo(chunk: *const Chunk, ctx: i32) bool {
        for (chunk.lends.items) |l| {
            if (l.ctx == ctx) return true;
        }
        return false;
    }
};

pub const Table = struct {
    allocator: std.mem.Allocator,
    buffers: Buffers,
    /// Bytes one request descriptor takes: the stride between slots.
    desc_bytes: u32,
    /// Bytes of every chunk's buffer: one transfer-buffer page, the granularity
    /// the kernel allocates them in, so no slot of an acquired page is wasted.
    chunk_bytes: u32,
    first: ?*Chunk = null,
    last: ?*Chunk = null,
    /// Chunks in the list, and entries across them, in use or not.
    chunks: usize = 0,
    capacity: usize = 0,
    /// Entries held, kept in step by `hold`, `sent` and `release`, so asking
    /// whether anything is held walks nothing.
    held_count: usize = 0,
    /// The kernel's code for the last refusal reported as error.Refused.
    refusal: i32 = 0,

    pub const Error = error{
        /// This module's heap has no memory for the entries or a record.
        OutOfMemory,
        /// The kernel refused a call; `refusal` holds its code.
        Refused,
    };

    pub const AdmitError = Error || error{
        /// The client's endpoint has no live owner: it ended, and its hangup
        /// is still queued. Nobody is left to answer.
        ClientGone,
        /// The same client already has a READ or WRITE outstanding on the
        /// buffer this one names; or, for a FLUSH, the sending endpoint
        /// already waits on the client's unsent FLUSH for the disk, which
        /// covers this one. Final.
        Busy,
    };

    /// An empty table whose chunks are `chunk_bytes` buffers holding slots
    /// `desc_bytes` apart. It holds nothing until the first `claim`.
    pub fn init(allocator: std.mem.Allocator, buffers: Buffers, desc_bytes: u32, chunk_bytes: u32) Table {
        std.debug.assert(desc_bytes > 0 and chunk_bytes >= desc_bytes);
        return .{
            .allocator = allocator,
            .buffers = buffers,
            .desc_bytes = desc_bytes,
            .chunk_bytes = chunk_bytes,
        };
    }

    /// A free entry, adding a chunk when every entry is in use. The entry is
    /// not reserved until the caller `activate`s it, so an abandoned claim
    /// costs nothing. The caller assigns fields one by one rather than
    /// replacing the entry, which would reset its slot. On error nothing is
    /// grown and no buffer is left acquired.
    pub fn claim(self: *Table) Error!*Inflight {
        var c = self.first;
        while (c) |chunk| : (c = chunk.next) {
            if (chunk.live == chunk.entries.len) continue;
            for (chunk.entries) |*e| {
                if (!e.in_use) return e;
            }
        }
        return self.grow();
    }

    /// Admit `r` (see "The client pays") once its client's end is owed to the
    /// driver: drop it ClientGone when the client has ended already, refuse it
    /// with the kernel's code when the await cannot be registered (FULL,
    /// DENIED, INVAL). Then refuse a READ or WRITE BUSY when the
    /// same client has one outstanding on its buffer; join a FLUSH to the
    /// client's FLUSH for the same disk that is queued or held, or refuse it
    /// BUSY when its endpoint already waits on that one; queue a FLUSH
    /// behind the client's FLUSH on the wire; otherwise claim an entry to
    /// send. A claimed entry carries `r`'s identity and is not reserved until
    /// the caller `activate`s it.
    pub fn admit(self: *Table, r: Request) AdmitError!Admission {
        // The client's end must reach the driver before anything of it is
        // kept, or nothing releases what it leaves (`releaseClient`).
        const awaited = self.buffers.await_end(self.buffers.ctx, r.client);
        if (awaited < 0) {
            if (awaited == self.buffers.noent) return error.ClientGone;
            self.refusal = awaited;
            return error.Refused;
        }
        var queue_it = false;
        if (r.flush) {
            var it = self.iterator();
            while (it.next()) |e| {
                if (!e.in_use or !e.flush) continue;
                if (e.client_ctx != r.client_ctx or e.disk != r.disk) continue;
                if (!e.onWire()) {
                    // Already waiting on it: its completion covers this one.
                    var who = e.recipients();
                    while (who.next()) |w| {
                        if (w.endpoint == r.client) return error.Busy;
                    }
                    try e.joiners.append(self.allocator, .{
                        .endpoint = r.client,
                        .request_id = r.client_request_id,
                    });
                    return .{ .joined = e };
                }
                queue_it = true;
            }
        } else if (self.transferOn(r.client_ctx, r.dst_buffer) != null) {
            return error.Busy;
        }
        const e = try self.claim();
        // Field by field: replacing the entry would reset its slot.
        e.client = r.client;
        e.client_request_id = r.client_request_id;
        e.client_ctx = r.client_ctx;
        e.disk = r.disk;
        e.req_type = r.req_type;
        e.flush = r.flush;
        e.dst_buffer = if (r.flush) 0 else r.dst_buffer;
        return if (queue_it) .{ .queue = e } else .{ .send = e };
    }

    /// The READ or WRITE, in flight or held, that the client `ctx` has
    /// outstanding on `buffer`.
    pub fn transferOn(self: *Table, ctx: i32, buffer: i32) ?*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (e.in_use and !e.flush and e.client_ctx == ctx and e.dst_buffer == buffer) return e;
        }
        return null;
    }

    /// Answer every recipient of `e` once, through `answer(context, recipient)`,
    /// and release it. Every way a transfer ends -- its reply, a failed send or
    /// resend, the end of a hold -- goes through here, so no recipient is
    /// answered twice or forgotten. Returns the client's FLUSH queued behind
    /// `e`, which the caller now sends, or null.
    pub fn finish(
        self: *Table,
        e: *Inflight,
        context: anytype,
        comptime answer: fn (@TypeOf(context), Recipient) void,
    ) ?*Inflight {
        var it = e.recipients();
        while (it.next()) |r| answer(context, r);
        // Only a FLUSH that was submitted, on the wire or held for a resend,
        // has one queued behind it.
        const ahead = e.flush and !e.queued;
        const ctx = e.client_ctx;
        const disk = e.disk;
        self.release(e);
        return if (ahead) self.nextQueued(ctx, disk) else null;
    }

    /// The FLUSH of the client `ctx` queued for `disk`, to send once the one on
    /// the wire before it completes.
    pub fn nextQueued(self: *Table, ctx: i32, disk: usize) ?*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (e.in_use and e.queued and e.client_ctx == ctx and e.disk == disk) return e;
        }
        return null;
    }

    /// Reserve a claimed entry: it is in use until `release`.
    pub fn activate(self: *Table, e: *Inflight) void {
        _ = self;
        std.debug.assert(!e.in_use);
        e.in_use = true;
        e.chunk.?.live += 1;
    }

    /// Leave an activated FLUSH staged and unsent behind the client's FLUSH on
    /// the wire for the same disk.
    pub fn queue(self: *Table, e: *Inflight) void {
        _ = self;
        e.queued = true;
        e.down_request_id = 0;
    }

    /// Park `e` until its disk is served again. The caller has dropped its
    /// downstream borrow already.
    pub fn hold(self: *Table, e: *Inflight) void {
        if (!e.held) self.held_count += 1;
        e.held = true;
        e.queued = false;
        e.down_request_id = 0;
        e.down_borrow_id = -1;
        e.server = -1;
    }

    /// `e` is on the wire to `server` under `down_request_id`, its destination
    /// granted as `down_borrow_id`.
    pub fn sent(self: *Table, e: *Inflight, down_request_id: i32, down_borrow_id: i32, server: i32) void {
        if (e.held) self.held_count -= 1;
        e.held = false;
        e.queued = false;
        e.down_request_id = down_request_id;
        e.down_borrow_id = down_borrow_id;
        e.server = server;
    }

    /// True while any transfer is held, for any disk.
    pub fn anyHeld(self: *const Table) bool {
        return self.held_count != 0;
    }

    /// `e` has been answered, to every recipient, or its client has ended:
    /// free it and its joiners, so its slot passes on, and free its chunk if
    /// that leaves a second empty one.
    pub fn release(self: *Table, e: *Inflight) void {
        std.debug.assert(e.in_use);
        if (e.held) self.held_count -= 1;
        e.joiners.deinit(self.allocator);
        e.joiners = .empty;
        e.held = false;
        e.queued = false;
        e.orphaned = false;
        e.down_request_id = 0;
        e.down_borrow_id = -1;
        e.server = -1;
        e.in_use = false;
        const chunk = e.chunk.?;
        chunk.live -= 1;
        if (chunk.live == 0) self.shrink(chunk);
    }

    /// `chunk` has just emptied: keep it as the spare, or free it when another
    /// empty chunk already is one.
    fn shrink(self: *Table, chunk: *Chunk) void {
        var c = self.first;
        while (c) |other| : (c = other.next) {
            if (other != chunk and other.live == 0) {
                self.freeChunk(chunk);
                return;
            }
        }
    }

    fn freeChunk(self: *Table, chunk: *Chunk) void {
        if (chunk.prev) |p| p.next = chunk.next else self.first = chunk.next;
        if (chunk.next) |n| n.prev = chunk.prev else self.last = chunk.prev;
        self.chunks -= 1;
        self.capacity -= chunk.entries.len;
        // The release revokes every lend of the buffer, so the records go
        // without an unborrow each.
        self.buffers.release(self.buffers.ctx, chunk.buffer_id);
        for (chunk.entries) |*e| e.joiners.deinit(self.allocator);
        chunk.lends.deinit(self.allocator);
        self.allocator.free(chunk.entries);
        self.allocator.destroy(chunk);
    }

    /// The client context `ctx` has ended, every endpoint of it at once (the
    /// hangup's arg1, doc 09 "Peer Hangup"): free what it has held or queued
    /// without an answer -- nothing of it is downstream -- and orphan what it
    /// has on the wire, so its reply frees it and answers nobody. A FLUSH joins
    /// only a FLUSH of its own client, so every joiner of its entries goes with
    /// it, and every FLUSH queued behind one of its FLUSHes is its own and is
    /// freed too: none is left waiting on a FLUSH that will never complete, and
    /// none is handed on. A context ends once, and every later hangup of it
    /// finds nothing left.
    pub fn releaseClient(self: *Table, ctx: i32) void {
        var c = self.first;
        while (c) |chunk| {
            // Releasing may free this chunk; step past it first.
            c = chunk.next;
            for (chunk.entries) |*e| {
                if (!e.in_use or e.client_ctx != ctx) continue;
                e.joiners.clearRetainingCapacity();
                e.orphaned = true;
                // Off the wire: nothing downstream refers to it.
                if (!e.onWire()) {
                    self.release(e);
                    // A chunk freed by the release had no other entry in use.
                    if (self.chunkGone(chunk)) break;
                }
            }
        }
    }

    fn chunkGone(self: *Table, chunk: *Chunk) bool {
        var c = self.first;
        while (c) |other| : (c = other.next) {
            if (other == chunk) return false;
        }
        return true;
    }

    /// Add one chunk and answer its first entry.
    fn grow(self: *Table) Error!*Inflight {
        const count: usize = self.chunk_bytes / self.desc_bytes;
        const chunk = try self.allocator.create(Chunk);
        errdefer self.allocator.destroy(chunk);
        const entries = try self.allocator.alloc(Inflight, count);
        errdefer self.allocator.free(entries);
        const bid = self.buffers.acquire(self.buffers.ctx, self.chunk_bytes);
        if (bid < 0) {
            self.refusal = bid;
            return error.Refused;
        }
        chunk.* = .{ .buffer_id = bid, .entries = entries, .prev = self.last };
        for (entries, 0..) |*e, i| {
            e.* = .{
                .req_buffer = bid,
                .req_offset = self.desc_bytes * @as(u32, @intCast(i)),
                .chunk = chunk,
            };
        }
        if (self.last) |last| last.next = chunk else self.first = chunk;
        self.last = chunk;
        self.chunks += 1;
        self.capacity += count;
        return &entries[0];
    }

    /// Make sure `e`'s chunk is lent to the context owning `endpoint` before a
    /// transfer staged in it is sent there. Lends at most once per chunk and
    /// context; a lend the kernel refuses is not recorded, so the next call
    /// tries again. On error.Refused, `refusal` holds the kernel's negative
    /// code and the transfer is to be failed with it.
    pub fn lendTo(self: *Table, e: *const Inflight, endpoint: i32) Error!void {
        const chunk = e.chunk.?;
        const ctx = self.buffers.owner(self.buffers.ctx, endpoint);
        // Owner 0 is the kernel, which borrows nothing: reported as no owner,
        // so a refusal always carries a negative code.
        if (ctx <= 0) {
            self.refusal = if (ctx < 0) ctx else self.buffers.noent;
            return error.Refused;
        }
        if (chunk.lentTo(ctx)) return;
        // Room for the record first: a lend made and then not recorded could
        // never be unborrowed, and the next lend would be refused
        // ALREADY_BORROWED.
        try chunk.lends.ensureUnusedCapacity(self.allocator, 1);
        const borrow = self.buffers.lend(self.buffers.ctx, endpoint, chunk.buffer_id);
        if (borrow < 0) {
            self.refusal = borrow;
            return error.Refused;
        }
        chunk.lends.appendAssumeCapacity(.{ .ctx = ctx, .endpoint = endpoint, .borrow_id = borrow });
    }

    /// The driver no longer serves `endpoint`. `survivor` is another endpoint
    /// it still serves of the same process, or null when it serves none.
    ///
    /// A lend is the context's, shared by all its endpoints, so while
    /// `survivor` belongs to the lend's context the lend stays, recorded
    /// through `survivor`, and the transfers on the wire to it keep reading
    /// their descriptors. Otherwise the lend is dropped. One whose context
    /// still owns `endpoint` is unborrowed first: that context is alive, and
    /// the kernel releases an ending context's endpoints before it revokes its
    /// borrows (process.c), so the borrow is live. One whose context no longer
    /// owns it was revoked, or is being revoked, by the kernel at the
    /// context's end (doc 12, "Deterministic teardown"), and is dropped
    /// without an unborrow. An unborrow the kernel refuses leaves the borrow
    /// active (doc 12: DMA_MAPPED while a mapping on it or downstream of it is
    /// live), so the record stays, through `endpoint`: the next lend to that
    /// context finds it rather than being refused ALREADY_BORROWED, and the
    /// context's end, or the chunk's release, ends it.
    pub fn forgetEndpoint(self: *Table, endpoint: i32, survivor: ?i32) void {
        const owner = self.buffers.owner(self.buffers.ctx, endpoint);
        const heir: i32 = if (survivor) |sv| sv else -1;
        const heir_ctx = if (survivor) |sv| self.buffers.owner(self.buffers.ctx, sv) else -1;
        var c = self.first;
        while (c) |chunk| : (c = chunk.next) {
            var i: usize = 0;
            while (i < chunk.lends.items.len) {
                const l = &chunk.lends.items[i];
                if (l.endpoint != endpoint) {
                    i += 1;
                    continue;
                }
                if (heir_ctx > 0 and heir_ctx == l.ctx) {
                    l.endpoint = heir;
                    i += 1;
                    continue;
                }
                if (owner == l.ctx and self.buffers.unlend(self.buffers.ctx, l.borrow_id) < 0) {
                    i += 1;
                    continue;
                }
                _ = chunk.lends.swapRemove(i);
            }
        }
    }

    /// Return every chunk to the allocator and release its buffer. The guest
    /// never calls it -- the table lives as long as the driver -- and the host
    /// tests do, so nothing leaks between cases.
    pub fn deinit(self: *Table) void {
        while (self.first) |chunk| self.freeChunk(chunk);
        self.held_count = 0;
    }

    /// Every entry, in use or not, chunk by chunk.
    pub fn iterator(self: *Table) Iterator {
        return .{ .chunk = self.first };
    }

    pub const Iterator = struct {
        chunk: ?*Chunk,
        index: usize = 0,

        pub fn next(it: *Iterator) ?*Inflight {
            while (it.chunk) |chunk| {
                if (it.index < chunk.entries.len) {
                    it.index += 1;
                    return &chunk.entries[it.index - 1];
                }
                it.chunk = chunk.next;
                it.index = 0;
            }
            return null;
        }
    };

    /// The transfer on the wire under `request_id`. A held or queued transfer
    /// is on no wire, so a late reply from the driver that ended matches
    /// nothing.
    pub fn findByDownId(self: *Table, request_id: i32) ?*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (e.onWire() and e.down_request_id == request_id) return e;
        }
        return null;
    }

    /// The first transfer held for `disk`, or null. A caller resending or
    /// failing every one either sends or releases it before asking again.
    pub fn nextHeld(self: *Table, disk: usize) ?*Inflight {
        if (self.held_count == 0) return null;
        var it = self.iterator();
        while (it.next()) |e| {
            if (e.in_use and e.held and e.disk == disk) return e;
        }
        return null;
    }
};

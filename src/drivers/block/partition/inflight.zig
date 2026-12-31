//! inflight.zig — the transfers the partition manager has forwarded to a disk
//! and not yet seen answered.
//!
//! Each entry is everything one forwarded transfer needs until its reply: whom
//! to answer, under which id, which downstream borrow to drop, and WHERE ITS
//! REQUEST DESCRIPTOR IS STAGED. The last is the one that cannot be shared. A
//! backing driver reads a request descriptor when it reaches the message, not
//! when the message is sent, so a descriptor must stay untouched for as long as
//! its transfer is in flight. Every entry therefore owns a disjoint descriptor
//! slot, `req_offset` bytes into downstream request buffer `req_buffer`, for
//! the whole life of the table.
//!
//! An entry outlives the driver it was forwarded to. When a disk's driver ends,
//! its entries are HELD -- the descriptor stays staged, nothing is on the wire
//! -- and resent to the successor that serves the same disk, so a restart is
//! invisible to the client (abi/constants.yaml, block_hold).
//!
//! Growth
//! ------
//! The table has no capacity of its own. It is a list of CHUNKS, each one
//! downstream request buffer of `chunk_bytes` -- one transfer-buffer page --
//! plus the entries whose slots lie in it, and `claim` adds a chunk when every
//! entry is live. Chunks are all the same size, so growing never needs a larger
//! contiguous buffer than the last one did, and the number of chunks has no
//! bound: memory -- this module's heap for the entries, the kernel's
//! transfer-buffer memory for the buffers -- is the only refusal.
//!
//! A chunk is never moved, shrunk or freed, which is what keeps the contract:
//! an entry's address -- what `claim` hands out -- and its slot stay fixed while
//! the table grows around them, so growing for a new transfer never touches the
//! bytes a live or held transfer's message points at. A slot passes to another
//! transfer only when its entry is released (`in_use` cleared), which the
//! driver does once the reply has arrived or the transfer has been answered
//! with a failure.
//!
//! Lends
//! -----
//! A disk driver refuses a request read from a buffer its sender did not lend
//! it, so a chunk's buffer must be lent READ to every backend a transfer staged
//! in it is sent to. It is lent where that need arises -- `lendTo`, called by
//! the driver before each send -- and each chunk records the lends it has made
//! as (endpoint, borrow id) pairs. A lend is made once per chunk and endpoint;
//! one the kernel refuses is not recorded, fails the transfer that needed it
//! with the kernel's code, and is made again by the next transfer to that
//! endpoint. When the driver stops serving an endpoint -- its process ended, or
//! its last disk lost it -- `forgetEndpoint` unborrows every lend made to it
//! and drops the records, so a later lend to the same process is a first one,
//! never refused ALREADY_BORROWED (docs/architecture/12-dma-transfers.md, one
//! borrow per object per borrower).
//!
//! The client pays
//! ---------------
//! Nothing in the table is sized per client, yet one client cannot take it
//! over (doc 35, obligation 4: the neighbour still works). A READ or WRITE
//! holds the byte range of the client's buffer it names until it is answered,
//! in flight or held, and `admit` refuses BUSY a second transfer of the same
//! client whose range overlaps it -- the contract fs-manager keeps for
//! overlapping channel targets (docs/architecture/33-completion-ports.md,
//! "Overlapping targets"). A FLUSH names no range; one from a client that has
//! a FLUSH outstanding for the same disk joins it and is answered by its one
//! completion, and one from an endpoint already waiting on that FLUSH is
//! refused BUSY. So a client's entries are bounded by the transfer-buffer
//! memory it owns, plus one FLUSH per disk, and its joiners by its own
//! endpoints -- both kernel objects the kernel bounds per owner. "Same client"
//! is the kernel's answer, the context owning the sender's endpoint, never an
//! id the client wrote.
//!
//! Pure and separate from the driver so all of this is tested on the host
//! (tests/unit/test_partition_inflight.zig). The transfer-buffer calls are
//! injected (`Buffers`); the table makes no host call of its own.
const std = @import("std");

/// The transfer-buffer operations the table needs, injected by its user: the
/// wasmos host calls on the guest, a model of the kernel's registry on the
/// host. Each answers as the host call does: a non-negative id or 0 on
/// success, a negative packed code (abi/errors.yaml) on failure.
pub const Buffers = struct {
    ctx: ?*anyopaque = null,
    /// xfer_buffer_acquire: a buffer of at least `bytes` bytes owned by the
    /// caller.
    acquire: *const fn (ctx: ?*anyopaque, bytes: u32) i32,
    /// xfer_buffer_release.
    release: *const fn (ctx: ?*anyopaque, buffer_id: i32) void,
    /// xfer_buffer_borrow with READ: lend `buffer_id` to the process owning
    /// `endpoint`, answering the borrow id.
    lend: *const fn (ctx: ?*anyopaque, endpoint: i32, buffer_id: i32) i32,
    /// xfer_buffer_unborrow of a lend this process made.
    unlend: *const fn (ctx: ?*anyopaque, borrow_id: i32) i32,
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
    /// transfer's destination range, or its FLUSH, is charged to.
    client_ctx: i32 = 0,
    /// A FLUSH, which names no destination.
    flush: bool = false,
    /// The client's buffer the transfer lands in or is taken from, and the
    /// byte range of it the transfer holds until it is answered. Zero bytes
    /// for a FLUSH.
    dst_buffer: i32 = 0,
    dst_offset: u64 = 0,
    dst_bytes: u64 = 0,
    /// FLUSHes of the same client and disk that joined this one, answered with
    /// its completion after `client`.
    joiners: std.ArrayList(Recipient) = .empty,
    /// The id we used downstream, which is what the reply carries back; 0
    /// while the transfer is held, since nothing is on the wire.
    down_request_id: i32 = 0,
    /// The disk the transfer is for, as an index into the driver's disk table.
    /// A held transfer is resent to whatever serves this disk next.
    disk: usize = 0,
    /// BLOCK_IPC_READ_REQ, BLOCK_IPC_WRITE_REQ or BLOCK_IPC_FLUSH_REQ, as the
    /// client sent it.
    req_type: i32 = 0,
    /// The client's grant of a zero-copy destination to this driver, or -1 for
    /// a block-buffer destination. Each forward reborrows it to the disk's
    /// current driver, so a resend reaches the client's pages too.
    up_borrow_id: i32 = -1,
    /// Waiting for the disk's next driver: staged, not sent, and answered by
    /// nothing until it is resent.
    held: bool = false,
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
    /// holds the entry and never change, so no two entries, live or not, ever
    /// share a slot.
    req_buffer: i32 = -1,
    req_offset: u32 = 0,
    /// The chunk holding this entry, whose lends `lendTo` consults.
    chunk: ?*Chunk = null,
    in_use: bool = false,

    /// Everyone this transfer's completion answers, each once: the client,
    /// then every FLUSH that joined it.
    pub fn recipients(e: *const Inflight) RecipientIterator {
        return .{ .entry = e };
    }
};

pub const RecipientIterator = struct {
    entry: *const Inflight,
    index: usize = 0,

    pub fn next(it: *RecipientIterator) ?Recipient {
        const e = it.entry;
        defer it.index += 1;
        if (it.index == 0) return .{ .endpoint = e.client, .request_id = e.client_request_id };
        if (it.index - 1 < e.joiners.items.len) return e.joiners.items[it.index - 1];
        it.index -= 1;
        return null;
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
    /// The destination: a buffer the client lent this driver (checked by the
    /// caller) and the bytes of it the transfer moves. Ignored for a FLUSH.
    dst_buffer: i32 = 0,
    dst_offset: u64 = 0,
    dst_bytes: u64 = 0,
};

/// What `admit` made of a request: an entry to stage and send, or the
/// outstanding FLUSH it joined, which answers it.
pub const Admission = union(enum) {
    entry: *Inflight,
    joined: *Inflight,
};

/// A lend of a chunk's buffer: the endpoint it was made to and the borrow id
/// the kernel answered, which only this process may unborrow.
pub const Lend = struct {
    endpoint: i32,
    borrow_id: i32,
};

/// One downstream request buffer, the entries whose descriptor slots lie in
/// it (entry `i` at byte `i * desc_bytes`), and the lends made of it.
pub const Chunk = struct {
    buffer_id: i32,
    entries: []Inflight,
    lends: std.ArrayList(Lend) = .empty,
    next: ?*Chunk = null,

    fn lendIndex(chunk: *const Chunk, endpoint: i32) ?usize {
        for (chunk.lends.items, 0..) |l, i| {
            if (l.endpoint == endpoint) return i;
        }
        return null;
    }

    /// True once this chunk's buffer is lent to `endpoint`.
    pub fn lentTo(chunk: *const Chunk, endpoint: i32) bool {
        return chunk.lendIndex(endpoint) != null;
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
    /// Entries across every chunk, live or not.
    capacity: usize = 0,
    /// The kernel's code for the last refusal `claim` or `lendTo` reported as
    /// error.Refused.
    refusal: i32 = 0,

    pub const Error = error{
        /// This module's heap has no memory for the entries or a lend record.
        OutOfMemory,
        /// The kernel refused a buffer call; `refusal` holds its code.
        Refused,
    };

    pub const AdmitError = Error || error{
        /// The client's own outstanding request holds what this one names: an
        /// overlapping range of the same buffer, or, for a FLUSH, the same
        /// endpoint already waiting on the disk's outstanding FLUSH. Final.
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

    /// A free entry, adding a chunk when every entry is live. The entry is not
    /// reserved until the caller sets `in_use`, so an abandoned claim costs
    /// nothing. The caller assigns fields one by one rather than replacing the
    /// entry, which would reset its slot. On error nothing is grown and no
    /// buffer is left acquired.
    pub fn claim(self: *Table) Error!*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (!e.in_use) return e;
        }
        return self.grow();
    }

    /// Admit `r`: refuse it BUSY when the same client's outstanding request
    /// holds what it names, join a FLUSH to the client's outstanding one for
    /// the same disk, or claim an entry carrying `r`'s identity and range. A
    /// claimed entry is not reserved until the caller sets `in_use`, as with
    /// `claim`.
    pub fn admit(self: *Table, r: Request) AdmitError!Admission {
        if (r.flush) {
            if (self.flushOf(r.client_ctx, r.disk)) |e| {
                try self.join(e, r.client, r.client_request_id);
                return .{ .joined = e };
            }
        } else if (self.overlapping(r.client_ctx, r.dst_buffer, r.dst_offset, r.dst_bytes) != null) {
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
        e.dst_offset = if (r.flush) 0 else r.dst_offset;
        e.dst_bytes = if (r.flush) 0 else r.dst_bytes;
        return .{ .entry = e };
    }

    /// The outstanding transfer, in flight or held, of the client `ctx` whose
    /// destination overlaps `bytes` bytes at `offset` of `buffer`.
    pub fn overlapping(self: *Table, ctx: i32, buffer: i32, offset: u64, bytes: u64) ?*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (!e.in_use or e.flush or e.client_ctx != ctx or e.dst_buffer != buffer) continue;
            if (offset < e.dst_offset + e.dst_bytes and e.dst_offset < offset + bytes) return e;
        }
        return null;
    }

    /// The outstanding FLUSH of the client `ctx` for `disk`.
    pub fn flushOf(self: *Table, ctx: i32, disk: usize) ?*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (e.in_use and e.flush and e.client_ctx == ctx and e.disk == disk) return e;
        }
        return null;
    }

    /// Answer `endpoint`'s FLUSH `request_id` with `e`'s completion. An
    /// endpoint already waiting on `e` is refused BUSY: one wait per endpoint
    /// is what bounds the joiners by the client's endpoints.
    fn join(self: *Table, e: *Inflight, endpoint: i32, request_id: i32) AdmitError!void {
        var it = e.recipients();
        while (it.next()) |r| {
            if (r.endpoint == endpoint) return error.Busy;
        }
        try e.joiners.append(self.allocator, .{ .endpoint = endpoint, .request_id = request_id });
    }

    /// `e` has been answered, to every recipient: free it and its joiners, so
    /// its slot and its range pass on.
    pub fn release(self: *Table, e: *Inflight) void {
        e.joiners.deinit(self.allocator);
        e.joiners = .empty;
        e.held = false;
        e.in_use = false;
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
        chunk.* = .{ .buffer_id = bid, .entries = entries };
        for (entries, 0..) |*e, i| {
            e.* = .{
                .req_buffer = bid,
                .req_offset = self.desc_bytes * @as(u32, @intCast(i)),
                .chunk = chunk,
            };
        }
        if (self.last) |last| last.next = chunk else self.first = chunk;
        self.last = chunk;
        self.capacity += count;
        return &entries[0];
    }

    /// Make sure `e`'s chunk is lent to `endpoint` before a transfer staged in
    /// it is sent there. Lends at most once per chunk and endpoint; a lend the
    /// kernel refuses is not recorded, so the next call for that endpoint
    /// tries again. On error.Refused, `refusal` holds the kernel's code and
    /// the transfer is to be failed with it.
    pub fn lendTo(self: *Table, e: *const Inflight, endpoint: i32) Error!void {
        const chunk = e.chunk.?;
        if (chunk.lentTo(endpoint)) return;
        // Room for the record first: a lend made and then not recorded could
        // never be unborrowed, and the next lend would be refused
        // ALREADY_BORROWED.
        try chunk.lends.ensureUnusedCapacity(self.allocator, 1);
        const borrow = self.buffers.lend(self.buffers.ctx, endpoint, chunk.buffer_id);
        if (borrow < 0) {
            self.refusal = borrow;
            return error.Refused;
        }
        chunk.lends.appendAssumeCapacity(.{ .endpoint = endpoint, .borrow_id = borrow });
    }

    /// The driver no longer serves `endpoint`: unborrow every lend made to it
    /// and forget them. A lend whose grantee has ended was already revoked by
    /// the kernel (doc 12, "Deterministic teardown"); its unborrow is answered
    /// INACTIVE_BORROW, and the record goes all the same.
    pub fn forgetEndpoint(self: *Table, endpoint: i32) void {
        var c = self.first;
        while (c) |chunk| : (c = chunk.next) {
            const i = chunk.lendIndex(endpoint) orelse continue;
            _ = self.buffers.unlend(self.buffers.ctx, chunk.lends.items[i].borrow_id);
            _ = chunk.lends.swapRemove(i);
        }
    }

    /// Return every chunk's entries and records to the allocator and release
    /// its buffer. The guest never calls it -- the table lives as long as the
    /// driver -- and the host tests do, so nothing leaks between cases.
    pub fn deinit(self: *Table) void {
        var c = self.first;
        while (c) |chunk| {
            c = chunk.next;
            self.buffers.release(self.buffers.ctx, chunk.buffer_id);
            for (chunk.entries) |*e| e.joiners.deinit(self.allocator);
            chunk.lends.deinit(self.allocator);
            self.allocator.free(chunk.entries);
            self.allocator.destroy(chunk);
        }
        self.first = null;
        self.last = null;
        self.capacity = 0;
    }

    /// Every entry, live or not, chunk by chunk.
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

    /// The transfer on the wire under `request_id`. A held transfer is on no
    /// wire, so a late reply from the driver that ended matches nothing.
    pub fn findByDownId(self: *Table, request_id: i32) ?*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (e.in_use and !e.held and e.down_request_id == request_id) return e;
        }
        return null;
    }

    /// Park `e` until its disk is served again. The caller has dropped its
    /// downstream borrow already.
    pub fn hold(e: *Inflight) void {
        e.held = true;
        e.down_request_id = 0;
        e.down_borrow_id = -1;
        e.server = -1;
    }

    /// The first transfer held for `disk`, or null. A caller resending or
    /// failing every one either clears `held` or frees the entry before asking
    /// again.
    pub fn nextHeld(self: *Table, disk: usize) ?*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (e.in_use and e.held and e.disk == disk) return e;
        }
        return null;
    }

    /// True while any transfer is held, for any disk.
    pub fn anyHeld(self: *Table) bool {
        var it = self.iterator();
        while (it.next()) |e| {
            if (e.in_use and e.held) return true;
        }
        return false;
    }
};

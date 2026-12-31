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
//! downstream request buffer plus the entries whose slots lie in it, and it
//! grows by a chunk when every entry is live (`grow`); running out of memory
//! for one is the only refusal. A chunk is never moved, shrunk or freed, which
//! is what keeps the contract: an entry's address -- what `claim` hands out --
//! and its slot stay fixed while the table grows around them, so growing for a
//! new transfer never touches the bytes a live or held transfer's message
//! points at. A slot passes to another transfer only when its entry is released
//! (`in_use` cleared), which the driver does once the reply has arrived or the
//! transfer has been answered with a failure.
//!
//! The table does not obtain buffers: the driver acquires each chunk's buffer
//! and lends it to every disk driver before handing it to `grow`. That seam is
//! what keeps this file pure, so the contract is tested on the host
//! (tests/unit/test_partition_inflight.zig): staging one transfer must never
//! alter the bytes another live transfer's message points at.
const std = @import("std");

pub const Inflight = struct {
    /// The requesting client's endpoint, and the request id it will match a
    /// reply against. Both belong to the client, not to us.
    client: i32 = -1,
    client_request_id: i32 = 0,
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
    in_use: bool = false,
};

/// One downstream request buffer and the entries whose descriptor slots lie in
/// it, entry `i` at byte `i * desc_bytes`.
pub const Chunk = struct {
    buffer_id: i32,
    entries: []Inflight,
    next: ?*Chunk = null,
};

pub const Table = struct {
    /// Bytes one request descriptor takes: the stride between slots.
    desc_bytes: u32,
    first: ?*Chunk = null,
    last: ?*Chunk = null,
    /// Entries across every chunk, live or not.
    capacity: usize = 0,

    /// An empty table whose slots are `desc_bytes` apart. It holds nothing
    /// until the first `grow`.
    pub fn init(desc_bytes: u32) Table {
        return .{ .desc_bytes = desc_bytes };
    }

    /// Bytes the next chunk's buffer needs at least: room for as many entries
    /// as the table holds already, or for one in an empty table. Each growth
    /// therefore doubles the table, so the chunks a scan walks stay few however
    /// many transfers are in flight. A larger buffer is welcome; `grow` carves
    /// every whole slot it holds.
    pub fn nextChunkBytes(self: *const Table) u32 {
        const entries: u32 = @intCast(@max(self.capacity, 1));
        return entries * self.desc_bytes;
    }

    /// Add a chunk over `buffer_bytes` of downstream request buffer
    /// `buffer_id`, with one entry per whole descriptor slot in it. The caller
    /// has acquired the buffer and lent it to every disk driver, and keeps it
    /// for the life of the table. Fails only when `allocator` has no memory
    /// for the entries, or when the buffer cannot hold even one descriptor;
    /// the table is then unchanged and the buffer still the caller's.
    pub fn grow(self: *Table, allocator: std.mem.Allocator, buffer_id: i32, buffer_bytes: u32) error{ OutOfMemory, BufferTooSmall }!void {
        const count: usize = buffer_bytes / self.desc_bytes;
        if (count == 0) return error.BufferTooSmall;
        const chunk = try allocator.create(Chunk);
        errdefer allocator.destroy(chunk);
        const entries = try allocator.alloc(Inflight, count);
        for (entries, 0..) |*e, i| {
            e.* = .{ .req_buffer = buffer_id, .req_offset = self.desc_bytes * @as(u32, @intCast(i)) };
        }
        chunk.* = .{ .buffer_id = buffer_id, .entries = entries };
        if (self.last) |last| last.next = chunk else self.first = chunk;
        self.last = chunk;
        self.capacity += count;
    }

    /// Return every chunk's entries to `allocator`. The guest never calls it --
    /// the table lives as long as the driver -- and the buffers stay the
    /// caller's to release.
    pub fn deinit(self: *Table, allocator: std.mem.Allocator) void {
        var c = self.first;
        while (c) |chunk| {
            c = chunk.next;
            allocator.free(chunk.entries);
            allocator.destroy(chunk);
        }
        self.* = init(self.desc_bytes);
    }

    /// A free entry, or null when every entry is live and the table must
    /// `grow`. The entry is not reserved until the caller sets `in_use`, so an
    /// abandoned claim costs nothing. The caller assigns fields one by one
    /// rather than replacing the entry, which would reset its slot.
    pub fn claim(self: *Table) ?*Inflight {
        var it = self.iterator();
        while (it.next()) |e| {
            if (!e.in_use) return e;
        }
        return null;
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

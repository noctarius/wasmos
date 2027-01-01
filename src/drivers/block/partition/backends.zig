//! backends.zig — the backend endpoints a block client has lent its buffers to.
//!
//! A client lends each request and descriptor buffer to a backend PROCESS once,
//! not per device: a backend serving two disks answers both on one endpoint,
//! and a second borrow of the same buffer to it is refused ALREADY_BORROWED
//! (docs/architecture/12-dma-transfers.md). This table is what keeps the second
//! attempt from being made.
//!
//! A backend that ENDS takes its borrows with it: the kernel force-revokes every
//! borrow a context holds when it exits. Its entry must go too. A supervised
//! driver comes back on a NEW endpoint, which needs its own grant, and a table
//! that remembered every endpoint it ever lent to fills after a handful of
//! restarts and then lends to nothing -- every request the next instance reads
//! out of an unlent buffer fails.
//!
//! Pure and separate from the drivers so that contract is host-tested
//! (tests/unit/test_partition_backends.zig). The partition manager and the
//! volume manager both use it.

const std = @import("std");

pub const Note = enum {
    /// Newly recorded: the caller lends its buffers to this backend now.
    lend,
    /// Already lent to; nothing to do.
    known,
    /// The table could not grow to record it: the allocator refused. The
    /// caller cannot lend, and its requests to this backend fail.
    full,
};

/// One entry per live backend process, growing as backends arrive. Heap
/// exhaustion is the only refusal (#1278): a client serving more disks than a
/// fixed table held left every driver past it unlent, and each of its
/// transfers failed (#1321).
pub const Table = struct {
    gpa: std.mem.Allocator,
    endpoints: std.ArrayList(i32) = .empty,

    /// Record that `ep` serves a device this client talks to.
    pub fn note(self: *Table, ep: i32) Note {
        for (self.endpoints.items) |seen| {
            if (seen == ep) return .known;
        }
        self.endpoints.append(self.gpa, ep) catch return .full;
        return .lend;
    }

    /// Forget `ep`: the backend behind it ended or withdrew, and the next
    /// `note` of it lends again. Forgetting an endpoint never recorded is a
    /// no-op, so a repeated end -- a REMOVE and a hangup for the same
    /// process -- is harmless.
    pub fn forget(self: *Table, ep: i32) void {
        for (self.endpoints.items, 0..) |seen, i| {
            if (seen != ep) continue;
            _ = self.endpoints.swapRemove(i);
            return;
        }
    }

    /// Backends currently recorded.
    pub fn count(self: *const Table) usize {
        return self.endpoints.items.len;
    }

    pub fn deinit(self: *Table) void {
        self.endpoints.deinit(self.gpa);
    }
};

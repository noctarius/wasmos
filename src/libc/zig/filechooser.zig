//! filechooser.zig — client side of the system file chooser
//! (docs/architecture/20-graphics-framebuffer-and-compositor.md, "File
//! Chooser"; the C face is wasmos/filechooser_client.h).
//!
//! A request lives in a transfer buffer the CLIENT owns: `prepare` acquires
//! it, writes the descriptor (driver.FileChooserRequest) and its strings, and
//! lends it READ|WRITE to the service; `args` are FILECHOOSER_IPC_OPEN_REQ's
//! arguments. The service answers when the user has chosen or cancelled -- a
//! deferred reply that can take minutes -- so the request is sent as an intent
//! (or a future) and the caller returns to its loop. `result` reads the answer
//! and `release` gives the buffer back, which revokes the service's grant.
//! The service's endpoint is the name "filechooser" (a libui app finds it with
//! `Context.watchService`).
const driver = @import("driver.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

pub const FLAG_DIRECTORY = driver.FILECHOOSER_FLAG_DIRECTORY;

pub const Request = struct {
    bid: i32 = -1,
    size: u32 = 0,
    result_off: u32 = 0,
    result_cap: u32 = 0,

    /// Build a request for `service`: the dialog's `title`, `filters`
    /// (';'-separated name suffixes, "" for every file), the directory to
    /// `start` in ("" for the last one shown), FLAG_* `flags`, the caller's
    /// compositor window (`parent_window`, 0 for none) and room for
    /// `result_cap` bytes of paths. False when the buffer could not be
    /// acquired, written or lent; `release` undoes what was done.
    pub fn prepare(self: *Request, service: i32, title: []const u8, filters: []const u8, start: []const u8, flags: u32, parent_window: i32, result_cap: u32) bool {
        self.* = .{};
        const head: u32 = @sizeOf(driver.FileChooserRequest);
        const title_off = head;
        const filter_off = title_off + @as(u32, @intCast(title.len));
        const start_off = filter_off + @as(u32, @intCast(filters.len));
        const result_off = start_off + @as(u32, @intCast(start.len));
        self.size = result_off + result_cap;
        self.result_off = result_off;
        self.result_cap = result_cap;
        self.bid = driver.bufferAcquire(self.size) orelse return false;
        const desc = driver.FileChooserRequest{
            .flags = flags,
            .parent_window = @bitCast(parent_window),
            .title_off = title_off,
            .title_len = @intCast(title.len),
            .filter_off = filter_off,
            .filter_len = @intCast(filters.len),
            .start_off = start_off,
            .start_len = @intCast(start.len),
            .result_off = result_off,
            .result_cap = result_cap,
        };
        const raw: [*]const u8 = @ptrCast(&desc);
        if (!driver.bufferWrite(self.bid, raw[0..head], 0)) return false;
        if (title.len > 0 and !driver.bufferWrite(self.bid, title, title_off)) return false;
        if (filters.len > 0 and !driver.bufferWrite(self.bid, filters, filter_off)) return false;
        if (start.len > 0 and !driver.bufferWrite(self.bid, start, start_off)) return false;
        _ = driver.bufferBorrow(service, self.bid, driver.BUFFER_GRANT_READ | driver.BUFFER_GRANT_WRITE) orelse return false;
        return true;
    }

    /// FILECHOOSER_IPC_OPEN_REQ's arguments: buffer, offset, size.
    pub fn args(self: *const Request) [4]i32 {
        return .{ self.bid, 0, @intCast(self.size), 0 };
    }

    /// The answer: the path list copied into `out` (absolute paths, each
    /// NUL-terminated; iterate with `Paths`), or the packed
    /// WASMOS_ERR_FILECHOOSER_* code. A reply of another type is
    /// FILECHOOSER.BAD_REQUEST.
    pub fn result(self: *const Request, reply_type: i32, arg0: i32, bytes: i32, out: []u8) union(enum) { paths: []const u8, err: i32 } {
        if (reply_type == op.FILECHOOSER_IPC_ERROR) return .{ .err = if (arg0 < 0) arg0 else status.WASMOS_ERR_FILECHOOSER_BAD_REQUEST };
        if (reply_type != op.FILECHOOSER_IPC_RESP or bytes <= 0) return .{ .err = status.WASMOS_ERR_FILECHOOSER_BAD_REQUEST };
        const n: u32 = @intCast(bytes);
        if (n > self.result_cap or n > out.len) return .{ .err = status.WASMOS_ERR_FILECHOOSER_NO_ROOM };
        if (!driver.bufferReadBytes(self.bid, out[0..n], @intCast(self.result_off))) return .{ .err = status.WASMOS_ERR_FILECHOOSER_BAD_REQUEST };
        return .{ .paths = out[0..n] };
    }

    pub fn release(self: *Request) void {
        if (self.bid > 0) driver.bufferRelease(self.bid);
        self.bid = -1;
    }
};

/// The paths of a path list, in order.
pub const Paths = struct {
    list: []const u8,
    at: usize = 0,

    pub fn next(self: *Paths) ?[]const u8 {
        if (self.at >= self.list.len) return null;
        const start = self.at;
        while (self.at < self.list.len and self.list[self.at] != 0) self.at += 1;
        const path = self.list[start..self.at];
        self.at += 1;
        return path;
    }
};

//! The synchronous filesystem calls of the Zig binding (`wasmos.fs`,
//! src/libc/zig/wasmos.zig) on the build host, over the libsys fs layer's
//! synchronous fs client (src/libsys/wasm/fs_wasm.c) and the stub fs-manager
//! of tests/unit/fs_chan_host.c on chan_sim's simulated kernel, linked in as
//! C objects (unit_fs_layer.a, tests/unit/BUILD.py). The stub serves OPEN,
//! READ, WRITE, CLOSE and STAT over an in-memory file table and answers any
//! other request as a case scripts it (`fsh_answer_next`); it holds its
//! message queue full.
//!
//! Each case runs in a child process: the synchronous fs client (its endpoint,
//! its loop and the loop's channel) lives as long as the process does, and the
//! stub's kernel is reset per case.
//!
//! Regression: #653 -- every reply other than FS_IPC_RESP surfaced as
//! BadResponse, so a caller could not tell NOT_FOUND from NOT_DIR or a
//! protocol fault. A refused request fails with the error its packed code
//! names, a backend's own included; `FsBusy` is final.
//!
//! Regression: #1062 -- the binding sent each request as a message into
//! fs-manager's IPC queue, and a full queue refused it. Every call goes over
//! the fs channel of libc's private loop (docs/architecture/33-completion-
//! ports.md, "First User: fs-manager"): nothing reaches the full queue, and
//! nothing is yielded for.
const std = @import("std");
const wasmos = @import("wasmos");
const status = wasmos.status;

const FS_IPC_READ_REQ: u32 = 0x401;
const FS_IPC_STAT_REQ: u32 = 0x403;
const FS_IPC_SEEK_REQ: u32 = 0x405;
const FS_IPC_MKDIR_REQ: u32 = 0x408;
const FS_IPC_READDIR_REQ: u32 = 0x410;
const FS_IPC_SYMLINK_REQ: u32 = 0x416;
const FS_IPC_READLINK_REQ: u32 = 0x417;
const FS_PATH_NOFOLLOW: u32 = 0x20000;

/// fsh_file_t (tests/unit/fs_chan_host.h).
const FshFile = extern struct {
    name: [64]u8,
    data: ?[*]u8,
    size: u32,
    live: c_int,
};

extern fn fsh_reset() void;
extern fn fsh_endpoint() u32;
extern fn fsh_file_set(name: [*:0]const u8, data: ?*const anyopaque, size: u32) void;
extern fn fsh_file(name: [*:0]const u8) ?*const FshFile;
extern fn fsh_fail_next(status: i32) void;
extern fn fsh_end_on_request() void;
extern fn fsh_answer_next(r0: u32, r1: u32, r2: u32, r3: u32, result: ?*const anyopaque, length: u32) void;
extern var g_fsh_plain_sends: c_int;
extern var g_fsh_yields: c_int;
extern var g_fsh_requests: c_int;
extern var g_fsh_last_opcode: u32;
extern var g_fsh_last_length: u32;
extern var g_fsh_last_result_max: u32;
extern var g_fsh_last_payload: [4096]u8;

extern fn fork() c_int;
extern fn waitpid(pid: c_int, status: *c_int, options: c_int) c_int;
extern fn _exit(code: c_int) noreturn;

/// Run `case` in a child process on a fresh stub; the case passes when the
/// child exits 0.
fn inChild(comptime case: fn () anyerror!void) !void {
    const pid = fork();
    try std.testing.expect(pid >= 0);
    if (pid == 0) {
        fsh_reset();
        case() catch |e| {
            std.debug.print("case failed: {s}\n", .{@errorName(e)});
            _exit(1);
        };
        _exit(0);
    }
    var wait_status: c_int = -1;
    try std.testing.expectEqual(pid, waitpid(pid, &wait_status, 0));
    try std.testing.expectEqual(@as(c_int, 0), wait_status);
}

/// The fs-manager endpoint wasmos.zig names (`fs_endpoint`, a host call on a
/// guest) is the stub's.
export fn fs_endpoint() callconv(.c) i32 {
    return @intCast(fsh_endpoint());
}

fn lastPayload() []const u8 {
    return g_fsh_last_payload[0..g_fsh_last_length];
}

fn pathRecord(buf: []u8, path_len: u32, flags: u32, second_len: u32, tail: []const u8) []const u8 {
    std.mem.writeInt(u32, buf[0..4], path_len, .little);
    std.mem.writeInt(u32, buf[4..8], flags, .little);
    std.mem.writeInt(u32, buf[8..12], second_len, .little);
    std.mem.writeInt(u32, buf[12..16], 0, .little);
    @memcpy(buf[16 .. 16 + tail.len], tail);
    return buf[0 .. 16 + tail.len];
}

fn nothingReachedTheQueue() !void {
    try std.testing.expectEqual(@as(c_int, 0), g_fsh_plain_sends);
    try std.testing.expectEqual(@as(c_int, 0), g_fsh_yields);
}

var content: [150 * 1024]u8 = undefined;
var got: [150 * 1024 + 1]u8 = undefined;

test "an error completion surfaces as the error its code names" {
    try inChild(struct {
        fn run() !void {
            fsh_fail_next(status.WASMOS_ERR_FS_NOT_FOUND);
            try std.testing.expectError(error.FsNotFound, wasmos.fs.mkdir("/a"));
            var buf: [32]u8 = undefined;
            try std.testing.expectEqual(FS_IPC_MKDIR_REQ, g_fsh_last_opcode);
            try std.testing.expectEqualSlices(u8, pathRecord(&buf, 2, 0, 0, "/a"), lastPayload());
            try nothingReachedTheQueue();
        }
    }.run);
}

test "a code of another domain surfaces as the error it names" {
    try inChild(struct {
        fn run() !void {
            // A backend's own code, relayed by fs-manager unchanged (sysfs).
            fsh_fail_next(status.WASMOS_ERR_HRNG_NOT_READY);
            try std.testing.expectError(error.HrngNotReady, wasmos.fs.mkdir("/a"));
        }
    }.run);
}

test "BUSY is final: one request, no yield" {
    try inChild(struct {
        fn run() !void {
            fsh_fail_next(status.WASMOS_ERR_FS_BUSY);
            try std.testing.expectError(error.FsBusy, wasmos.fs.mkdir("/a"));
            try std.testing.expectEqual(@as(c_int, 1), g_fsh_requests);
            try nothingReachedTheQueue();
        }
    }.run);
}

test "files are written and read over the channel" {
    try inChild(struct {
        fn run() !void {
            for (&content, 0..) |*b, i| b.* = @truncate(i * 7 + (i >> 8));
            // A small write rides in its request, a large one goes through
            // the loop's write buffer.
            const out = try wasmos.fs.create("/out");
            try std.testing.expectEqual(@as(usize, 100), try out.write(content[0..100]));
            try std.testing.expectEqual(content.len - 100, try out.write(content[100..]));
            try out.close();
            const f = fsh_file("/out") orelse return error.NoFile;
            try std.testing.expectEqualSlices(u8, &content, f.data.?[0..f.size]);

            // Reads inline, from a slice of the result buffer, and through
            // the read buffer, each continuing where the last stopped.
            const in = try wasmos.fs.openRead("/out");
            try std.testing.expectEqual(@as(usize, 200), try in.read(got[0..200]));
            try std.testing.expectEqual(@as(usize, 3000), try in.read(got[200..3200]));
            try std.testing.expectEqual(content.len - 3200, try in.read(got[3200..]));
            try std.testing.expectEqualSlices(u8, &content, got[0..content.len]);
            try std.testing.expectEqual(@as(usize, 0), try in.read(got[0..]));
            try in.close();

            const st = try wasmos.fs.stat("/out");
            try std.testing.expectEqual(@as(u32, content.len), st.size);
            try std.testing.expectEqual(wasmos.S_IFREG, st.mode);
            try std.testing.expectError(error.FsNotFound, wasmos.fs.stat("/missing"));
            try nothingReachedTheQueue();
        }
    }.run);
}

test "a read asks for what its buffer holds" {
    try inChild(struct {
        fn run() !void {
            fsh_file_set("/data", "0123456789", 10);
            const f = try wasmos.fs.openRead("/data");
            var buf: [64]u8 = undefined;
            try std.testing.expectEqual(@as(usize, 10), try f.read(&buf));
            try std.testing.expectEqual(FS_IPC_READ_REQ, g_fsh_last_opcode);
            try std.testing.expectEqual(@as(u32, 64), g_fsh_last_result_max);
        }
    }.run);
}

test "seek carries its offset and whence and returns the new position" {
    try inChild(struct {
        fn run() !void {
            fsh_file_set("/data", "0123456789", 10);
            const f = try wasmos.fs.openRead("/data");
            fsh_answer_next(42, 0, 0, 0, null, 0);
            try std.testing.expectEqual(@as(i32, 42), try f.seek(10, wasmos.SEEK_CUR));
            try std.testing.expectEqual(FS_IPC_SEEK_REQ, g_fsh_last_opcode);
            const p = lastPayload();
            try std.testing.expectEqual(@as(usize, 16), p.len);
            try std.testing.expectEqual(@as(u32, @intCast(f.fd)), std.mem.readInt(u32, p[0..4], .little));
            try std.testing.expectEqual(@as(u32, 10), std.mem.readInt(u32, p[4..8], .little));
            try std.testing.expectEqual(@as(u32, wasmos.SEEK_CUR), std.mem.readInt(u32, p[8..12], .little));
        }
    }.run);
}

test "symlink and lstat carry their records" {
    try inChild(struct {
        fn run() !void {
            var buf: [64]u8 = undefined;
            fsh_answer_next(0, 0, 0, 0, null, 0);
            try wasmos.fs.symlink("/target", "/l");
            try std.testing.expectEqual(FS_IPC_SYMLINK_REQ, g_fsh_last_opcode);
            try std.testing.expectEqualSlices(u8, pathRecord(&buf, 2, 0, 7, "/l\x00/target"), lastPayload());

            fsh_answer_next(7, wasmos.S_IFLNK | 0o777, 0, 0, null, 0);
            const st = try wasmos.fs.lstat("/l");
            try std.testing.expectEqual(@as(u32, 7), st.size);
            try std.testing.expectEqual(wasmos.S_IFLNK, st.mode);
            try std.testing.expectEqual(FS_IPC_STAT_REQ, g_fsh_last_opcode);
            try std.testing.expectEqualSlices(u8, pathRecord(&buf, 2, FS_PATH_NOFOLLOW, 0, "/l"), lastPayload());
        }
    }.run);
}

test "readLink asks for the whole target and truncates it" {
    try inChild(struct {
        fn run() !void {
            fsh_answer_next(7, 0, 0, 0, "/target", 7);
            var buf: [4]u8 = undefined;
            try std.testing.expectEqual(@as(usize, 4), try wasmos.fs.readLink("/l", &buf));
            try std.testing.expectEqualSlices(u8, "/tar", &buf);
            try std.testing.expectEqual(FS_IPC_READLINK_REQ, g_fsh_last_opcode);
            try std.testing.expectEqual(@as(u32, 1024), g_fsh_last_result_max);
        }
    }.run);
}

test "readDir follows the cursor" {
    try inChild(struct {
        fn run() !void {
            fsh_answer_next(0, 7, 2, 9, "a\nbin/\n", 7);
            fsh_answer_next(0, 4, 1, 0, "c/@\n", 4);
            var listing: [64]u8 = @splat(0xFF);
            try std.testing.expectEqual(@as(usize, 11), try wasmos.fs.readDir(&listing));
            try std.testing.expectEqualSlices(u8, "a\nbin/\nc/@\n\x00", listing[0..12]);
            try std.testing.expectEqual(FS_IPC_READDIR_REQ, g_fsh_last_opcode);
            const p = lastPayload();
            try std.testing.expectEqual(@as(usize, 8), p.len);
            try std.testing.expectEqual(@as(u32, 9), std.mem.readInt(u32, p[0..4], .little));
            try std.testing.expectEqual(@as(u32, 63 - 7), g_fsh_last_result_max);
        }
    }.run);
}

test "readDir longer than the buffer keeps the lines that fit" {
    try inChild(struct {
        fn run() !void {
            // The backend refuses the chunk that takes not even the next
            // line FS_SPAN_TOO_SMALL (wasmos/fs_listing.h), which ends the
            // listing; a buffer that takes no line is the refusal.
            fsh_file_set("alpha", null, 0);
            fsh_file_set("bravo", null, 0);
            fsh_file_set("charlie", null, 0);
            var listing: [16]u8 = @splat(0xFF);
            try std.testing.expectEqual(@as(usize, 12), try wasmos.fs.readDir(&listing));
            try std.testing.expectEqualSlices(u8, "alpha\nbravo\n\x00", listing[0..13]);
            var all: [64]u8 = undefined;
            try std.testing.expectEqual(@as(usize, 20), try wasmos.fs.readDir(&all));
            var tiny: [4]u8 = undefined;
            try std.testing.expectError(error.FsSpanTooSmall, wasmos.fs.readDir(&tiny));
        }
    }.run);
}

test "an fs-manager that ends fails the call PeerGone" {
    try inChild(struct {
        fn run() !void {
            fsh_end_on_request();
            try std.testing.expectError(error.PeerGone, wasmos.fs.stat("/data"));
        }
    }.run);
}

//! dylink_zig - a Zig main module that takes the service runtime from
//! libsys.wlp and its heap from libc.wlp (docs/architecture/41-dynamic-libraries.md,
//! "Consumers in Other Languages"). It is a fixed-layout main module: the
//! libraries are placed in its library region, between its shadow stack and its
//! data.
//!
//! The runtime in libsys.wlp resumes a task and dispatches a continuation whose
//! functions are in this module, through the link set's table. libc.wlp's
//! allocator hands out a block of this module's heap, at or above the
//! __heap_base it was linked with, so above all of its data and bss, and the
//! module fills it without touching its own initialised data.
const wasmos = @import("wasmos.zig");
const coroutine = wasmos.coroutine;

extern fn malloc(size: usize) ?[*]u8;
extern fn free(ptr: ?[*]u8) void;
/// The linker's end of this module's data and bss: where its heap starts.
extern var __heap_base: u8;

/// Initialised data of this module; libc.wlp's heap starts above it.
var canary = [4]u32{ 0x12345678, 0x9abcdef0, 0x0f1e2d3c, 0x4b5a6978 };

/// Larger than the library region, so a heap placed below this module's data
/// would reach it.
const block_size: usize = 384 * 1024;

fn countToThree(user: ?*anyopaque, out: *usize) callconv(.c) i32 {
    const steps: *u32 = @ptrCast(@alignCast(user.?));
    steps.* += 1;
    if (steps.* < 3) return coroutine.TaskResult.yielded;
    out.* = 7;
    return coroutine.TaskResult.complete;
}

fn timesSix(user: ?*anyopaque, value: usize, out: *usize) callconv(.c) i32 {
    _ = user;
    out.* = value * 6;
    return 0;
}

fn heapLeavesDataIntact() bool {
    const block = malloc(block_size) orelse return false;
    defer free(block);
    if (@intFromPtr(block) < @intFromPtr(&__heap_base)) return false;
    @memset(block[0..block_size], 0xa5);
    const seen: *volatile [4]u32 = &canary;
    return seen[0] == 0x12345678 and seen[1] == 0x9abcdef0 and
        seen[2] == 0x0f1e2d3c and seen[3] == 0x4b5a6978;
}

pub fn main() u8 {
    var runtime: coroutine.Runtime = .{};
    var task: coroutine.Coroutine = .{};
    var then: coroutine.Continuation = .{};
    var steps: u32 = 0;
    runtime.init();
    const done = task.start(&runtime, countToThree, &steps) orelse return 1;
    const product = done.then(&runtime, &then, timesSix, null, null) orelse return 1;
    _ = runtime.run();
    const value: usize = switch (product.poll() orelse {
        _ = wasmos.stdlib.println("dylink_zig: not settled", .{}) catch {};
        return 1;
    }) {
        .ready => |v| v,
        .failed => 0,
    };
    const heap = if (heapLeavesDataIntact()) "ok" else "clobbered";
    _ = wasmos.stdlib.println("dylink_zig: {d} {d} heap {s}", .{ steps, value, heap }) catch {};
    return 0;
}

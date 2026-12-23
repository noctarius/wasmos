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
//!
//! It takes CBOR and vector images from libcbor.wlp and libvg.wlp as well,
//! through the SDK's bindings: a map written with libcbor's writer reads back
//! by key, and an 8x4 SVG rectangle measures 8 x 4 and rasterizes opaque red.
const wasmos = @import("wasmos.zig");
const coroutine = wasmos.coroutine;
const cbor = @import("libcbor.zig");
const vg = @import("libvg.zig");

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

/// The values read back from the CBOR map, and the first failing call's code.
const CborResult = struct { rc: i32 = 0, n: u64 = 0, text: [8]u8 = @splat(0), len: u32 = 0 };

/// Writes {"n": 42, "s": "hi"} and reads both values back by key.
fn cborRoundTrip() CborResult {
    var out: CborResult = .{};
    var writer: ?*cbor.Writer = null;
    var reader: ?*cbor.Reader = null;
    defer cbor.wasmos_cbor_reader_free(reader);
    defer cbor.wasmos_cbor_writer_free(writer);
    out.rc = cbor.wasmos_cbor_writer_new(&writer);
    if (out.rc != 0) return out;
    const w = writer.?;
    const steps = [_]i32{
        cbor.wasmos_cbor_writer_begin_map(w, 2),
        cbor.wasmos_cbor_writer_put_text(w, "n", 1),
        cbor.wasmos_cbor_writer_put_uint(w, 42),
        cbor.wasmos_cbor_writer_put_text(w, "s", 1),
        cbor.wasmos_cbor_writer_put_text(w, "hi", 2),
        cbor.wasmos_cbor_writer_end(w),
    };
    for (steps) |rc| if (rc != 0) {
        out.rc = rc;
        return out;
    };
    const bytes = cbor.writerBytes(w);
    out.rc = cbor.wasmos_cbor_reader_new(bytes.ptr, @intCast(bytes.len), &reader);
    if (out.rc != 0) return out;
    const r = reader.?;
    if (out.rc == 0) out.rc = cbor.wasmos_cbor_reader_enter(r);
    if (out.rc == 0) out.rc = cbor.wasmos_cbor_reader_find(r, "s", 1);
    if (out.rc == 0) out.rc = cbor.wasmos_cbor_reader_get_text(r, &out.text, out.text.len, &out.len);
    if (out.rc == 0) out.rc = cbor.wasmos_cbor_reader_find(r, "n", 1);
    if (out.rc == 0) out.rc = cbor.wasmos_cbor_reader_get_uint(r, &out.n);
    if (out.rc == 0) out.rc = cbor.wasmos_cbor_reader_leave(r);
    return out;
}

/// An 8 x 4 opaque red rectangle.
const rectangle_svg = "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='4'>" ++
    "<rect width='8' height='4' fill='#ff0000'/></svg>";

/// The rectangle's size, its raster's pixel (2, 1), and the first failing
/// call's code.
const VgResult = struct { rc: i32 = 0, w: f32 = 0, h: f32 = 0, red: u8 = 0, alpha: u8 = 0 };

fn vgRectangle() VgResult {
    var out: VgResult = .{};
    var rgba: [8 * 4 * 4]u8 = @splat(0);
    var image: ?*vg.Image = null;
    defer vg.wasmos_vg_free(image);
    out.rc = vg.wasmos_vg_parse_svg(rectangle_svg, rectangle_svg.len, &image);
    if (out.rc == 0) out.rc = vg.wasmos_vg_size(image.?, &out.w, &out.h);
    if (out.rc == 0) out.rc = vg.wasmos_vg_rasterize(image.?, 8, 4, &rgba, 8 * 4);
    out.red = rgba[(1 * 8 + 2) * 4];
    out.alpha = rgba[(1 * 8 + 2) * 4 + 3];
    return out;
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
    const c = cborRoundTrip();
    const v = vgRectangle();
    _ = wasmos.stdlib.println("dylink_zig: cbor {d} {d} {s} vg {d} {d} {d} {d} {d}", .{
        c.rc,
        c.n,
        c.text[0..c.len],
        v.rc,
        @as(i32, @intFromFloat(v.w)),
        @as(i32, @intFromFloat(v.h)),
        v.red,
        v.alpha,
    }) catch {};
    return 0;
}

//! font_service - the TrueType rasteriser service ("font"), written in Zig.
//!
//! Wraps the vendored stb_truetype over an IPC surface.  It is purely reactive:
//! every request lands on its one endpoint, it originates nothing, and it blocks
//! rather than polls when idle.
//!
//! Object model.  A *font* is a TTF blob loaded once at startup from the
//! filesystem, one per entry of BUILTIN_FONTS, named by the FONT_ID_*
//! selectors in font_ipc.h.  A *handle* is a (font, pixel size) pair a client
//! opens; every later request names a handle, and only the endpoint that opened
//! a handle may use it (WASMOS_ERR_FONT_PERMISSION otherwise).  Handles are not
//! closed explicitly and the table is not reclaimed on client exit, so a client
//! that repeatedly reopens will eventually get WASMOS_ERR_FONT_BUSY.
//!
//! IPC surface.  Every reply is FONT_IPC_RESP with arg0 = WASMOS_ERR_NONE, or
//! FONT_IPC_ERROR with arg0 = a negative packed WASMOS_ERR_FONT_* code; a request
//! with request_id 0 is never answered.  Pixel-size and dimension pairs travel
//! packed two-per-word, first value in the LOW 16 bits:
//!
//!   FONT_IPC_OPEN_FONT_REQ    arg0=FONT_ID_*, arg1=pixel size (1..256).
//!                             reply arg1=handle_id.
//!   FONT_IPC_GET_METRICS_REQ  arg0=handle_id.
//!                             reply arg1=ascent, arg2=descent, arg3=line gap,
//!                             each an int32 already scaled from font units to
//!                             the handle's pixel size (so they are pixels, and
//!                             carry the font's own sign convention).
//!   FONT_IPC_MEASURE_GLYPH_REQ  and FONT_IPC_RASTER_GLYPH_INTO_REQ both carry a
//!                             request DESCRIPTOR in a transfer buffer the
//!                             CALLER owns: arg0=buffer_id, arg1=byte_offset,
//!                             arg2=size, arg3=borrow_id, with the UTF-8 run
//!                             following font_raster_request_t in that same
//!                             buffer.  Six independent values do not fit the
//!                             four opcode words, and the caller owning the
//!                             buffer is the transfer-buffer rule: a server
//!                             cannot own a buffer it hands to a client.
//!                             MEASURE reads only the run and leaves the mask
//!                             fields zero; reply arg1=(w | h<<16),
//!                             arg2=(x0 | y0<<16), arg3=total advance.
//!                             RASTER_INTO additionally names a second
//!                             caller-owned buffer, lent WRITE, in the
//!                             descriptor's mask_buffer_id/mask_borrow_id, and
//!                             rasterises the whole run into it (8-bit coverage,
//!                             stride = width), replying with the same three
//!                             words as MEASURE.  The caller must size that
//!                             buffer from a prior measure; a run
//!                             that measures empty replies success without
//!                             writing.
//!
//! Text is UTF-8 and is decoded per codepoint; an undecodable byte does not fail
//! the request.
const c = @cImport({
    @cInclude("font_service_imports.h");
});
const sys = @import("libsys");

// Native-ABI return codes and the "no endpoint" sentinel, mirroring the C side.
const IPC_OK: i32 = 0;
const IPC_EMPTY: i32 = 1;
const IPC_ENDPOINT_NONE: u32 = 0xFFFF_FFFF;
// Seed for request ids this service originates (font-file reads at startup), and
// the base for the event loop's own id range.  Distinct per service so a stray
// reply is attributable to its originator.
const REQ_BASE: u32 = 0xA000;
// Bytes requested per FS_IPC_READ while loading a font. A chunk size, not a
// limit: a font is read in as many chunks as its size takes, into a buffer sized
// from its STAT (at most the kernel's per-object transfer-buffer bound).
const FONT_READ_CHUNK: usize = 256 * 1024;
// Reply-wait budget for a synchronous ipc_call: block on the reply endpoint for
// up to IPC_CALL_WAIT_MS per empty wait and give up after
// IPC_CALL_MAX_EMPTY_WAITS of them (200 x 50 ms = ~10 s), so a lost reply cannot
// hang the call forever.
const IPC_CALL_WAIT_MS: u32 = 50;
const IPC_CALL_MAX_EMPTY_WAITS: u32 = 200;
// The faces the service loads at startup, one per FONT_ID_* selector in
// font_ipc.h; the build generates every file (scripts/fetch_fonts.py). g_fonts
// has one slot per entry, so a face is added here and nowhere else.
const builtin_font_t = struct {
    path: []const u8,
    font_id: u32,
    label: []const u8,
};
const BUILTIN_FONTS = [_]builtin_font_t{
    .{ .path = "/boot/system/fonts/roboto.ttf", .font_id = c.FONT_ID_ROBOTO, .label = "roboto" },
    .{ .path = "/boot/system/fonts/roboto_mono.ttf", .font_id = c.FONT_ID_ROBOTO_MONO, .label = "roboto-mono" },
    .{ .path = "/boot/system/fonts/roboto_serif.ttf", .font_id = c.FONT_ID_NOTO_SERIF, .label = "roboto-serif" },
    .{ .path = "/boot/system/fonts/icons.ttf", .font_id = c.FONT_ID_ICONS, .label = "icons" },
};
// Open (font, pixel size) handles across all clients.  There is no close
// operation and handles are not reclaimed when a client exits, so exhausting
// this answers WASMOS_ERR_FONT_BUSY for the rest of the service's life.
const MAX_HANDLES: usize = 16;
// Largest single-glyph coverage bitmap, in bytes (width * height, 1 byte per
// pixel).  A glyph whose box exceeds it is refused with WASMOS_ERR_FONT_IO
// rather than clipped — at the sizes used for window titles and console text
// this is not reachable.  It also sizes the on-stack scratch the text-run
// rasteriser blits each glyph through.
const RASTER_SCRATCH_BYTES: usize = 4096;
// Set once the raster arena has been reported exhausted (handle_raster_text_into).
var g_arena_exhaustion_reported: bool = false;

const font_handle_t = struct {
    in_use: bool = false,
    owner_endpoint: u32 = IPC_ENDPOINT_NONE,
    handle_id: u32 = 0,
    font_id: u32 = 0,
    px_size: u32 = 0,
};

const loaded_font_t = struct {
    available: bool = false,
    font_id: u32 = 0,
    buffer_id: u32 = 0,
    ptr: ?[*]const u8 = null,
    len: usize = 0,
    font_info: c.stbtt_fontinfo = undefined,
    font_info_ready: bool = false,
    units_per_em: u16 = 0,
    ascent: i16 = 0,
    descent: i16 = 0,
    line_gap: i16 = 0,
};

// Liveness backstop for the idle block in the main loop; requests wake it
// immediately, so this only caps how long it sleeps with nothing to do.
const FONT_IDLE_WAIT_MS: u32 = 1000;

var g_api: ?*c.wasmos_driver_api_t = null;
var g_proc_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_font_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_fs_endpoint: u32 = IPC_ENDPOINT_NONE;
var g_req_id: u32 = REQ_BASE;
var g_next_handle_id: u32 = 1;
var g_fonts: [BUILTIN_FONTS.len]loaded_font_t = [_]loaded_font_t{.{}} ** BUILTIN_FONTS.len;
var g_handles: [MAX_HANDLES]font_handle_t = [_]font_handle_t{.{}} ** MAX_HANDLES;
var g_ipc_loop: sys.NativeEventLoop = undefined;

fn api() *c.wasmos_driver_api_t {
    return g_api.?;
}

fn ctxId() u32 {
    return api().sched_current_pid.?();
}

fn logMsg(msg: []const u8) void {
    _ = api().console_write.?(msg.ptr, @intCast(msg.len));
}

fn logHex32(prefix: []const u8, v: u32) void {
    var buf: [96]u8 = undefined;
    var hx: [16]u8 = undefined;
    var n: usize = 0;
    var i: usize = 0;
    while (i < prefix.len and n < buf.len) : (i += 1) {
        buf[n] = prefix[i];
        n += 1;
    }
    const hex_len = sys.hexU32(v, hx[0..]);
    if (hex_len == 0 or n + hex_len + 1 >= buf.len) return;
    i = 0;
    while (i < hex_len and n < buf.len) : (i += 1) {
        buf[n] = hx[i];
        n += 1;
    }
    buf[n] = '\n';
    n += 1;
    _ = api().console_write.?(buf[0..n].ptr, @intCast(n));
}

fn svc_register(name: []const u8, request_id: u32) i32 {
    return sys.svcRegister(
        api(),
        g_proc_endpoint,
        g_font_endpoint,
        name,
        request_id,
    );
}

fn svc_lookup(name: []const u8, request_id: u32) i32 {
    return sys.svcLookup(
        api(),
        g_proc_endpoint,
        g_font_endpoint,
        name,
        request_id,
    );
}

// TODO: a synchronous request/reply. The startup font reads (STAT and
// READ_PATH to fs-manager) block here, so the service answers nothing until
// they finish; their removal is tracked in docs/TASKS.md (synchronous
// request/reply call sites, Zig / Rust / Go).
fn ipc_call(destination: u32, request_id: u32, msg_type: u32, arg0: u32, arg1: u32, arg2: u32, arg3: u32, out: *c.nd_ipc_message_t) i32 {
    const cb_store = struct {
        fn onResolve(user: ?*anyopaque, msg_raw: ?*const anyopaque) callconv(.c) void {
            const state: *struct { done: bool, resp: c.nd_ipc_message_t } = @ptrCast(@alignCast(user.?));
            const msg: *const c.nd_ipc_message_t = @ptrCast(@alignCast(msg_raw.?));
            state.done = true;
            state.resp = msg.*;
        }
    }.onResolve;
    var state = struct { done: bool, resp: c.nd_ipc_message_t }{ .done = false, .resp = undefined };
    if (sys.intentSendWithRequestId(&g_ipc_loop, destination, g_font_endpoint, request_id, msg_type, arg0, arg1, arg2, arg3, cb_store, @ptrCast(&state)) != 0) {
        return -1;
    }
    var empty_polls: u32 = 0;
    while (!state.done) {
        const handled = sys.eventLoopPoll(&g_ipc_loop, 8);
        if (handled < 0) {
            sys.intentCancel(&g_ipc_loop, request_id);
            return -1;
        }
        if (handled == 0) {
            if (empty_polls >= IPC_CALL_MAX_EMPTY_WAITS) {
                sys.intentCancel(&g_ipc_loop, request_id);
                return -1;
            }
            empty_polls +%= 1;
            // Block on the reply endpoint instead of yield-spinning: the CPU
            // reaches idle/hlt until the reply (or another message) arrives,
            // then the poll above dispatches it.
            _ = api().ipc_wait.?(ctxId(), g_font_endpoint, IPC_CALL_WAIT_MS);
        }
    }
    out.* = state.resp;
    return 0;
}

const FS_GRANT_RW: u32 = c.ND_BUFFER_BORROW_READ | c.ND_BUFFER_BORROW_WRITE;

// Owner-push FS path op: own a transfer buffer sized `cap`,
// write the NUL-terminated `path` at offset 0, grant fs-manager `flags` over it,
// and send `msg_type` with arg0=path_len, arg2=buffer_id, arg3=grant. fs-manager
// reads the path via its grant, reborrows to the backend; for reads the backend
// writes the reply payload into the same buffer. `flags` is least-privilege per
// op: READ for path-only ops (STAT), R|W for reads (path in + blob out). On
// FS_IPC_RESP the payload (if any) is copied into `out_blob` before the buffer
// is released (release cascade-revokes the grant). Returns reply.arg0 (>=0) or -1.
fn fs_path_op(msg_type: u32, path: []const u8, cap: usize, flags: u32, out_blob: ?[]u8) i32 {
    if (g_fs_endpoint == IPC_ENDPOINT_NONE or path.len == 0 or path.len + 1 > cap) {
        return -1;
    }
    var bid: u32 = 0;
    const raw = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_XFER, @intCast(cap), &bid);
    if (raw == null or bid == 0) {
        return -1;
    }
    const buf: [*]u8 = @ptrCast(@alignCast(raw.?));
    sys.byteCopy(buf, path.ptr, path.len);
    buf[path.len] = 0;

    const b1 = api().xfer_buffer_borrow.?(g_fs_endpoint, bid, flags);
    if (b1 < 0) {
        _ = api().xfer_buffer_release.?(bid);
        return -1;
    }

    var reply: c.nd_ipc_message_t = undefined;
    const req = g_req_id;
    g_req_id +%= 1;
    const rc = ipc_call(g_fs_endpoint, req, msg_type, @intCast(path.len), 0, bid, @bitCast(b1), &reply);
    var result: i32 = -1;
    if (rc == 0 and reply.type == c.FS_IPC_RESP) {
        result = @bitCast(reply.arg0);
        if (out_blob) |dst| {
            if (result > 0) {
                var n: usize = @intCast(result);
                if (n > dst.len) n = dst.len;
                sys.byteCopy(dst.ptr, buf, n);
            }
        }
    }
    _ = api().xfer_buffer_release.?(bid);
    return result;
}

fn parse_ttf_metrics(f: *loaded_font_t) bool {
    if (f.ptr == null or f.len < 12) return false;
    const data: []const u8 = f.ptr.?[0..f.len];

    const head_off = sys.findTable(data, .{ 'h', 'e', 'a', 'd' }) orelse return false;
    const hhea_off = sys.findTable(data, .{ 'h', 'h', 'e', 'a' }) orelse return false;

    const upem = sys.beU16(data, head_off + 18) orelse return false;
    const asc = sys.beI16(data, hhea_off + 4) orelse return false;
    const desc = sys.beI16(data, hhea_off + 6) orelse return false;
    const gap = sys.beI16(data, hhea_off + 8) orelse return false;

    if (upem == 0) return false;
    f.units_per_em = upem;
    f.ascent = asc;
    f.descent = desc;
    f.line_gap = gap;
    return true;
}

fn log_path_issue(prefix: []const u8, path: []const u8) void {
    logMsg(prefix);
    logMsg(path);
    logMsg("\n");
}

fn stat_path_size(path: []const u8, out_size: *usize) bool {
    // R|W required even for STAT: fs-manager rewrites the mount-stripped path back
    // into the client buffer in place (route_root_path_request), so the grantee
    // needs WRITE. (A cleaner fs-manager that used its own scratch would let STAT
    // be READ-only; that's a separate fs-manager cleanup.)
    const size_i32 = fs_path_op(c.FS_IPC_STAT_REQ, path, path.len + 1, FS_GRANT_RW, null);
    if (size_i32 <= 0) {
        log_path_issue("[font] stat failed: ", path);
        return false;
    }
    out_size.* = @intCast(size_i32);
    return true;
}

// Load a font file into an OWNED xfer buffer sized from its STAT: OPEN it, READ
// it chunk by chunk through a second, smaller buffer lent to fs-manager R|W (one
// grant reused across the loop, doc 18 "Transfer-Buffer Borrow Semantics"),
// copy each chunk into place, then CLOSE it. The font buffer is never lent; it
// is parsed in place and held owned for the font's lifetime (general physical
// pool, not the sub-64 MiB WARP low zone). A file that ends before its STAT
// size is refused rather than loaded truncated. Returns the owned buffer_id +
// mapped pointer + length.
fn read_font_file(path: []const u8, out_buffer_id: *u32, out_ptr: *[*]u8, out_len: *usize) i32 {
    if (g_fs_endpoint == IPC_ENDPOINT_NONE or path.len == 0) return -1;
    var file_size: usize = 0;
    if (!stat_path_size(path, &file_size)) {
        return -1;
    }

    var font_bid: u32 = 0;
    const font_raw = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_XFER, @intCast(file_size), &font_bid);
    if (font_raw == null or font_bid == 0) {
        log_path_issue("[font] no buffer for: ", path);
        return -1;
    }
    const font_buf: [*]u8 = @ptrCast(@alignCast(font_raw.?));

    const chunk: usize = @min(file_size, FONT_READ_CHUNK);
    var chunk_bid: u32 = 0;
    const chunk_raw = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_XFER, @intCast(@max(chunk, path.len + 1)), &chunk_bid);
    if (chunk_raw == null or chunk_bid == 0) {
        _ = api().xfer_buffer_release.?(font_bid);
        return -1;
    }
    const chunk_buf: [*]u8 = @ptrCast(@alignCast(chunk_raw.?));
    sys.byteCopy(chunk_buf, path.ptr, path.len);
    chunk_buf[path.len] = 0;

    var total: usize = 0;
    const b1 = api().xfer_buffer_borrow.?(g_fs_endpoint, chunk_bid, FS_GRANT_RW);
    if (b1 >= 0) {
        var reply: c.nd_ipc_message_t = undefined;
        var req = g_req_id;
        g_req_id +%= 1;
        const open_rc = ipc_call(g_fs_endpoint, req, c.FS_IPC_OPEN_REQ, @intCast(path.len), c.O_RDONLY, chunk_bid, @bitCast(b1), &reply);
        const fd: i32 = @bitCast(reply.arg0);
        if (open_rc == 0 and reply.type == c.FS_IPC_RESP and fd >= 0) {
            while (total < file_size) {
                const want: usize = @min(chunk, file_size - total);
                req = g_req_id;
                g_req_id +%= 1;
                const rc = ipc_call(g_fs_endpoint, req, c.FS_IPC_READ_REQ, @bitCast(fd), @intCast(want), chunk_bid, @bitCast(b1), &reply);
                const got: i32 = @bitCast(reply.arg0);
                if (rc != 0 or reply.type != c.FS_IPC_RESP or got <= 0) break;
                const n: usize = @min(@as(usize, @intCast(got)), want);
                sys.byteCopy(font_buf + total, chunk_buf, n);
                total += n;
            }
            req = g_req_id;
            g_req_id +%= 1;
            _ = ipc_call(g_fs_endpoint, req, c.FS_IPC_CLOSE_REQ, @bitCast(fd), 0, 0, 0, &reply);
        }
    }
    // Releasing the chunk buffer revokes fs-manager's grant with it.
    _ = api().xfer_buffer_release.?(chunk_bid);

    if (total != file_size) {
        _ = api().xfer_buffer_release.?(font_bid);
        log_path_issue("[font] read failed: ", path);
        return -1;
    }
    out_buffer_id.* = font_bid;
    out_ptr.* = font_buf;
    out_len.* = file_size;
    return 0;
}

fn font_slot_by_id(font_id: u32) ?usize {
    var i: usize = 0;
    while (i < g_fonts.len) : (i += 1) {
        if (g_fonts[i].available and g_fonts[i].font_id == font_id) return i;
    }
    return null;
}

fn handle_slot_by_id(handle_id: u32) ?usize {
    var i: usize = 0;
    while (i < g_handles.len) : (i += 1) {
        if (g_handles[i].in_use and g_handles[i].handle_id == handle_id) return i;
    }
    return null;
}

fn scaled_i16(v: i16, px: u32, upem: u16) i32 {
    const num: i64 = @as(i64, v) * @as(i64, @intCast(px));
    return @intCast(@divTrunc(num, @as(i64, upem)));
}

fn scaled_i32(v: i32, px: u32, upem: u16) i32 {
    const num: i64 = @as(i64, v) * @as(i64, @intCast(px));
    return @intCast(@divTrunc(num, @as(i64, upem)));
}

fn clamp_i32(v: i32, lo: i32, hi: i32) i32 {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

const text_metrics_t = struct {
    width: i32 = 0,
    height: i32 = 0,
    x0: i32 = 0,
    y0: i32 = 0,
    advance_x: i32 = 0,
};

// UTF-8 decoder adapted from the minimal DFA approach by Bjoern Hoehrmann:
// https://bjoern.hoehrmann.de/utf-8/decoder/dfa/
fn utf8_decode_next(text_ptr: [*]const u8, text_n: usize, idx: *usize, out_cp: *u32) bool {
    if (idx.* >= text_n) return false;
    const b0 = text_ptr[idx.*];
    if (b0 == 0) return false;
    if (b0 < 0x80) {
        out_cp.* = b0;
        idx.* += 1;
        return true;
    }
    if ((b0 & 0xE0) == 0xC0 and idx.* + 1 < text_n) {
        const b1 = text_ptr[idx.* + 1];
        if ((b1 & 0xC0) == 0x80) {
            const cp = (@as(u32, b0 & 0x1F) << 6) | @as(u32, b1 & 0x3F);
            if (cp >= 0x80) {
                out_cp.* = cp;
                idx.* += 2;
                return true;
            }
        }
    } else if ((b0 & 0xF0) == 0xE0 and idx.* + 2 < text_n) {
        const b1 = text_ptr[idx.* + 1];
        const b2 = text_ptr[idx.* + 2];
        if ((b1 & 0xC0) == 0x80 and (b2 & 0xC0) == 0x80) {
            const cp = (@as(u32, b0 & 0x0F) << 12) |
                (@as(u32, b1 & 0x3F) << 6) |
                @as(u32, b2 & 0x3F);
            if (cp >= 0x800 and (cp < 0xD800 or cp > 0xDFFF)) {
                out_cp.* = cp;
                idx.* += 3;
                return true;
            }
        }
    } else if ((b0 & 0xF8) == 0xF0 and idx.* + 3 < text_n) {
        const b1 = text_ptr[idx.* + 1];
        const b2 = text_ptr[idx.* + 2];
        const b3 = text_ptr[idx.* + 3];
        if ((b1 & 0xC0) == 0x80 and (b2 & 0xC0) == 0x80 and (b3 & 0xC0) == 0x80) {
            const cp = (@as(u32, b0 & 0x07) << 18) |
                (@as(u32, b1 & 0x3F) << 12) |
                (@as(u32, b2 & 0x3F) << 6) |
                @as(u32, b3 & 0x3F);
            if (cp >= 0x10000 and cp <= 0x10FFFF) {
                out_cp.* = cp;
                idx.* += 4;
                return true;
            }
        }
    }
    // Invalid sequence: consume one byte and emit replacement char.
    idx.* += 1;
    out_cp.* = 0xFFFD;
    return true;
}

fn compute_text_metrics(f: *const loaded_font_t, px_size: u32, text_ptr: [*]const u8, text_n: usize) text_metrics_t {
    var out: text_metrics_t = .{};
    var pen_x: i32 = 0;
    var min_x: i32 = 0;
    var min_y: i32 = 0;
    var max_x: i32 = 0;
    var max_y: i32 = 0;
    var has_bounds = false;
    const scale = c.stbtt_ScaleForPixelHeight(&f.font_info, @floatFromInt(px_size));
    var i: usize = 0;
    while (i < text_n) {
        var cp: u32 = 0;
        const consumed = utf8_decode_next(text_ptr, text_n, &i, &cp);
        if (!consumed) break;

        var x0: c_int = 0;
        var y0: c_int = 0;
        var x1: c_int = 0;
        var y1: c_int = 0;
        c.stbtt_GetCodepointBitmapBox(&f.font_info, @bitCast(cp), scale, scale, &x0, &y0, &x1, &y1);
        const w: i32 = x1 - x0;
        const hgt: i32 = y1 - y0;
        if (w > 0 and hgt > 0) {
            const gx0 = pen_x + x0;
            const gy0 = y0;
            const gx1 = pen_x + x1;
            const gy1 = y1;
            if (!has_bounds) {
                min_x = gx0;
                min_y = gy0;
                max_x = gx1;
                max_y = gy1;
                has_bounds = true;
            } else {
                if (gx0 < min_x) min_x = gx0;
                if (gy0 < min_y) min_y = gy0;
                if (gx1 > max_x) max_x = gx1;
                if (gy1 > max_y) max_y = gy1;
            }
        }

        var adv_units: c_int = 0;
        var lsb: c_int = 0;
        c.stbtt_GetCodepointHMetrics(&f.font_info, @bitCast(cp), &adv_units, &lsb);
        var advance_x = scaled_i32(adv_units, px_size, f.units_per_em);
        var j = i;
        var next_cp: u32 = 0;
        if (utf8_decode_next(text_ptr, text_n, &j, &next_cp)) {
            const kern_units = c.stbtt_GetCodepointKernAdvance(&f.font_info, @bitCast(cp), @bitCast(next_cp));
            advance_x += scaled_i32(kern_units, px_size, f.units_per_em);
        }
        pen_x += advance_x;
    }

    out.width = if (has_bounds) (max_x - min_x) else 0;
    out.height = if (has_bounds) (max_y - min_y) else 0;
    out.x0 = if (has_bounds) min_x else 0;
    out.y0 = if (has_bounds) min_y else 0;
    out.advance_x = pen_x;
    return out;
}

fn reply_with_status(req: *const c.nd_ipc_message_t, status: i32, arg1: u32, arg2: u32, arg3: u32) void {
    if (req.source == IPC_ENDPOINT_NONE or req.request_id == 0) return;
    var resp: c.nd_ipc_message_t = undefined;
    resp.type = if (status == c.WASMOS_ERR_NONE) c.FONT_IPC_RESP else c.FONT_IPC_ERROR;
    resp.source = g_font_endpoint;
    resp.destination = req.source;
    resp.request_id = req.request_id;
    resp.arg0 = @bitCast(status);
    resp.arg1 = arg1;
    resp.arg2 = arg2;
    resp.arg3 = arg3;
    _ = api().ipc_send.?(ctxId(), req.source, &resp);
}

fn handle_open_font(req: *const c.nd_ipc_message_t) void {
    const font_id = req.arg0;
    const px_size = req.arg1;
    if (px_size == 0 or px_size > 256) {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    }
    if (font_slot_by_id(font_id) == null) {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    }

    var i: usize = 0;
    while (i < g_handles.len) : (i += 1) {
        if (g_handles[i].in_use) continue;
        const hid = g_next_handle_id;
        g_next_handle_id +%= 1;
        if (g_next_handle_id == 0) g_next_handle_id = 1;
        g_handles[i] = .{
            .in_use = true,
            .owner_endpoint = req.source,
            .handle_id = hid,
            .font_id = font_id,
            .px_size = px_size,
        };
        reply_with_status(req, c.WASMOS_ERR_NONE, hid, 0, 0);
        return;
    }

    reply_with_status(req, c.WASMOS_ERR_FONT_BUSY, 0, 0, 0);
}

fn handle_get_metrics(req: *const c.nd_ipc_message_t) void {
    const handle_id = req.arg0;
    const hs = handle_slot_by_id(handle_id) orelse {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    };
    const h = g_handles[hs];
    if (h.owner_endpoint != req.source) {
        reply_with_status(req, c.WASMOS_ERR_FONT_PERMISSION, 0, 0, 0);
        return;
    }
    const fs = font_slot_by_id(h.font_id) orelse {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    };
    const f = g_fonts[fs];
    if (!f.available or f.units_per_em == 0) {
        reply_with_status(req, c.WASMOS_ERR_FONT_IO, 0, 0, 0);
        return;
    }
    const asc = scaled_i16(f.ascent, h.px_size, f.units_per_em);
    const desc = scaled_i16(f.descent, h.px_size, f.units_per_em);
    const gap = scaled_i16(f.line_gap, h.px_size, f.units_per_em);
    reply_with_status(req, c.WASMOS_ERR_NONE, @bitCast(asc), @bitCast(desc), @bitCast(gap));
}

// Same descriptor shape as RASTER_INTO, so one buffer layout serves both calls:
// arg0=buffer_id, arg1=byte_offset, arg2=size, arg3=borrow_id, with the UTF-8
// run following font_raster_request_t. The mask fields are unused here.
fn handle_measure_text(req: *const c.nd_ipc_message_t) void {
    const req_buffer_id = req.arg0;
    const req_offset = req.arg1;
    const req_size = req.arg2;
    const req_borrow_id = req.arg3;
    if (req_buffer_id == 0 or req_borrow_id == 0 or
        req_size < @as(i32, @intCast(@sizeOf(c.font_raster_request_t))))
    {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    }
    const req_ptr_raw =
        api().xfer_buffer_map_borrowed.?(c.ND_BUFFER_KIND_XFER, req_buffer_id, req_borrow_id);
    if (req_ptr_raw == null) {
        reply_with_status(req, c.WASMOS_ERR_FONT_IO, 0, 0, 0);
        return;
    }
    defer _ = api().xfer_buffer_unmap_borrowed.?(req_borrow_id);
    const req_base: [*]const u8 = @ptrCast(@alignCast(req_ptr_raw.?));
    const desc: *const c.font_raster_request_t =
        @ptrCast(@alignCast(req_base + @as(usize, @intCast(req_offset))));
    const handle_id: u32 = @bitCast(desc.handle_id);
    const text_len = desc.text_len;
    const text_ptr: [*]const u8 =
        req_base + @as(usize, @intCast(req_offset)) + @sizeOf(c.font_raster_request_t);
    const hs = handle_slot_by_id(handle_id) orelse {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    };
    const h = g_handles[hs];
    if (h.owner_endpoint != req.source) {
        reply_with_status(req, c.WASMOS_ERR_FONT_PERMISSION, 0, 0, 0);
        return;
    }
    const fs = font_slot_by_id(h.font_id) orelse {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    };
    const f = &g_fonts[fs];
    if (!f.available or !f.font_info_ready or f.units_per_em == 0) {
        reply_with_status(req, c.WASMOS_ERR_FONT_IO, 0, 0, 0);
        return;
    }
    if (text_len == 0 or
        req_size < @as(i32, @intCast(@sizeOf(c.font_raster_request_t))) + text_len)
    {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    }
    const text_n: usize = @intCast(text_len);

    const metrics = compute_text_metrics(f, h.px_size, text_ptr, text_n);
    if (text_n > 0 and metrics.width == 0 and metrics.height == 0 and metrics.advance_x == 0) {
        logMsg("[dbg-font] measure-zero len/b0/b1/font/px\n");
        logHex32("  len=", @intCast(text_n));
        logHex32("  b0=", text_ptr[0]);
        logHex32("  b1=", if (text_n > 1) text_ptr[1] else 0);
        logHex32("  font_id=", h.font_id);
        logHex32("  px=", h.px_size);
    }
    const w16: u16 = @intCast(clamp_i32(metrics.width, 0, 0xFFFF));
    const h16: u16 = @intCast(clamp_i32(metrics.height, 0, 0xFFFF));
    const x016: i16 = @intCast(clamp_i32(metrics.x0, -32768, 32767));
    const y016: i16 = @intCast(clamp_i32(metrics.y0, -32768, 32767));
    reply_with_status(req, c.WASMOS_ERR_NONE, sys.packU16Pair(w16, h16), sys.packS16Pair(x016, y016), @bitCast(metrics.advance_x));
}

// The request travels as a descriptor in a transfer buffer the CLIENT owns:
// arg0=buffer_id, arg1=byte_offset, arg2=size, arg3=borrow_id, with the UTF-8
// run following font_raster_request_t in the same buffer. Six independent
// values do not fit the four opcode words, and the destination mask is a
// second client-owned buffer named inside the descriptor.
fn handle_raster_text_into(req: *const c.nd_ipc_message_t) void {
    const req_buffer_id = req.arg0;
    const req_offset = req.arg1;
    const req_size = req.arg2;
    const req_borrow_id = req.arg3;
    if (req_buffer_id == 0 or req_borrow_id == 0 or
        req_size < @as(i32, @intCast(@sizeOf(c.font_raster_request_t))))
    {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    }
    const req_ptr_raw =
        api().xfer_buffer_map_borrowed.?(c.ND_BUFFER_KIND_XFER, req_buffer_id, req_borrow_id);
    if (req_ptr_raw == null) {
        reply_with_status(req, c.WASMOS_ERR_FONT_IO, 0, 0, 0);
        return;
    }
    defer _ = api().xfer_buffer_unmap_borrowed.?(req_borrow_id);
    const req_base: [*]const u8 = @ptrCast(@alignCast(req_ptr_raw.?));
    const desc: *const c.font_raster_request_t =
        @ptrCast(@alignCast(req_base + @as(usize, @intCast(req_offset))));
    const handle_id: u32 = @bitCast(desc.handle_id);
    const text_len = desc.text_len;
    const dst_buffer_id: u32 = @bitCast(desc.mask_buffer_id);
    const dst_borrow_id: u32 = @bitCast(desc.mask_borrow_id);
    // The run follows the descriptor in the same buffer, so it needs no borrow
    // of its own and the whole request is one mapping.
    const text_ptr: [*]const u8 =
        req_base + @as(usize, @intCast(req_offset)) + @sizeOf(c.font_raster_request_t);
    const hs = handle_slot_by_id(handle_id) orelse {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    };
    const h = g_handles[hs];
    if (h.owner_endpoint != req.source) {
        reply_with_status(req, c.WASMOS_ERR_FONT_PERMISSION, 0, 0, 0);
        return;
    }
    const fs = font_slot_by_id(h.font_id) orelse {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    };
    const f = &g_fonts[fs];
    if (!f.available or !f.font_info_ready or f.units_per_em == 0) {
        reply_with_status(req, c.WASMOS_ERR_FONT_IO, 0, 0, 0);
        return;
    }
    if (text_len == 0 or dst_buffer_id == 0 or dst_borrow_id == 0 or
        req_size < @as(i32, @intCast(@sizeOf(c.font_raster_request_t))) + text_len)
    {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    }
    const text_n: usize = @intCast(text_len);

    const metrics = compute_text_metrics(f, h.px_size, text_ptr, text_n);
    const out_w = metrics.width;
    const out_h = metrics.height;
    if (out_w <= 0 or out_h <= 0) {
        const w16: u16 = @intCast(clamp_i32(out_w, 0, 0xFFFF));
        const h16: u16 = @intCast(clamp_i32(out_h, 0, 0xFFFF));
        const x016: i16 = @intCast(clamp_i32(metrics.x0, -32768, 32767));
        const y016: i16 = @intCast(clamp_i32(metrics.y0, -32768, 32767));
        reply_with_status(req, c.WASMOS_ERR_NONE, sys.packU16Pair(w16, h16), sys.packS16Pair(x016, y016), @bitCast(metrics.advance_x));
        return;
    }

    // The mask is the caller's buffer, lent WRITE for this call.
    const dst_ptr_raw =
        api().xfer_buffer_map_borrowed.?(c.ND_BUFFER_KIND_XFER, dst_buffer_id, dst_borrow_id);
    if (dst_ptr_raw == null) {
        reply_with_status(req, c.WASMOS_ERR_FONT_IO, 0, 0, 0);
        return;
    }
    defer _ = api().xfer_buffer_unmap_borrowed.?(dst_borrow_id);
    const dst: [*]u8 = @ptrCast(@alignCast(dst_ptr_raw.?));
    const out_size_i32 = out_w * out_h;
    if (out_size_i32 <= 0) {
        reply_with_status(req, c.WASMOS_ERR_FONT_INVALID, 0, 0, 0);
        return;
    }
    const out_size: usize = @intCast(out_size_i32);
    @memset(dst[0..out_size], 0);

    const scale = c.stbtt_ScaleForPixelHeight(&f.font_info, @floatFromInt(h.px_size));
    var glyph_dropped = false;
    var pen_x: i32 = 0;
    var i: usize = 0;
    while (i < text_n) {
        var cp: u32 = 0;
        const consumed = utf8_decode_next(text_ptr, text_n, &i, &cp);
        if (!consumed) break;

        var x0: c_int = 0;
        var y0: c_int = 0;
        var x1: c_int = 0;
        var y1: c_int = 0;
        c.stbtt_GetCodepointBitmapBox(&f.font_info, @bitCast(cp), scale, scale, &x0, &y0, &x1, &y1);
        const w: i32 = x1 - x0;
        const hgt: i32 = y1 - y0;
        if (w > 0 and hgt > 0) {
            const pixel_count_i32 = w * hgt;
            if (pixel_count_i32 <= 0) {
                reply_with_status(req, c.WASMOS_ERR_FONT_IO, 0, 0, 0);
                return;
            }
            const pixel_count: usize = @intCast(pixel_count_i32);
            if (pixel_count > RASTER_SCRATCH_BYTES) {
                reply_with_status(req, c.WASMOS_ERR_FONT_IO, 0, 0, 0);
                return;
            }
            var scratch: [RASTER_SCRATCH_BYTES]u8 = undefined;
            // Each glyph is one self-contained stbtt operation: everything it
            // allocates is dead once its bitmap is in `scratch`. Rewinding the
            // arena per glyph keeps a string's length from mattering; rewinding
            // once per string let a long one fill it and blank its tail.
            c.wasmos_stbtt_alloc_reset();
            c.stbtt_MakeCodepointBitmap(&f.font_info, &scratch[0], @intCast(w), @intCast(hgt), @intCast(w), scale, scale, @bitCast(cp));
            // A refused allocation abandons the stbtt operation before it
            // fills `scratch`, so the glyph is left blank, not blitted.
            const refused = c.wasmos_stbtt_alloc_refused() != 0;
            if (refused) glyph_dropped = true;
            const dst_x = pen_x + x0 - metrics.x0;
            const dst_y = y0 - metrics.y0;
            var gy: i32 = 0;
            while (!refused and gy < hgt) : (gy += 1) {
                const py = dst_y + gy;
                if (py < 0 or py >= out_h) continue;
                var gx: i32 = 0;
                while (gx < w) : (gx += 1) {
                    const px = dst_x + gx;
                    if (px < 0 or px >= out_w) continue;
                    const src_idx: usize = @intCast(gy * w + gx);
                    const dst_idx: usize = @intCast(py * out_w + px);
                    const src_a = scratch[src_idx];
                    if (src_a > dst[dst_idx]) dst[dst_idx] = src_a;
                }
            }
        }

        var adv_units: c_int = 0;
        var lsb: c_int = 0;
        c.stbtt_GetCodepointHMetrics(&f.font_info, @bitCast(cp), &adv_units, &lsb);
        var advance_x = scaled_i32(adv_units, h.px_size, f.units_per_em);
        var j = i;
        var next_cp: u32 = 0;
        if (utf8_decode_next(text_ptr, text_n, &j, &next_cp)) {
            const kern_units = c.stbtt_GetCodepointKernAdvance(&f.font_info, @bitCast(cp), @bitCast(next_cp));
            advance_x += scaled_i32(kern_units, h.px_size, f.units_per_em);
        }
        pen_x += advance_x;
    }

    // A glyph whose rasterisation the arena could not hold is left blank in
    // the mask; say so once per process, since every repaint would repeat it.
    if (glyph_dropped and !g_arena_exhaustion_reported) {
        g_arena_exhaustion_reported = true;
        logMsg("[font] raster arena exhausted: glyphs dropped\n");
    }

    var nz: usize = 0;
    var max_a: u8 = 0;
    var k: usize = 0;
    while (k < out_size) : (k += 1) {
        const a = dst[k];
        if (a != 0) nz += 1;
        if (a > max_a) max_a = a;
    }
    if (out_size > 0 and nz == 0) {
        logMsg("[dbg-font] raster-zero out_size/font/px/b0/b1\n");
        logHex32("  out_size=", @intCast(out_size));
        logHex32("  font_id=", h.font_id);
        logHex32("  px=", h.px_size);
        logHex32("  b0=", text_ptr[0]);
        logHex32("  b1=", if (text_n > 1) text_ptr[1] else 0);
    }

    const w16: u16 = @intCast(clamp_i32(metrics.width, 0, 0xFFFF));
    const h16: u16 = @intCast(clamp_i32(metrics.height, 0, 0xFFFF));
    const x016: i16 = @intCast(clamp_i32(metrics.x0, -32768, 32767));
    const y016: i16 = @intCast(clamp_i32(metrics.y0, -32768, 32767));
    // No write-back: the borrowed mapping IS the caller's buffer frames, so the
    // coverage just written is already visible to it.
    reply_with_status(req, c.WASMOS_ERR_NONE, sys.packU16Pair(w16, h16), sys.packS16Pair(x016, y016), @bitCast(metrics.advance_x));
}

fn handle_font_ipc_message(msg: *const c.nd_ipc_message_t) void {
    switch (msg.type) {
        c.FONT_IPC_OPEN_FONT_REQ => handle_open_font(msg),
        c.FONT_IPC_GET_METRICS_REQ => handle_get_metrics(msg),
        c.FONT_IPC_MEASURE_GLYPH_REQ => handle_measure_text(msg),
        c.FONT_IPC_RASTER_GLYPH_INTO_REQ => handle_raster_text_into(msg),
        // font-service is itself an FS client; stray FS reply/error/stream
        // messages (e.g. a late or unmatched fs-manager reply) can land on this
        // endpoint out-of-band. Drop them silently — they are not requests, so
        // warning + replying UNSUPPORTED only spams the log and can feed a reply
        // loop back to fs-manager.
        c.FS_IPC_RESP, c.FS_IPC_STREAM, c.FS_IPC_ERROR => {},
        else => {
            logHex32("[font] warning: unhandled event type ", msg.type);
            reply_with_status(msg, c.WASMOS_ERR_FONT_UNSUPPORTED, 0, 0, 0);
        },
    }
}

fn register_ipc_handlers() i32 {
    const cb = struct {
        fn onMessage(user: ?*anyopaque, msg_raw: ?*const anyopaque) callconv(.c) void {
            _ = user;
            if (msg_raw) |m| {
                const msg: *const c.nd_ipc_message_t = @ptrCast(@alignCast(m));
                handle_font_ipc_message(msg);
            }
        }
    }.onMessage;
    if (sys.eventRegister(&g_ipc_loop, c.FONT_IPC_OPEN_FONT_REQ, cb, null) != 0) return -1;
    if (sys.eventRegister(&g_ipc_loop, c.FONT_IPC_GET_METRICS_REQ, cb, null) != 0) return -1;
    if (sys.eventRegister(&g_ipc_loop, c.FONT_IPC_MEASURE_GLYPH_REQ, cb, null) != 0) return -1;
    if (sys.eventRegister(&g_ipc_loop, c.FONT_IPC_RASTER_GLYPH_INTO_REQ, cb, null) != 0) return -1;
    if (sys.eventSetDefault(&g_ipc_loop, cb, null) != 0) return -1;
    return 0;
}

fn load_builtin_fonts() void {
    for (BUILTIN_FONTS, 0..) |face, i| {
        logMsg("[font] loading ");
        logMsg(face.label);
        logMsg("\n");
        var bid: u32 = 0;
        var ptr: [*]u8 = undefined;
        var len: usize = 0;
        if (read_font_file(face.path, &bid, &ptr, &len) != 0) {
            logMsg("[font] load failed\n");
            continue;
        }
        g_fonts[i] = .{
            .available = true,
            .font_id = face.font_id,
            .buffer_id = bid,
            .ptr = @ptrCast(ptr),
            .len = len,
            .font_info = undefined,
            .font_info_ready = false,
            .units_per_em = 0,
            .ascent = 0,
            .descent = 0,
            .line_gap = 0,
        };
        const offset = c.stbtt_GetFontOffsetForIndex(@ptrCast(ptr), 0);
        if (offset < 0 or c.stbtt_InitFont(&g_fonts[i].font_info, @ptrCast(ptr), offset) == 0) {
            g_fonts[i].available = false;
            logMsg("[font] stb init failed\n");
            continue;
        }
        g_fonts[i].font_info_ready = true;
        if (!parse_ttf_metrics(&g_fonts[i])) {
            g_fonts[i].available = false;
            logMsg("[font] metrics parse failed\n");
            continue;
        }
        logMsg("[font] loaded ok\n");
    }
}

/// Native service entry point, called by the process manager.
///
/// `driver_api` is the native ABI table, borrowed for the process's lifetime and
/// version-checked first.  The other three arguments are part of the fixed entry
/// ABI and carry nothing; the proc endpoint comes from the spawn-info contract.
///
/// Startup order: validate the ABI table, read spawn info, create the service
/// endpoint and register its handlers, publish the name "font", look up
/// "fs.vfs" (retried, since the VFS may still be starting), load the built-in
/// TTFs, and only then signal readiness — so a client woken by the ready signal
/// finds both the name and the fonts.  A missing VFS is not fatal: the service
/// still answers, but with no font loaded every request fails.
///
/// Does not return in normal operation: it serves the event loop forever,
/// blocking in ipc_wait when idle.  Returns -2 when the native ABI table does
/// not match this build, and -1 for a startup failure (no spawn info, endpoint
/// or handler registration failure, name registration refused) or an event-loop
/// error.
pub export fn initialize(driver_api: *c.wasmos_driver_api_t) c_int {
    g_api = driver_api;
    if (driver_api.abi_magic != c.WASMOS_NATIVE_ABI_MAGIC or driver_api.abi_version != c.WASMOS_NATIVE_ABI_VERSION) {
        return -2;
    }

    var si: c.wasmos_spawn_info_t = undefined;
    if (driver_api.spawn_info.?(&si, null, 0) != 0) return -1;
    g_proc_endpoint = si.proc_endpoint;
    if (g_proc_endpoint == IPC_ENDPOINT_NONE) return -1;

    g_font_endpoint = api().ipc_create_endpoint.?();
    if (g_font_endpoint == IPC_ENDPOINT_NONE) return -1;
    sys.eventLoopInit(&g_ipc_loop, api(), g_font_endpoint, REQ_BASE + 0x2000);
    if (register_ipc_handlers() != 0) return -1;

    if (svc_register("font", 1) != 0) {
        logMsg("[font] register failed\n");
        return -1;
    }

    const fs_ep = sys.svcLookupRetry(api(), g_proc_endpoint, g_font_endpoint, "fs.vfs", 2, 64);
    if (fs_ep >= 0) {
        g_fs_endpoint = @bitCast(fs_ep);
    }

    if (g_fs_endpoint == IPC_ENDPOINT_NONE) {
        logMsg("[font] fs endpoint unavailable\n");
    } else {
        load_builtin_fonts();
        logMsg("[font] service ready\n");
    }
    _ = api().proc_notify_ready.?();

    while (true) {
        const handled = sys.eventLoopPoll(&g_ipc_loop, 32);
        if (handled < 0) return -1;
        if (handled == 0) {
            // Block until a request arrives instead of yield-spinning, so the
            // host CPU can reach idle/hlt. font-service is purely reactive: every
            // request lands on g_font_endpoint and it does no periodic work, so
            // there is nothing to poll for. The bounded wait is only a liveness
            // backstop (1 wake/sec, negligible); a request wakes it immediately.
            // Runs on the kernel-thread stack (directly in initialize), so
            // blocking here is safe (unlike inside a coroutine).
            _ = api().ipc_wait.?(ctxId(), g_font_endpoint, FONT_IDLE_WAIT_MS);
            continue;
        }
    }
}

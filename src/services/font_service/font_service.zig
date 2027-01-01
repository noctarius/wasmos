//! font_service - the TrueType rasteriser service ("font"), written in Zig.
//!
//! Wraps the vendored stb_truetype over an IPC surface.  It is purely reactive:
//! every request lands on its one endpoint, it originates nothing but its font
//! reads at startup, and it parks rather than polls when idle.
//!
//! Object model.  A *font* is a TTF blob loaded once at startup from the
//! filesystem, one per entry of BUILTIN_FONTS, named by the FONT_ID_*
//! selectors in font_ipc.h.  A *handle* is a (font, pixel size) pair a client
//! opens; every later request names a handle, and only the endpoint that opened
//! a handle may use it (WASMOS_ERR_FONT_PERMISSION otherwise).  There is no close
//! request: a client's handles are freed when it ends (the kernel's
//! WASMOS_IPC_HANGUP for its endpoint), and the table grows on demand.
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
const c = @import("font_c");
const sys = @import("libsys");

// Native-ABI return codes and the "no endpoint" sentinel, mirroring the C side.
const IPC_OK: i32 = 0;
const IPC_EMPTY: i32 = 1;
const IPC_ENDPOINT_NONE: u32 = 0xFFFF_FFFF;
// Base of the event loop's request-id range (the loader's intents and the
// service lookups).  Distinct per service so a stray reply is attributable to
// its originator.
const REQ_BASE: u32 = 0xA000;
// Bytes requested per FS_IPC_READ while loading a font. A chunk size, not a
// limit: a font is read in as many chunks as its size takes, into a buffer sized
// from its STAT (at most the kernel's per-object transfer-buffer bound).
const FONT_READ_CHUNK: usize = 256 * 1024;
// The faces the service loads at startup, one per FONT_ID_* selector in
// font_ipc.h; the build generates every file (scripts/fetch_fonts.py). g_fonts
// has one slot per entry, so a face is added here and nowhere else.
const builtin_font_t = struct {
    path: []const u8,
    font_id: u32,
    label: []const u8,
};
const BUILTIN_FONTS = [_]builtin_font_t{
    .{ .path = "/wasmos/system/fonts/roboto.ttf", .font_id = c.FONT_ID_ROBOTO, .label = "roboto" },
    .{ .path = "/wasmos/system/fonts/roboto_mono.ttf", .font_id = c.FONT_ID_ROBOTO_MONO, .label = "roboto-mono" },
    .{ .path = "/wasmos/system/fonts/roboto_serif.ttf", .font_id = c.FONT_ID_NOTO_SERIF, .label = "roboto-serif" },
    .{ .path = "/wasmos/system/fonts/icons.ttf", .font_id = c.FONT_ID_ICONS, .label = "icons" },
};
// Initial size of the handle table; it doubles whenever every slot is taken.
const HANDLES_INITIAL: usize = 16;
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
var g_next_handle_id: u32 = 1;
var g_fonts: [BUILTIN_FONTS.len]loaded_font_t = @splat(.{});
// Open (font, pixel size) handles across all clients, on the native heap
// (heap_native.c). It grows when every slot is taken; a slot is free again once
// the client that opened it has ended (release_client_handles), since there is
// no close request.
var g_handles: []font_handle_t = &[_]font_handle_t{};

extern fn wasmos_native_heap_init(api: *c.wasmos_driver_api_t) void;
extern fn realloc(ptr: ?*anyopaque, size: usize) ?*anyopaque;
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

// The font loader. It reads every BUILTIN_FONTS face through fs-manager without
// ever waiting for an answer: its requests go on a completion channel of its
// own to fs-manager (docs/architecture/33-completion-ports.md, "First User:
// fs-manager"), opened in the loop form on g_ipc_loop, and each request's end
// runs loader_on_done, which submits the next. Per face that is STAT (the
// size), OPEN, as many READs as the size takes, and CLOSE, one request at a
// time on the one record g_loader.op. Paths travel in the request record
// (wasmos_fs_path_req_t); each READ's bytes come back in a slice of the
// channel's result buffer and are copied into an owned buffer sized from the
// STAT, which is never lent and is held for the font's lifetime (general
// physical pool, not the sub-64 MiB WARP low zone). A face that fails is
// skipped with a log line; the others still load. When the last face is done
// readiness is signalled. The channel stays open for the service's life: it
// holds nothing between requests but its rings and its result buffer.
const loader_step_t = enum { idle, open_chan, stat, open, read, close };

const loader_t = struct {
    step: loader_step_t = .idle,
    face: usize = 0,
    // The request in flight's record; chanCancel names it.
    op: sys.ChanOp = undefined,
    // sched_ticks() when the request in flight was submitted
    // (LOADER_REPLY_TIMEOUT).
    sent_at: u32 = 0,
    font_bid: u32 = 0,
    font_buf: [*]u8 = undefined,
    size: usize = 0,
    total: usize = 0,
    fd: u32 = 0,
    // Set when the face in flight failed after OPEN: its CLOSE still runs.
    failed: bool = false,
};
var g_loader: loader_t = .{};
var g_fs_chan: sys.Chan = undefined;

// The loader's channel: every size fs-manager's default but the result buffer,
// which holds two READ slices, so a READ given up on (its slice held until its
// late completion) leaves room for the next face's.
const g_fs_chan_params: sys.ChanParams = .{
    .sq_bytes = 0,
    .cq_entries = 0,
    .inline_bytes = 0,
    .max_request = 0,
    .result_bytes = 2 * FONT_READ_CHUNK,
    .result_chunk = 0,
};

// How long the loader waits for one fs-manager answer before it gives up on the
// face in flight, in scheduler ticks. A filesystem that stops answering then
// costs each face this much, instead of holding readiness back forever.
const LOADER_REPLY_TIMEOUT: u32 = 10 * c.WASMOS_SCHED_TICK_HZ;
// The same bound on the channel's open, in milliseconds: the open's deadline
// (wasmos_sys_chan_open_cb's timeout_ms), which the loop form's timer keeps.
const LOADER_OPEN_TIMEOUT_MS: i32 = 10 * 1000;

// Submit the next request with `payload`, its result at most `result_max`
// bytes. The step and its start are recorded first, so the scan bounds it from
// the submit on. Returns false when the channel refused it (closed, or no
// memory): loader_on_done does not run then.
fn loader_submit(step: loader_step_t, opcode: u32, payload: []const u8, result_max: u32) bool {
    g_loader.step = step;
    g_loader.sent_at = api().sched_ticks.?();
    if (sys.chanLoopBind(&g_fs_chan) != 0 or
        sys.chanSubmit(&g_fs_chan, &g_loader.op, opcode, payload, result_max, loader_on_done, null) != 0)
    {
        g_loader.step = .idle;
        return false;
    }
    return true;
}

// A path request (STAT, OPEN) on the face in flight: wasmos_fs_path_req_t and
// the path, the request record fs-manager reads (doc 33, "Request payloads").
fn loader_submit_path(step: loader_step_t, opcode: u32, flags: u32) bool {
    const path = BUILTIN_FONTS[g_loader.face].path;
    var rec: [@sizeOf(c.wasmos_fs_path_req_t) + 64]u8 = undefined;
    if (path.len > rec.len - @sizeOf(c.wasmos_fs_path_req_t)) return false;
    const head: c.wasmos_fs_path_req_t = .{ .path_len = @intCast(path.len), .flags = flags, .second_len = 0, .opener_context = 0 };
    sys.byteCopy(&rec, @ptrCast(&head), @sizeOf(c.wasmos_fs_path_req_t));
    sys.byteCopy(rec[@sizeOf(c.wasmos_fs_path_req_t)..].ptr, path.ptr, path.len);
    return loader_submit(step, opcode, rec[0 .. @sizeOf(c.wasmos_fs_path_req_t) + path.len], 0);
}

// An fd request (READ, CLOSE) on the face's open file; a READ's count is its
// result_max.
fn loader_submit_fd(step: loader_step_t, opcode: u32, result_max: u32) bool {
    const rec: c.wasmos_fs_fd_req_t = .{ .fd = g_loader.fd, .arg1 = 0, .arg2 = 0, .reserved = 0 };
    const bytes: [*]const u8 = @ptrCast(&rec);
    return loader_submit(step, opcode, bytes[0..@sizeOf(c.wasmos_fs_fd_req_t)], result_max);
}

fn loader_start() void {
    @memset(@as([*]u8, @ptrCast(&g_fs_chan))[0..@sizeOf(sys.Chan)], 0);
    g_loader.face = 0;
    g_loader.step = .open_chan;
    const rc = sys.chanOpenLoop(&g_ipc_loop, &g_fs_chan, g_fs_endpoint, c.CHAN_PROTOCOL_FS, &g_fs_chan_params, LOADER_OPEN_TIMEOUT_MS, loader_on_open, null);
    if (rc != 0) {
        g_loader.step = .idle;
        logHex32("[font] fs channel not opened: ", @bitCast(rc));
        loader_finish();
    }
}

// The channel's open ended: the faces load on it, or none can. An fs-manager
// that ended since the lookup (WASMOS_PEER_GONE) is not looked up again: the
// service starts with no font, as with no fs-manager at all.
fn loader_on_open(user: ?*anyopaque, status: i32) callconv(.c) void {
    _ = user;
    g_loader.step = .idle;
    if (status != 0) {
        logHex32("[font] fs channel refused: ", @bitCast(status));
        loader_finish();
        return;
    }
    loader_face_begin();
}

fn loader_face_begin() void {
    if (g_loader.face >= BUILTIN_FONTS.len) {
        loader_finish();
        return;
    }
    logMsg("[font] loading ");
    logMsg(BUILTIN_FONTS[g_loader.face].label);
    logMsg("\n");
    g_loader.font_bid = 0;
    g_loader.total = 0;
    g_loader.failed = false;
    if (!loader_submit_path(.stat, c.FS_IPC_STAT_REQ, 0)) {
        loader_face_failed("[font] stat failed: ");
    }
}

// The face in flight failed before it was opened, or its CLOSE is done: release
// its buffer and move to the next face.
fn loader_face_failed(prefix: []const u8) void {
    log_path_issue(prefix, BUILTIN_FONTS[g_loader.face].path);
    logMsg("[font] load failed\n");
    loader_face_next();
}

fn loader_face_next() void {
    if (g_loader.font_bid != 0) {
        _ = api().xfer_buffer_release.?(g_loader.font_bid);
        g_loader.font_bid = 0;
    }
    g_loader.face += 1;
    loader_face_begin();
}

// The face is read whole: parse it and keep its buffer.
fn loader_face_done() void {
    install_font(g_loader.face, g_loader.font_bid, g_loader.font_buf, g_loader.size);
    g_loader.font_bid = 0; // owned by g_fonts now, or released by install_font
    g_loader.face += 1;
    loader_face_begin();
}

fn loader_read_next() void {
    const want: usize = @min(FONT_READ_CHUNK, g_loader.size - g_loader.total);
    if (!loader_submit_fd(.read, c.FS_IPC_READ_REQ, @intCast(want))) {
        g_loader.failed = true;
        loader_close();
    }
}

fn loader_close() void {
    if (!loader_submit_fd(.close, c.FS_IPC_CLOSE_REQ, 0)) {
        if (g_loader.failed) loader_face_failed("[font] read failed: ") else loader_face_done();
    }
}

// The request in flight ended: with fs-manager's completion (status 0, or the
// code it answered), or with the channel's own end of it -- WASMOS_PEER_GONE
// when fs-manager ended, WASMOS_ERR_CHAN_CLOSED, or WASMOS_ERR_CHAN_CANCELLED
// from loader_check_timeout. The record is read and its result given back
// before the next request reuses it.
fn loader_on_done(user: ?*anyopaque, op_raw: [*c]sys.ChanOp) callconv(.c) void {
    _ = user;
    const op: *sys.ChanOp = op_raw;
    const step = g_loader.step;
    g_loader.step = .idle;
    const ok = op.status == 0;
    const r0: i32 = @bitCast(op.reply[0]);
    switch (step) {
        .stat => {
            if (!ok or r0 <= 0) return loader_face_failed("[font] stat failed: ");
            g_loader.size = @intCast(r0);
            var bid: u32 = 0;
            const raw = api().xfer_buffer_acquire.?(c.ND_BUFFER_KIND_XFER, @intCast(g_loader.size), &bid);
            if (raw == null or bid == 0) return loader_face_failed("[font] no buffer for: ");
            g_loader.font_bid = bid;
            g_loader.font_buf = @ptrCast(@alignCast(raw.?));
            if (!loader_submit_path(.open, c.FS_IPC_OPEN_REQ, c.O_RDONLY)) {
                loader_face_failed("[font] open failed: ");
            }
        },
        .open => {
            if (!ok or r0 < 0) return loader_face_failed("[font] open failed: ");
            g_loader.fd = @bitCast(r0);
            loader_read_next();
        },
        .read => {
            // A file shorter than its STAT is refused, not loaded truncated.
            const want: usize = @min(FONT_READ_CHUNK, g_loader.size - g_loader.total);
            const n: usize = if (ok and op.result != null) @min(@as(usize, op.result_length), want) else 0;
            if (n > 0) sys.byteCopy(g_loader.font_buf + g_loader.total, op.result, n);
            sys.chanReleaseResult(&g_fs_chan, op);
            if (n == 0) {
                g_loader.failed = true;
                return loader_close();
            }
            g_loader.total += n;
            if (g_loader.total < g_loader.size) return loader_read_next();
            loader_close();
        },
        .close => {
            if (g_loader.failed) loader_face_failed("[font] read failed: ") else loader_face_done();
        },
        .idle, .open_chan => {},
    }
}

// Called on every idle wake of the event loop: give up on a request fs-manager
// has not answered within LOADER_REPLY_TIMEOUT. The cancel runs loader_on_done
// before it returns (an INLINE or SLICE request ends at once), which moves the
// loader on as for any failure: a face that has an fd is still closed (the
// CLOSE gets its own timeout); one without is skipped. The channel's open has
// its own deadline.
fn loader_check_timeout() void {
    switch (g_loader.step) {
        .idle, .open_chan => return,
        else => {},
    }
    if (api().sched_ticks.?() -% g_loader.sent_at < LOADER_REPLY_TIMEOUT) return;
    logMsg("[font] no answer from the file system; giving up on the request\n");
    sys.chanCancel(&g_loader.op);
}

fn loader_finish() void {
    g_loader.step = .idle;
    logMsg("[font] service ready\n");
    _ = api().proc_notify_ready.?();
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

/// Sends a reply gets while the client's endpoint is full before this service
/// gives up on it. The client is waiting for the answer with nothing behind
/// it: a dropped reply stalls it for good (libui's text pipeline sends its next
/// request only on this answer), while a full queue is transient -- a READDIR's
/// stream frames fill a client's 32 slots and it drains them within a few
/// scheduling rounds. Mirrors fs-manager's FSMGR_REPLY_SEND_RETRIES.
const REPLY_SEND_RETRIES: u32 = 8192;
/// IPC_ERR_FULL (kernel include/ipc.h, the native ABI's ipc_send contract): the
/// destination queue is full, the one send failure worth retrying.
const IPC_ERR_FULL: c_int = -3;

/// Answer `req`. A client whose endpoint is full is retried, yielding between
/// tries so it can drain (doc 09: a send is never blocked, a full queue refuses
/// it); any other refusal (the client is gone) drops the reply.
// TODO(#1062): a full client queue is retried by yielding, with no event for
// room, and the reply is dropped after REPLY_SEND_RETRIES tries; the client
// then waits for an answer that never comes.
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
    var tries: u32 = 0;
    while (api().ipc_send.?(ctxId(), req.source, &resp) == IPC_ERR_FULL) {
        tries += 1;
        if (tries >= REPLY_SEND_RETRIES) {
            logMsg("[font] a client's queue stayed full; its reply was dropped\n");
            return;
        }
        api().sched_yield.?();
    }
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

    const i = handle_slot_alloc() orelse {
        reply_with_status(req, c.WASMOS_ERR_FONT_NO_MEMORY, 0, 0, 0);
        return;
    };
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
}

// A free slot of g_handles, growing the table when every slot is taken. Null
// only when the heap cannot hold the larger table.
fn handle_slot_alloc() ?usize {
    for (g_handles, 0..) |h, i| {
        if (!h.in_use) return i;
    }
    const old = g_handles.len;
    const cap = if (old == 0) HANDLES_INITIAL else old * 2;
    const prev: ?*anyopaque = if (old == 0) null else @ptrCast(g_handles.ptr);
    const raw = realloc(prev, cap * @sizeOf(font_handle_t)) orelse return null;
    const grown: [*]font_handle_t = @ptrCast(@alignCast(raw));
    g_handles = grown[0..cap];
    for (g_handles[old..]) |*h| h.* = .{};
    return old;
}

// The client behind `endpoint` has ended (WASMOS_IPC_HANGUP, arg0 = the client
// endpoint that had sent here): free every handle it opened. A hangup can
// arrive more than once for one client and after everything it sent before,
// so this is idempotent and runs after its last request was served
// (docs/architecture/09-process-and-ipc.md, "Peer Hangup").
fn release_client_handles(endpoint: u32) void {
    if (endpoint == IPC_ENDPOINT_NONE) return;
    for (g_handles) |*h| {
        if (h.in_use and h.owner_endpoint == endpoint) h.* = .{};
    }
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
    // TODO(#555): req_offset and the descriptor's text_len are the client's
    // claim; neither is checked against what it lent (xfer_buffer_borrowed_size).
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
    // TODO(#555): req_offset and the descriptor's text_len are the client's
    // claim; neither is checked against what it lent (xfer_buffer_borrowed_size).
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
    // TODO(#555): out_w * out_h bytes are written without checking that the
    // caller lent that many (xfer_buffer_borrowed_size).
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
        // fs-manager answers the loader on its channel, never on this
        // endpoint, so an FS reply or error here answers nothing this service
        // asked. Drop it silently: it is not a request, and replying
        // UNSUPPORTED could feed a reply loop back to its sender.
        c.FS_IPC_RESP, c.FS_IPC_ERROR => {},
        c.WASMOS_IPC_HANGUP => release_client_handles(msg.arg0),
        else => {
            logHex32("[font] warning: unhandled event type ", msg.type);
            reply_with_status(msg, c.WASMOS_ERR_FONT_UNSUPPORTED, 0, 0, 0);
        },
    }
}

// Route the font requests and hangups to handle_font_ipc_message, the default
// too. Returns 0, or the libsys event-registration code of the first refusal.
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
    const types = [_]u32{
        c.FONT_IPC_OPEN_FONT_REQ,
        c.FONT_IPC_GET_METRICS_REQ,
        c.FONT_IPC_MEASURE_GLYPH_REQ,
        c.FONT_IPC_RASTER_GLYPH_INTO_REQ,
        c.WASMOS_IPC_HANGUP,
    };
    for (types) |t| {
        const rc = sys.eventRegister(&g_ipc_loop, t, cb, null);
        if (rc != 0) return rc;
    }
    return sys.eventSetDefault(&g_ipc_loop, cb, null);
}

// Make the face at BUILTIN_FONTS[i] available from its `len` bytes in the owned
// buffer `bid`, which g_fonts keeps; a face stb_truetype cannot parse is left
// unavailable and its buffer released.
fn install_font(i: usize, bid: u32, ptr: [*]u8, len: usize) void {
    g_fonts[i] = .{
        .available = true,
        .font_id = BUILTIN_FONTS[i].font_id,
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
        logMsg("[font] stb init failed\n");
    } else if (!parse_ttf_metrics(&g_fonts[i])) {
        logMsg("[font] metrics parse failed\n");
    } else {
        g_fonts[i].font_info_ready = true;
        logMsg("[font] loaded ok\n");
        return;
    }
    g_fonts[i].available = false;
    _ = api().xfer_buffer_release.?(bid);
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
/// parked on the loop's select set when idle.  Returns abi/errors.yaml driver
/// codes: WASMOS_ERR_DRIVER_ABI_MISMATCH when the native ABI table does not
/// match this build, WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT without spawn info or a
/// process-manager endpoint, WASMOS_ERR_DRIVER_ENDPOINT_CREATE when the service
/// endpoint cannot be made, WASMOS_ERR_DRIVER_REGISTER when the name is
/// refused, and WASMOS_ERR_DRIVER_EVENT_LOOP when handler registration or the
/// event loop fails.
pub export fn initialize(driver_api: *c.wasmos_driver_api_t) c_int {
    g_api = driver_api;
    if (driver_api.abi_magic != c.WASMOS_NATIVE_ABI_MAGIC or driver_api.abi_version != c.WASMOS_NATIVE_ABI_VERSION) {
        return c.WASMOS_ERR_DRIVER_ABI_MISMATCH;
    }
    wasmos_native_heap_init(driver_api);

    var si: c.wasmos_spawn_info_t = undefined;
    if (driver_api.spawn_info.?(&si, null, 0) != 0) return c.WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;
    g_proc_endpoint = si.proc_endpoint;
    if (g_proc_endpoint == IPC_ENDPOINT_NONE) return c.WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;

    g_font_endpoint = api().ipc_create_endpoint.?();
    if (g_font_endpoint == IPC_ENDPOINT_NONE) return c.WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    sys.eventLoopInit(&g_ipc_loop, api(), g_font_endpoint, REQ_BASE + 0x2000);
    if (register_ipc_handlers() != 0) return c.WASMOS_ERR_DRIVER_EVENT_LOOP;

    if (svc_register("font", 1) != 0) {
        logMsg("[font] register failed\n");
        return c.WASMOS_ERR_DRIVER_REGISTER;
    }

    const fs_ep = sys.svcLookupRetry(api(), g_proc_endpoint, g_font_endpoint, "fs.vfs", 2, 64);
    if (fs_ep >= 0) {
        g_fs_endpoint = @bitCast(fs_ep);
    }

    if (g_fs_endpoint == IPC_ENDPOINT_NONE) {
        logMsg("[font] fs endpoint unavailable\n");
        logMsg("[font] service ready\n");
        _ = api().proc_notify_ready.?();
    } else {
        // Readiness follows the last face (loader_finish), so a client woken by
        // it finds the fonts loaded; the loop below already serves meanwhile.
        loader_start();
    }

    while (true) {
        const handled = sys.eventLoopPoll(&g_ipc_loop, 32);
        if (handled < 0) return c.WASMOS_ERR_DRIVER_EVENT_LOOP;
        if (handled == 0) {
            // Park until a request arrives instead of yield-spinning, so the
            // host CPU can reach idle/hlt: on the loop's select set, which holds
            // g_font_endpoint and the fs channel's doorbell, so a client's
            // request and a loader completion both end it, and the channel's
            // open deadline bounds it. The bound is the loader's scan interval
            // and otherwise a liveness backstop (1 wake/sec, negligible). Runs
            // on the process's main stack (directly in initialize), outside
            // every coroutine, so blocking here holds up no coroutine.
            if (sys.eventLoopPark(&g_ipc_loop, FONT_IDLE_WAIT_MS) < 0) return c.WASMOS_ERR_DRIVER_EVENT_LOOP;
            loader_check_timeout();
            continue;
        }
    }
}

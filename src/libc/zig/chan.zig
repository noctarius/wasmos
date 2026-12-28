//! chan.zig — Zig face of wasmos/chan.h, the completion-channel library
//! (docs/architecture/33-completion-ports.md). First the records both sides
//! read and write in shared memory, field for field as the C header declares
//! them; then the library's service side, its loop form and result helpers.
//! The library itself is the C core (src/libsys/common/chan.c), which a Zig
//! guest links rather than ports, so the validation that guards against a
//! hostile peer exists once: a guest lists src/libsys/common/chan.c,
//! src/libsys/wasm/chan_wasm.c and src/libsys/wasm/chan_loop_wasm.c among its
//! sources, as it lists ringbuf_shim.c for ringbuf.zig.

const coroutine = @import("coroutine.zig");

/// The open descriptor's magic, 'CHAN' as a little-endian u32.
pub const OPEN_MAGIC: u32 = 0x4E414843;
pub const OPEN_VERSION: u16 = 1;
pub const OPEN_BYTES: u16 = 80;
/// The close record's and the close acknowledgement's opcode (token 0).
pub const CLOSE: u32 = 0xFFFFFFFF;
/// `Request.result_target`.
pub const RESULT_INLINE: u32 = 0;
pub const RESULT_SLICE: u32 = 1;
pub const RESULT_ATTACHED: u32 = 2;

/// One submission record's header (wasmos_chan_request_t), followed in its
/// ring record by `length` payload bytes.
pub const Request = extern struct {
    token: u32,
    opcode: u32,
    length: u32,
    result_target: u32,
    result_max: u32,
    result_buffer_id: u32,
    result_offset: u32,
};

/// One completion slot's header (wasmos_chan_completion_t), followed in the
/// slot by the channel's inline result bytes.
pub const Completion = extern struct {
    token: u32,
    opcode: u32,
    status: i32,
    result_length: u32,
    reply: [4]u32,
};

/// The open descriptor (wasmos_chan_open_t): the client fills the request
/// half, the service the response half, `status` last.
pub const Open = extern struct {
    magic: u32,
    version: u16,
    bytes: u16,
    protocol: u32,
    sq_buffer_id: u32,
    cq_buffer_id: u32,
    result_buffer_id: u32,
    sq_bytes: u32,
    cq_entries: u32,
    inline_bytes: u32,
    max_request: u32,
    result_bytes: u32,
    client_doorbell: u32,
    status: i32,
    service_doorbell: u32,
    limit_sq_bytes: u32,
    limit_cq_entries: u32,
    limit_inline_bytes: u32,
    limit_max_request: u32,
    limit_result_bytes: u32,
    limit_channels: u32,
};

comptime {
    if (@sizeOf(Request) != 28) @compileError("chan.Request is not wasmos_chan_request_t");
    if (@sizeOf(Completion) != 32) @compileError("chan.Completion is not wasmos_chan_completion_t");
    if (@sizeOf(Open) != OPEN_BYTES) @compileError("chan.Open is not wasmos_chan_open_t");
}

// --- the service core and its loop form -----------------------------------
//
// Every record below is laid out as its C twin on any pointer width (extern
// struct); tests/unit/test_chan_zig.zig checks them against the C sizes and
// offsets.

/// on_open's and on_request's "not now": a deferred offer is offered again
/// after `Service.resumeServe`; a deferred record stays in the SQ for the next
/// scan, which the resume's ring starts.
pub const DEFER: i32 = 1;

/// A service's limits (wasmos_sys_chan_limits_t); 0 takes the library's
/// default for every field but `protocol`.
pub const Limits = extern struct {
    protocol: u32 = 0,
    sq_bytes: u32 = 0,
    cq_entries: u32 = 0,
    inline_bytes: u32 = 0,
    max_request: u32 = 0,
    result_bytes: u32 = 0,
    channels: u32 = 0,
    max_deferred_offers: u32 = 0,
};

/// A reference to one request handle (wasmos_sys_chan_req_ref_t): never a
/// pointer, so a stale one resolves to nothing.
pub const ReqRef = extern struct {
    index: u32,
    generation: u32,
};

/// One validated request (wasmos_sys_chan_req_t), a read-only view valid for
/// the on_request call. A service that answers later keeps `ref` and copies
/// the payload it needs.
pub const Req = extern struct {
    ref: ReqRef,
    token: u32,
    opcode: u32,
    result_target: u32,
    result_buffer_id: u32,
    result_borrow_id: u32,
    result_offset: u32,
    result_max: u32,
    payload: ?[*]const u8,
    length: u32,
    client_context: u32,
    chan: *SvcChan,

    /// The payload bytes, valid for the on_request call.
    pub fn bytes(self: *const Req) []const u8 {
        return if (self.payload) |p| p[0..self.length] else &[_]u8{};
    }
};

/// A request's result target (wasmos_sys_chan_result_target_t).
pub const ResultTarget = extern struct {
    kind: u32 = 0,
    buffer_id: u32 = 0,
    borrow_id: u32 = 0,
    offset: u32 = 0,
    capacity: u32 = 0,
};

/// A message the caller received (wasmos_sys_chan_msg_t), for the cores'
/// on_message.
pub const Msg = extern struct {
    type: u32,
    source: u32,
    arg0: u32,
    arg1: u32,
    arg2: u32,
    arg3: u32,
};

/// The kernel operations a core runs over (wasmos_sys_chan_kops_t); opaque
/// here: a guest takes the WASM table (`Service.init`), a host test its own.
pub const Kops = opaque {};

/// The service's callbacks (wasmos_sys_chan_service_ops_t), C calling
/// convention:
///  - on_open: 0 accepts the channel, a negative code refuses it, DEFER keeps
///    the offer unanswered;
///  - on_request: 0 (taken: the service completes it on every path) or DEFER
///    (the record stays in the SQ);
///  - on_drop: the channel was dropped, once, before a later complete on it
///    returns WASMOS_ERR_CHAN_CLOSED;
///  - on_unmap: the channel's windows were unmapped, once for every channel
///    on_open accepted (for a close, after its acknowledgement).
pub const ServiceOps = extern struct {
    on_open: ?*const fn (svc: *Service, chan: *SvcChan, context: u32, user: ?*anyopaque) callconv(.c) i32 = null,
    on_request: *const fn (svc: *Service, req: *const Req, user: ?*anyopaque) callconv(.c) i32,
    on_drop: ?*const fn (svc: *Service, chan: *SvcChan, context: u32, user: ?*anyopaque) callconv(.c) void = null,
    on_unmap: ?*const fn (svc: *Service, chan: *SvcChan, context: u32, user: ?*anyopaque) callconv(.c) void = null,
};

/// A ring handle (wasmos_ringbuf_t), as SvcChan embeds it.
const RingHandle = extern struct {
    hdr: ?*anyopaque,
    data: ?[*]u8,
    capacity: u32,
    my_read: u32,
    my_write: u32,
    notify: ?*const fn (?*anyopaque) callconv(.c) void,
    notify_user: ?*anyopaque,
};

/// The service's view of one channel (struct wasmos_sys_chan_svc_chan). The
/// library owns every field but `user`, which is the service's: set it in
/// on_open to find per-channel state from a request (`req.chan.user`).
pub const SvcChan = extern struct {
    context: u32,
    generation: u32,
    dropped: u8,
    closing: u8,
    unmapped: u8,
    paused: u8,
    cq_dirty: u8,
    ring_owed: u8,
    handles: u32,
    protocol: u32,
    sq_bytes: u32,
    cq_entries: u32,
    inline_bytes: u32,
    max_request: u32,
    result_bytes: u32,
    slot_bytes: u32,
    sq_id: u32,
    cq_id: u32,
    res_id: u32,
    sq_borrow: u32,
    cq_borrow: u32,
    res_borrow: u32,
    client_doorbell: u32,
    sq_base: ?[*]u8,
    cq_base: ?[*]u8,
    sq: RingHandle,
    cq: RingHandle,
    record: ?[*]u8,
    user: ?*anyopaque,
};

/// One service (struct wasmos_sys_chan_service): caller-owned storage that
/// lives as long as the service serves; the library owns every field. Zero it
/// before `init`, `initOps` or `serve`.
pub const Service = extern struct {
    kops: ?*const Kops = null,
    k: ?*anyopaque = null,
    doorbell: u32 = 0,
    limits: Limits = .{},
    ops: ?*const ServiceOps = null,
    user: ?*anyopaque = null,
    chans: ?*anyopaque = null,
    chan_count: u32 = 0,
    chan_cap: u32 = 0,
    cursor: u32 = 0,
    deferred: ?*anyopaque = null,
    handles: ?*anyopaque = null,
    handle_cap: u32 = 0,
    free_handle: u32 = 0,
    in_scan: u8 = 0,
    rescan_owed: u8 = 0,
    resume_owed: u8 = 0,
    drop_depth: u8 = 0,

    /// Serve on `loop` (the loop form): the service's doorbell in a slot, its
    /// offers from a type handler, its hangups from a hangup hook, completions
    /// published before every park. One per process: a second gets
    /// WASMOS_FULL.
    pub fn serve(self: *Service, loop: *coroutine.EventLoop, limits: ?*const Limits, ops: *const ServiceOps, user: ?*anyopaque) i32 {
        return wasmos_sys_chan_serve(loop, self, limits, ops, user);
    }
    /// Set up the core over the WASM kernel operations, for a caller that
    /// drives it itself (`onMessage`, `poll`).
    pub fn init(self: *Service, limits: ?*const Limits, ops: *const ServiceOps, user: ?*anyopaque) i32 {
        return wasmos_sys_chan_service_init(self, limits, ops, user);
    }
    /// Set up the core over `kops` (a host test's simulated kernel).
    pub fn initOps(self: *Service, kops: *const Kops, k: ?*anyopaque, limits: ?*const Limits, ops: *const ServiceOps, user: ?*anyopaque) i32 {
        return wasmos_sys_chan_service_init_ops(self, kops, k, limits, ops, user);
    }
    /// Take a WASMOS_IPC_BORROW_OFFER (consumed: 1) or WASMOS_IPC_HANGUP
    /// (never consumed: 0).
    pub fn onMessage(self: *Service, msg: *const Msg) i32 {
        return wasmos_sys_chan_service_on_message(self, msg);
    }
    /// Once per turn: take the doorbell, retry deferred offers after a
    /// resume, scan, publish.
    pub fn poll(self: *Service) void {
        wasmos_sys_chan_service_poll(self);
    }
    /// Publish completions made between scans and ring their clients once.
    pub fn flush(self: *Service) void {
        wasmos_sys_chan_service_flush(self);
    }
    /// Ask again for what a DEFER left: the next poll re-runs deferred opens
    /// and scans.
    pub fn resumeServe(self: *Service) void {
        wasmos_sys_chan_service_resume(self);
    }
    /// Complete `ref`: write `result` per its target (null: report what
    /// `resultWrite` placed), then its CQ slot with `status` and `reply`.
    /// 0, or WASMOS_ERR_CHAN_CLOSED for a dropped channel, a CQ the client
    /// let fill (the channel is then dropped), or a stale ref.
    pub fn complete(self: *Service, ref: ReqRef, status: i32, reply: ?*const [4]u32, result: ?[]const u8) i32 {
        const ptr: ?*const anyopaque = if (result) |r| @ptrCast(r.ptr) else null;
        const len: u32 = if (result) |r| @intCast(r.len) else 0;
        return wasmos_sys_chan_complete(self, ref, status, if (reply) |r| r else null, ptr, len);
    }
    /// Write `src` at offset `at` of the request's result.
    pub fn resultWrite(self: *Service, ref: ReqRef, at: u32, src: []const u8) i32 {
        return wasmos_sys_chan_result_write(self, ref, at, src.ptr, @intCast(src.len));
    }
    /// The request's result target, for a service that has a device place it.
    pub fn resultTarget(self: *const Service, ref: ReqRef, out: *ResultTarget) i32 {
        return wasmos_sys_chan_result_target(self, ref, out);
    }
    /// Whether the handle is live and its channel open.
    pub fn reqLive(self: *const Service, ref: ReqRef) bool {
        return wasmos_sys_chan_req_live(self, ref) != 0;
    }
};

pub extern fn wasmos_sys_chan_serve(loop: *coroutine.EventLoop, svc: *Service, limits: ?*const Limits, ops: *const ServiceOps, user: ?*anyopaque) i32;
pub extern fn wasmos_sys_chan_service_init(svc: *Service, limits: ?*const Limits, ops: *const ServiceOps, user: ?*anyopaque) i32;
pub extern fn wasmos_sys_chan_service_init_ops(svc: *Service, kops: *const Kops, k: ?*anyopaque, limits: ?*const Limits, ops: *const ServiceOps, user: ?*anyopaque) i32;
pub extern fn wasmos_sys_chan_service_on_message(svc: *Service, msg: *const Msg) i32;
pub extern fn wasmos_sys_chan_service_poll(svc: *Service) void;
pub extern fn wasmos_sys_chan_service_scan(svc: *Service) void;
pub extern fn wasmos_sys_chan_service_flush(svc: *Service) void;
pub extern fn wasmos_sys_chan_service_resume(svc: *Service) void;
pub extern fn wasmos_sys_chan_complete(svc: *Service, ref: ReqRef, status: i32, reply: ?*const [4]u32, result: ?*const anyopaque, length: u32) i32;
pub extern fn wasmos_sys_chan_req_live(svc: *const Service, ref: ReqRef) i32;
pub extern fn wasmos_sys_chan_result_write(svc: *Service, ref: ReqRef, at: u32, src: ?*const anyopaque, n: u32) i32;
pub extern fn wasmos_sys_chan_result_target(svc: *const Service, ref: ReqRef, out: *ResultTarget) i32;

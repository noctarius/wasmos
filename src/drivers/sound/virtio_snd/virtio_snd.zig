//! virtio_snd.zig — virtio sound driver: one PCM output stream, class "pcm".
//!
//! Plays the canonical stream of docs/architecture/39-audio.md (S16LE,
//! stereo, 48 kHz) on a virtio-snd device (virtio 1.2 §5.14), on x86_64 and
//! aarch64 alike. It serves the `pcm` protocol to one client at a time -- the
//! audio service -- and converts nothing: a stream in another format is
//! refused.
//!
//! Shape
//! -----
//! An async WASM driver on the virtio-blk template: `prepare` brings the device
//! up before the coroutine runtime starts, and the root task only parks. ONE
//! endpoint carries client requests, the device's interrupt and the hangup of
//! the stream's owner, and `onMessage` does every step on it without waiting:
//! a control request goes on the controlq and the next step runs when the
//! device hands it back.
//!
//! Data
//! ----
//! The client owns the device ring (a wasmos/ringbuf.h ring in its transfer
//! buffer) and lends it READ|WRITE; this driver maps it with
//! `xfer_buffer_map_borrow` and is its consumer. The device never reads that
//! ring. Each period is a txq chain over this driver's own DMA region:
//!
//!     [ xfer header  device-readable ]  the stream id
//!     [ PCM data     device-readable ]  period_bytes, copied from the ring
//!     [ status       device-writable ]  status, latency_bytes
//!
//! The device hands a chain back when it has played it, which makes that the
//! period clock: the slot is refilled from the ring, put back, and the client
//! hears PCM_IPC_PERIOD. A ring with less than a period in it plays silence for
//! the rest and counts an underrun.
//!
//! Control
//! -------
//! OPEN  -> PCM_INFO (find an output stream that plays the format)
//!       -> PCM_SET_PARAMS -> PCM_PREPARE -> answer
//! START -> queue every slot -> PCM_START -> answer
//! STOP  -> PCM_STOP -> answer
//! CLOSE -> PCM_STOP, PCM_RELEASE -> answer, unmap the ring
//!
//! One control request is on the controlq at a time; a client request that
//! arrives meanwhile is refused with AUDIO.BAD_STATE. When the stream's owner
//! ends, the kernel's WASMOS_IPC_HANGUP (owed to every endpoint the owner sent
//! to) closes the stream for it.
const driver = @import("driver.zig");
const vring = @import("vring.zig");
const virtio = @import("virtio_modern.zig");
const ringbuf = @import("ringbuf.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

// --- device identity --------------------------------------------------------

const PCI_VENDOR_VIRTIO: u32 = 0x1AF4;
/// Modern virtio sound: 0x1040 + device id 25.
const PCI_DEVICE_SND: u32 = 0x1059;
const VIRTIO_BAR: u8 = 4;
const VIRTIO_REGION: i32 = 0;

const PCI_MSI_KIND_MSIX: i32 = 2;
const IPC_IRQ_EVENT_TYPE: i32 = 0xFF00;
const IPC_MSI_EVENT_TYPE: i32 = 0xFF01;
const INTX_ENABLE_REQ_ID: i32 = 0x7B10;
/// Every queue signals on the same MSI-X table entry: one vector, one handler.
const MSIX_ENTRY: u16 = 0;

// --- virtio-snd (virtio 1.2 §5.14) ------------------------------------------

const CONTROLQ: u16 = 0;
const TXQ: u16 = 2;
const MAX_QUEUE: u16 = 64;

/// Device configuration: jacks, streams, chmaps (le32 each).
const CFG_STREAMS: u32 = 0x04;

const R_PCM_INFO: u32 = 0x0100;
const R_PCM_SET_PARAMS: u32 = 0x0101;
const R_PCM_PREPARE: u32 = 0x0102;
const R_PCM_RELEASE: u32 = 0x0103;
const R_PCM_START: u32 = 0x0104;
const R_PCM_STOP: u32 = 0x0105;
const S_OK: u32 = 0x8000;

const D_OUTPUT: u8 = 0;
const PCM_FMT_S16: u5 = 5;
const PCM_RATE_48000: u5 = 7;

/// virtio_snd_pcm_info: hda_fn_nid, features, formats (le64), rates (le64),
/// direction, channels_min, channels_max, padding[5].
const PCM_INFO_BYTES: u32 = 32;
/// How many streams one PCM_INFO asks about; a device with more offers them
/// beyond what this driver looks at.
const MAX_STREAMS_QUERIED: u32 = 8;

// --- this driver's memory ---------------------------------------------------

/// Default period: 10 ms of the canonical stream.
const DEFAULT_PERIOD_BYTES: u32 = 480 * driver.PCM_FRAME_BYTES;
const MIN_PERIOD_BYTES: u32 = 64 * driver.PCM_FRAME_BYTES;
const MAX_PERIOD_BYTES: u32 = 4096 * driver.PCM_FRAME_BYTES;
const DEFAULT_PERIODS: u32 = 4;
const MAX_PERIODS: u32 = 8;

/// Control page layout: the request, then the response, then a header and a
/// status per tx slot.
const CTL_REQ_OFF: u32 = 0;
const CTL_RESP_OFF: u32 = 64;
const CTL_RESP_MAX: u32 = 4 + MAX_STREAMS_QUERIED * PCM_INFO_BYTES;
const SLOT_BASE_OFF: u32 = 512;
const SLOT_STRIDE: u32 = 32;
const SLOT_STATUS_OFF: u32 = 16;

const Device = struct {
    present: bool = false,
    ready: bool = false,
    bus: u32 = 0,
    slot: u32 = 0,
    function: u32 = 0,
    irq: u32 = driver.pci_irq_not_routed,
    irq_routed: bool = false,
    msix_enabled: bool = false,
    msix_vector: u32 = 0,
    ctl_notify_off: u32 = 0,
    tx_notify_off: u32 = 0,
    streams: u32 = 0,
    /// The device's output stream that plays the canonical format, once known.
    out_stream: ?u32 = null,
};

const StreamState = enum { closed, prepared, running };

/// What the control request on the queue is for, and what follows it.
const CtlStep = enum { none, info, set_params, prepare, start, stop, release };

const Stream = struct {
    state: StreamState = .closed,
    owner: i32 = -1,
    ring: ringbuf.Ring = .{},
    ring_borrow: i32 = -1,
    period_bytes: u32 = DEFAULT_PERIOD_BYTES,
    periods: u32 = DEFAULT_PERIODS,
    played: u32 = 0,
    underruns: u32 = 0,
    /// Reported in the log when the stream closes.
    peak_underruns: u32 = 0,
};

const TxSlot = struct {
    queued: bool = false,
    head: u16 = 0,
};

/// The client request a control sequence answers once it ends.
const Pending = struct {
    reply_to: i32 = -1,
    request_id: i32 = 0,
    /// Closing for an owner that ended: nobody is waiting for the answer.
    silent: bool = false,
};

var g_dev: Device = .{};
var g_pci_endpoint: i32 = -1;
var g_function_armed: bool = true;
var g_ctlq: vring.Queue = undefined;
var g_txq: vring.Queue = undefined;
var g_queues_ready: bool = false;
var g_ctl: driver.Region = undefined;
var g_data: driver.Region = undefined;
var g_stream: Stream = .{};
var g_slots: [MAX_PERIODS]TxSlot = [_]TxSlot{.{}} ** MAX_PERIODS;
var g_step: CtlStep = .none;
var g_ctl_head: u16 = 0;
var g_pending: Pending = .{};
/// The step after a STOP: RELEASE when closing, nothing when only stopping.
var g_closing: bool = false;
/// The stream's owner ended while a control step was on the controlq; the
/// stream is closed for it once that step (and any it chains) completes.
var g_owner_gone: bool = false;

var g_wake_future: co.Future = .{};
var g_wake_promise: co.Promise = .{};

// --- async service contract ---------------------------------------------------

const AsyncServiceConfig = extern struct {
    runtime: co.Runtime = .{},
    root: co.Coroutine = .{},
    event_loop: co.EventLoop = .{},
    reply_endpoint: i32 = 0,
    @"resume": ?co.TaskResume = null,
    prepare: ?*const fn (?*anyopaque, i32, i32, i32, i32) callconv(.c) void = null,
    user: ?*anyopaque = null,
};

export var wasmos_async_service: AsyncServiceConfig = .{
    .@"resume" = rootTask,
    .prepare = prepare,
};

fn loop() *co.EventLoop {
    return &wasmos_async_service.event_loop;
}

/// The loop's endpoint: the pcm service, the interrupt's destination and the
/// hangup's, all one.
fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

// --- device access ------------------------------------------------------------

fn notifyCtl(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    virtio.notify(g_dev.ctl_notify_off, CONTROLQ);
}

fn notifyTx(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    virtio.notify(g_dev.tx_notify_off, TXQ);
}

fn readU32(offset: u32) u32 {
    var raw: [4]u8 = undefined;
    if (!virtio.deviceRead(offset, &raw)) return 0;
    return @as(u32, raw[0]) | (@as(u32, raw[1]) << 8) | (@as(u32, raw[2]) << 16) |
        (@as(u32, raw[3]) << 24);
}

fn put32(base: [*]u8, off: u32, v: u32) void {
    base[off] = @truncate(v);
    base[off + 1] = @truncate(v >> 8);
    base[off + 2] = @truncate(v >> 16);
    base[off + 3] = @truncate(v >> 24);
}

fn get32(base: [*]const volatile u8, off: u32) u32 {
    return @as(u32, base[off]) | (@as(u32, base[off + 1]) << 8) |
        (@as(u32, base[off + 2]) << 16) | (@as(u32, base[off + 3]) << 24);
}

fn get64(base: [*]const volatile u8, off: u32) u64 {
    return @as(u64, get32(base, off)) | (@as(u64, get32(base, off + 4)) << 32);
}

// --- probe and bring-up ---------------------------------------------------------

/// The device identity the device manager packs for a PCI-rule spawn; the only
/// probe path.
fn probeFromStartupArgs() bool {
    const args = driver.startupArgs();
    if (args.len == 0) return false;
    const pci = driver.findArg(args, "pci=") orelse return false;
    const vendor = driver.findArg(args, "vendor=") orelse return false;
    const device = driver.findArg(args, "device=") orelse return false;
    const irq = driver.findArg(args, "irq=") orelse return false;
    if (pci.len < 8 or pci[2] != ':' or pci[5] != '.') return false;
    const bus = driver.parseHex(pci, 2) orelse return false;
    const slot = driver.parseHex(pci[3..], 2) orelse return false;
    const function = driver.parseHex(pci[6..], 2) orelse return false;
    const vendor_id = driver.parseHex(vendor, 4) orelse return false;
    const device_id = driver.parseHex(device, 4) orelse return false;
    if (vendor_id != PCI_VENDOR_VIRTIO or device_id != PCI_DEVICE_SND) return false;
    g_dev.present = true;
    g_dev.bus = bus;
    g_dev.slot = slot;
    g_dev.function = function;
    g_dev.irq = driver.parseHex(irq, 2) orelse driver.pci_irq_not_routed;
    return true;
}

fn bdf() u32 {
    return (g_dev.bus << 8) | (g_dev.slot << 3) | g_dev.function;
}

/// One kernel MSI vector, programmed into MSI-X entry 0 by `pci-bus`; both
/// queues signal on it. Non-fatal: the caller falls back to INTx.
fn setupMsix() bool {
    if (g_pci_endpoint < 0) return false;
    const reply_ep = driver.privateReplyEndpoint();
    if (reply_ep < 0) return false;
    const id: i32 = @intCast(bdf());
    const query = driver.call(g_pci_endpoint, reply_ep, op.PCI_IPC_MSI_QUERY, 1, id, 0, 0, 0) orelse return false;
    if (query.type != op.PCI_IPC_RESP or query.arg0 != PCI_MSI_KIND_MSIX or query.arg1 < 1) return false;
    const desc = driver.msiAlloc(endpoint()) orelse return false;
    const entry: i32 = @intCast((bdf() << 8) | MSIX_ENTRY);
    const bind = driver.call(
        g_pci_endpoint,
        reply_ep,
        op.PCI_IPC_MSI_BIND,
        2,
        entry,
        @bitCast(desc.address_lo),
        @bitCast(desc.address_hi),
        @bitCast(desc.data),
    );
    if (bind == null or bind.?.type != op.PCI_IPC_RESP) {
        driver.msiFree(desc.vector);
        return false;
    }
    g_dev.msix_vector = desc.vector;
    g_dev.msix_enabled = true;
    return true;
}

/// Ask pci-bus to arm the function for INTx without waiting; the answer lets
/// requests through (`g_function_armed`).
fn requestIntxEnable() bool {
    if (g_pci_endpoint < 0) return true;
    const id: i32 = @intCast(bdf());
    if (driver.send(g_pci_endpoint, endpoint(), op.PCI_IPC_INTX_ENABLE_REQ, INTX_ENABLE_REQ_ID, id, 0, 0, 0) != 0) {
        return false;
    }
    g_function_armed = false;
    return true;
}

fn setupQueue(index: u16, notify: *const fn (?*anyopaque) callconv(.c) void) ?struct { q: vring.Queue, off: u32 } {
    var qsize = virtio.queueSize(index);
    if (qsize == 0) return null;
    if (qsize > MAX_QUEUE) qsize = MAX_QUEUE;
    const queue = vring.Queue.create() orelse return null;
    const ring_bytes = vring.size(qsize, virtio.VRING_ALIGN);
    const pages: u32 = @intCast((ring_bytes + 0xFFF) / 0x1000);
    const region = driver.regionAlloc(pages, driver.REGION_CACHE_WB) orelse return null;
    if (!queue.layout(region.base, region.phys, region.bytes, qsize, virtio.VRING_ALIGN)) return null;
    queue.setNotify(notify, null);
    const entry: u16 = if (g_dev.msix_enabled) MSIX_ENTRY else virtio.MSI_NO_VECTOR;
    const off = virtio.queueEnable(index, queue, entry) orelse return null;
    return .{ .q = queue, .off = off };
}

/// Locate the device's structures, negotiate (no optional features), set up the
/// controlq and the txq, allocate the control page and the period memory, and
/// declare DRIVER_OK. The eventq and rxq stay disabled: playback needs neither.
fn initializeDevice() bool {
    if (!virtio.probe(bdf(), VIRTIO_BAR, VIRTIO_REGION)) {
        driver.log("[virtio-snd] no virtio-modern structures in BAR 4");
        return false;
    }
    _ = virtio.negotiate(0) orelse {
        driver.log("[virtio-snd] feature negotiation failed");
        return false;
    };
    const state: u8 = virtio.STATUS_ACKNOWLEDGE | virtio.STATUS_DRIVER | virtio.STATUS_FEATURES_OK;
    if (setupMsix()) {
        var line = driver.Line{};
        _ = line.str("[virtio-snd] msix enabled vector=").dec(g_dev.msix_vector);
        line.end();
    } else {
        driver.log("[virtio-snd] msix unavailable; falling back to intx");
    }
    const ctl = setupQueue(CONTROLQ, notifyCtl) orelse {
        virtio.setStatus(state | virtio.STATUS_FAILED);
        return false;
    };
    const tx = setupQueue(TXQ, notifyTx) orelse {
        virtio.setStatus(state | virtio.STATUS_FAILED);
        return false;
    };
    g_ctlq = ctl.q;
    g_dev.ctl_notify_off = ctl.off;
    g_txq = tx.q;
    g_dev.tx_notify_off = tx.off;

    g_ctl = driver.regionAlloc(1, driver.REGION_CACHE_WB) orelse {
        virtio.setStatus(state | virtio.STATUS_FAILED);
        return false;
    };
    const data_pages: u32 = (MAX_PERIODS * MAX_PERIOD_BYTES + 0xFFF) / 0x1000;
    g_data = driver.regionAlloc(data_pages, driver.REGION_CACHE_WB) orelse {
        virtio.setStatus(state | virtio.STATUS_FAILED);
        return false;
    };
    g_dev.streams = readU32(CFG_STREAMS);
    virtio.setStatus(state | virtio.STATUS_DRIVER_OK);
    g_queues_ready = true;
    g_dev.ready = true;
    var line = driver.Line{};
    _ = line.str("[virtio-snd] ready streams=").dec(g_dev.streams);
    line.end();
    return true;
}

// --- control queue ----------------------------------------------------------------

fn ctlReq() [*]u8 {
    return g_ctl.base + CTL_REQ_OFF;
}

fn ctlResp() [*]volatile u8 {
    return @ptrCast(g_ctl.base + CTL_RESP_OFF);
}

/// Put the control request staged at CTL_REQ_OFF (`req_bytes` long) on the
/// controlq with a `resp_bytes` device-writable response, and remember which
/// step it is. False when the queue has no room.
fn submitCtl(step: CtlStep, req_bytes: u32, resp_bytes: u32) bool {
    put32(g_ctl.base, CTL_RESP_OFF, 0);
    const bufs = [_]vring.Buf{
        .{ .addr = g_ctl.phys + CTL_REQ_OFF, .len = req_bytes, .flags = 0 },
        .{ .addr = g_ctl.phys + CTL_RESP_OFF, .len = resp_bytes, .flags = vring.DESC_F_WRITE },
    };
    const head = g_ctlq.allocChain(&bufs) orelse return false;
    g_ctl_head = head;
    g_step = step;
    g_ctlq.publish(head);
    g_ctlq.kick();
    return true;
}

fn ctlStream(step: CtlStep, code: u32) bool {
    put32(ctlReq(), 0, code);
    put32(ctlReq(), 4, g_dev.out_stream orelse 0);
    return submitCtl(step, 8, 4);
}

fn ctlInfo() bool {
    var count = g_dev.streams;
    if (count > MAX_STREAMS_QUERIED) count = MAX_STREAMS_QUERIED;
    if (count == 0) return false;
    put32(ctlReq(), 0, R_PCM_INFO);
    put32(ctlReq(), 4, 0); // start_id
    put32(ctlReq(), 8, count);
    put32(ctlReq(), 12, PCM_INFO_BYTES);
    return submitCtl(.info, 16, 4 + count * PCM_INFO_BYTES);
}

fn ctlSetParams() bool {
    const req = ctlReq();
    put32(req, 0, R_PCM_SET_PARAMS);
    put32(req, 4, g_dev.out_stream orelse 0);
    put32(req, 8, g_stream.period_bytes * g_stream.periods); // buffer_bytes
    put32(req, 12, g_stream.period_bytes);
    put32(req, 16, 0); // features
    req[20] = @intCast(driver.PCM_CHANNELS);
    req[21] = PCM_FMT_S16;
    req[22] = PCM_RATE_48000;
    req[23] = 0;
    return submitCtl(.set_params, 24, 4);
}

/// The first output stream in the PCM_INFO answer that plays S16 at 48 kHz in
/// stereo.
fn pickOutputStream() ?u32 {
    var count = g_dev.streams;
    if (count > MAX_STREAMS_QUERIED) count = MAX_STREAMS_QUERIED;
    const resp = ctlResp();
    var i: u32 = 0;
    while (i < count) : (i += 1) {
        const off = 4 + i * PCM_INFO_BYTES;
        const formats = get64(resp, off + 8);
        const rates = get64(resp, off + 16);
        const direction = resp[off + 24];
        const ch_min = resp[off + 25];
        const ch_max = resp[off + 26];
        if (direction != D_OUTPUT) continue;
        if ((formats & (@as(u64, 1) << PCM_FMT_S16)) == 0) continue;
        if ((rates & (@as(u64, 1) << PCM_RATE_48000)) == 0) continue;
        if (ch_min > driver.PCM_CHANNELS or ch_max < driver.PCM_CHANNELS) continue;
        return i;
    }
    return null;
}

// --- tx slots -------------------------------------------------------------------

fn slotHeaderPhys(i: usize) u64 {
    return g_ctl.phys + SLOT_BASE_OFF + @as(u64, i) * SLOT_STRIDE;
}

fn slotStatusPhys(i: usize) u64 {
    return slotHeaderPhys(i) + SLOT_STATUS_OFF;
}

fn slotData(i: usize) [*]u8 {
    return g_data.base + i * g_stream.period_bytes;
}

fn slotDataPhys(i: usize) u64 {
    return g_data.phys + @as(u64, i) * g_stream.period_bytes;
}

/// Copy the next period out of the device ring into slot `i`, in whole frames,
/// and fill the rest with silence -- an underrun when there was not a whole
/// period to play.
fn fillSlot(i: usize) void {
    const period = g_stream.period_bytes;
    const dst = slotData(i);
    var have = g_stream.ring.used();
    if (have > period) have = period;
    have -= have % driver.PCM_FRAME_BYTES;
    const got = if (have > 0) g_stream.ring.read(dst[0..have]) else 0;
    if (got < period) {
        @memset(dst[got..period], 0);
        g_stream.underruns +%= 1;
    }
}

fn queueSlot(i: usize) bool {
    put32(g_ctl.base, SLOT_BASE_OFF + @as(u32, @intCast(i)) * SLOT_STRIDE, g_dev.out_stream orelse 0);
    const bufs = [_]vring.Buf{
        .{ .addr = slotHeaderPhys(i), .len = 4, .flags = 0 },
        .{ .addr = slotDataPhys(i), .len = g_stream.period_bytes, .flags = 0 },
        .{ .addr = slotStatusPhys(i), .len = 8, .flags = vring.DESC_F_WRITE },
    };
    const head = g_txq.allocChain(&bufs) orelse return false;
    g_slots[i] = .{ .queued = true, .head = head };
    g_txq.publish(head);
    return true;
}

/// Fill and queue every slot that is not on the device, then ring once.
fn queueAllSlots() void {
    var any = false;
    var i: usize = 0;
    while (i < g_stream.periods) : (i += 1) {
        if (g_slots[i].queued) continue;
        fillSlot(i);
        if (queueSlot(i)) any = true;
    }
    if (any) g_txq.kick();
}

fn slotForHead(head: u16) ?usize {
    var i: usize = 0;
    while (i < MAX_PERIODS) : (i += 1) {
        if (g_slots[i].queued and g_slots[i].head == head) return i;
    }
    return null;
}

// --- answers ----------------------------------------------------------------------

fn sendError(dest: i32, request_id: i32, code: i32) void {
    if (dest < 0) return;
    _ = driver.send(dest, endpoint(), op.PCM_IPC_ERROR, request_id, code, 0, 0, 0);
}

fn finishPending(code: i32, arg1: i32, arg2: i32) void {
    const p = g_pending;
    g_pending = .{};
    if (p.silent or p.reply_to < 0) return;
    if (code != 0) {
        sendError(p.reply_to, p.request_id, code);
    } else {
        _ = driver.send(p.reply_to, endpoint(), op.PCM_IPC_RESP, p.request_id, 0, arg1, arg2, 0);
    }
}

/// Forget the stream: unmap the ring (the borrow is the owner's to end) and
/// return to `closed`.
fn dropStream() void {
    if (g_stream.ring_borrow > 0) driver.bufferUnmapBorrow(g_stream.ring_borrow);
    var line = driver.Line{};
    _ = line.str("[virtio-snd] stream closed periods=").dec(g_stream.played);
    _ = line.str(" underruns=").dec(g_stream.underruns);
    line.end();
    g_stream = .{};
    g_owner_gone = false;
}

/// A control step failed: answer the request it served, and fall back to a
/// closed stream when it was opening one.
fn ctlFailed(code: i32) void {
    const opening = g_step == .info or g_step == .set_params or g_step == .prepare;
    g_step = .none;
    if (opening) dropStream();
    finishPending(code, 0, 0);
}

/// The device handed back the control request: run the step that follows it.
fn ctlCompleted() void {
    const step = g_step;
    g_step = .none;
    const ok = get32(ctlResp(), 0) == S_OK;
    if (!ok) {
        g_step = step;
        ctlFailed(status.WASMOS_ERR_AUDIO_DEVICE_ERROR);
        return;
    }
    switch (step) {
        .info => {
            g_dev.out_stream = pickOutputStream() orelse {
                g_step = .info;
                ctlFailed(status.WASMOS_ERR_AUDIO_UNSUPPORTED_FORMAT);
                return;
            };
            if (!ctlSetParams()) ctlFailed(status.WASMOS_ERR_AUDIO_DEVICE_ERROR);
        },
        .set_params => {
            if (!ctlStream(.prepare, R_PCM_PREPARE)) ctlFailed(status.WASMOS_ERR_AUDIO_DEVICE_ERROR);
        },
        .prepare => {
            g_stream.state = .prepared;
            var line = driver.Line{};
            _ = line.str("[virtio-snd] stream open period=").dec(g_stream.period_bytes);
            _ = line.str(" periods=").dec(g_stream.periods);
            line.end();
            finishPending(0, 1, @intCast(g_stream.period_bytes));
        },
        .start => {
            g_stream.state = .running;
            driver.log("[virtio-snd] stream started");
            finishPending(0, 0, 0);
        },
        .stop => {
            g_stream.state = .prepared;
            if (g_closing) {
                if (!ctlStream(.release, R_PCM_RELEASE)) {
                    g_closing = false;
                    dropStream();
                    finishPending(0, 0, 0);
                }
                return;
            }
            finishPending(0, 0, 0);
        },
        .release => {
            g_closing = false;
            dropStream();
            finishPending(0, 0, 0);
        },
        .none => {},
    }
}

// --- client requests ----------------------------------------------------------------

/// A request the driver can take now: the device up, no control step on the
/// queue. Answers the refusal itself and returns false otherwise.
fn admit(msg: *const co.IpcMessage) bool {
    if (!g_dev.ready or !g_queues_ready or !g_function_armed) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_NO_DEVICE);
        return false;
    }
    if (g_step != .none) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_STATE);
        return false;
    }
    return true;
}

/// The stream named by a START/STOP/CLOSE, owned by the sender.
fn ownStream(msg: *const co.IpcMessage) bool {
    if (g_stream.state == .closed or msg.arg0 != 1) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_NO_STREAM);
        return false;
    }
    if (msg.source != g_stream.owner) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_NOT_OWNER);
        return false;
    }
    return true;
}

fn handleOpen(msg: *const co.IpcMessage) void {
    if (!admit(msg)) return;
    if (g_stream.state != .closed) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BUSY);
        return;
    }
    var desc = driver.PcmStreamOpen{};
    // The descriptor must be the requester's own, lent to this driver.
    if (msg.arg2 != @sizeOf(driver.PcmStreamOpen) or
        !driver.bufferLentBy(msg.arg0, msg.source, driver.BUFFER_GRANT_READ) or
        !driver.bufferRead(msg.arg0, &desc, msg.arg1) or
        desc.version != driver.PCM_STREAM_OPEN_VERSION or desc.bytes != @sizeOf(driver.PcmStreamOpen))
    {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_DESCRIPTOR);
        return;
    }
    if (desc.rate != driver.PCM_RATE or desc.channels != driver.PCM_CHANNELS or
        desc.sample_format != driver.AUDIO_FMT_S16LE)
    {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_UNSUPPORTED_FORMAT);
        return;
    }
    var period = if (desc.period_bytes == 0) DEFAULT_PERIOD_BYTES else desc.period_bytes;
    period -= period % driver.PCM_FRAME_BYTES;
    var periods = if (desc.periods == 0) DEFAULT_PERIODS else desc.periods;
    if (period < MIN_PERIOD_BYTES or period > MAX_PERIOD_BYTES or periods < 2) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_DESCRIPTOR);
        return;
    }
    if (periods > MAX_PERIODS) periods = MAX_PERIODS;

    // The ring is the requester's buffer, under the borrow the kernel says it
    // granted, and only as far as its real extent reaches.
    const window = driver.mapLentBuffer(msg.source, @bitCast(desc.ring_buffer_id), desc.ring_bytes) orelse {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_RING);
        return;
    };
    var ring = ringbuf.Ring{};
    if (!ring.attach(window.base, desc.ring_bytes) or ring.capacity() < period) {
        driver.bufferUnmapBorrow(window.borrow);
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_RING);
        return;
    }
    g_stream = .{
        .state = .closed,
        .owner = msg.source,
        .ring = ring,
        .ring_borrow = window.borrow,
        .period_bytes = period,
        .periods = periods,
    };
    g_pending = .{ .reply_to = msg.source, .request_id = msg.request_id };
    const started = if (g_dev.out_stream == null) ctlInfo() else ctlSetParams();
    if (!started) ctlFailed(status.WASMOS_ERR_AUDIO_DEVICE_ERROR);
}

fn handleStart(msg: *const co.IpcMessage) void {
    if (!admit(msg) or !ownStream(msg)) return;
    if (g_stream.state != .prepared) {
        sendError(msg.source, msg.request_id, status.WASMOS_ERR_AUDIO_BAD_STATE);
        return;
    }
    queueAllSlots();
    g_pending = .{ .reply_to = msg.source, .request_id = msg.request_id };
    if (!ctlStream(.start, R_PCM_START)) ctlFailed(status.WASMOS_ERR_AUDIO_DEVICE_ERROR);
}

fn beginStop(reply_to: i32, request_id: i32, closing: bool, silent: bool) void {
    g_closing = closing;
    g_pending = .{ .reply_to = reply_to, .request_id = request_id, .silent = silent };
    const ok = if (g_stream.state == .running)
        ctlStream(.stop, R_PCM_STOP)
    else if (closing)
        ctlStream(.release, R_PCM_RELEASE)
    else blk: {
        finishPending(0, 0, 0);
        break :blk true;
    };
    if (!ok) {
        g_closing = false;
        if (closing) dropStream();
        finishPending(if (closing) 0 else status.WASMOS_ERR_AUDIO_DEVICE_ERROR, 0, 0);
    }
}

fn handleStop(msg: *const co.IpcMessage) void {
    if (!admit(msg) or !ownStream(msg)) return;
    beginStop(msg.source, msg.request_id, false, false);
}

fn handleClose(msg: *const co.IpcMessage) void {
    if (!admit(msg) or !ownStream(msg)) return;
    beginStop(msg.source, msg.request_id, true, false);
}

/// The stream's owner ended: close the stream for it. Its ring is already
/// detached (the kernel revoked the borrow), so nothing more is played from it.
/// A control step on the controlq -- the stream still opening, starting or
/// stopping -- is let finish first; `settleOwnerGone` closes after it.
fn handleHangup(msg: *const co.IpcMessage) void {
    if (g_stream.owner < 0 or msg.arg0 != g_stream.owner) return;
    if (g_step != .none) {
        g_owner_gone = true;
        return;
    }
    if (g_stream.state != .closed) beginStop(-1, 0, true, true);
}

/// Close the stream of an owner that ended during a control step, once the
/// controlq is idle again. An open that failed meanwhile left nothing to close.
fn settleOwnerGone() void {
    if (!g_owner_gone or g_step != .none) return;
    g_owner_gone = false;
    if (g_stream.owner >= 0 and g_stream.state != .closed) beginStop(-1, 0, true, true);
}

// --- interrupts -------------------------------------------------------------------

fn serviceQueues() void {
    if (g_dev.irq_routed) {
        _ = virtio.isr();
        driver.irqAck(g_dev.irq);
    }
    if (!g_queues_ready) return;
    while (g_ctlq.getUsed(null)) |head| {
        g_ctlq.freeChain(head);
        if (head == g_ctl_head and g_step != .none) ctlCompleted();
    }
    settleOwnerGone();
    var requeued = false;
    while (g_txq.getUsed(null)) |head| {
        g_txq.freeChain(head);
        const i = slotForHead(head) orelse continue;
        g_slots[i].queued = false;
        if (g_stream.state != .running) continue;
        g_stream.played +%= 1;
        fillSlot(i);
        if (queueSlot(i)) requeued = true;
        _ = driver.send(
            g_stream.owner,
            endpoint(),
            op.PCM_IPC_PERIOD,
            0,
            1,
            @bitCast(g_stream.played),
            @bitCast(g_stream.underruns),
            0,
        );
    }
    if (requeued) g_txq.kick();
}

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    switch (msg.type) {
        op.PCM_IPC_OPEN_REQ => handleOpen(msg),
        op.PCM_IPC_START_REQ => handleStart(msg),
        op.PCM_IPC_STOP_REQ => handleStop(msg),
        op.PCM_IPC_CLOSE_REQ => handleClose(msg),
        op.WASMOS_IPC_HANGUP => handleHangup(msg),
        IPC_IRQ_EVENT_TYPE, IPC_MSI_EVENT_TYPE => serviceQueues(),
        op.PCI_IPC_RESP, op.PCI_IPC_ERROR => {
            if (msg.request_id != INTX_ENABLE_REQ_ID or msg.source != g_pci_endpoint) return;
            if (msg.type == op.PCI_IPC_RESP) {
                g_function_armed = true;
            } else {
                driver.log("[virtio-snd] pci-bus refused intx enable");
                g_dev.ready = false;
            }
        },
        // Unsolicited or unserved types get no answer: replying to them is how
        // two services end up exchanging errors forever.
        else => {},
    }
}

// --- root task and entry -----------------------------------------------------------

/// Every step runs in `onMessage`; the root task only parks, so the runner
/// polls the loop and an idle driver sleeps.
fn rootTask(user: ?*anyopaque, out_value: *usize) callconv(.c) i32 {
    _ = user;
    _ = out_value;
    g_wake_future.init(&g_wake_promise);
    _ = g_wake_future.awaitValue();
    return co.TaskResult.yielded;
}

/// The service name: unique per device, so two cards are two services.
var g_name_buf: [32]u8 = undefined;

fn serviceName() []const u8 {
    const prefix = "pcm:virtio-snd:";
    @memcpy(g_name_buf[0..prefix.len], prefix);
    const hex = "0123456789abcdef";
    const v = bdf();
    var i: usize = 0;
    while (i < 4) : (i += 1) {
        const shift: u5 = @intCast((3 - i) * 4);
        g_name_buf[prefix.len + i] = hex[(v >> shift) & 0xF];
    }
    return g_name_buf[0 .. prefix.len + 4];
}

fn prepare(user: ?*anyopaque, arg0: i32, arg1: i32, arg2: i32, arg3: i32) callconv(.c) void {
    _ = user;
    _ = arg0;
    _ = arg1;
    _ = arg2;
    _ = arg3;
    loop().default_on_message = @ptrCast(&onMessage);

    const proc_endpoint = driver.procEndpoint();
    if (proc_endpoint < 0 or endpoint() < 0) {
        driver.log("[virtio-snd] no process-manager endpoint");
        return;
    }
    g_pci_endpoint = driver.lookupService(proc_endpoint, "pci", 16, 1024) orelse -1;
    if (!probeFromStartupArgs()) {
        driver.log("[virtio-snd] startup args name no virtio-snd device");
        return;
    }
    var probe = driver.Line{};
    _ = probe.str("[virtio-snd] probe ok bus=").dec(g_dev.bus).str(" slot=").dec(g_dev.slot);
    probe.end();
    if (!initializeDevice()) {
        driver.log("[virtio-snd] device init failed");
        return;
    }
    if (!g_dev.msix_enabled) {
        if (!requestIntxEnable()) {
            driver.log("[virtio-snd] intx enable request could not be sent");
            g_dev.ready = false;
            return;
        }
        if (g_dev.irq != driver.pci_irq_not_routed and driver.irqRoute(g_dev.irq, endpoint())) {
            g_dev.irq_routed = true;
        } else {
            driver.log("[virtio-snd] irq route failed; completions have no signal");
        }
    }
    const name = serviceName();
    if (driver.registerService(proc_endpoint, endpoint(), name, driver.PCM_CLASS, driver.fingerprint(name), 1) == null) {
        driver.log("[virtio-snd] service registration failed");
        return;
    }
    if (driver.notifyReadyNowait(proc_endpoint) != 0) {
        driver.log("[virtio-snd] ready notification failed");
    }
}

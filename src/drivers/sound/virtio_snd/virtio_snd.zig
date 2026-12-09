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
//! The protocol itself -- descriptor and ring authentication, ownership, the
//! deferred answers, closing for an owner that ended -- is pcm_server.zig; this
//! file is its virtio backend. One control request is on the controlq at a
//! time, and pcm_server refuses a request that arrives meanwhile.
const driver = @import("driver.zig");
const vring = @import("vring.zig");
const virtio = @import("virtio_modern.zig");
const pcm = @import("pcm_server.zig");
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

/// What the control request on the queue is for, and what follows it.
const CtlStep = enum { none, info, set_params, prepare, start, stop, release };

const TxSlot = struct {
    queued: bool = false,
    head: u16 = 0,
};

var g_dev: Device = .{};
var g_pci_endpoint: i32 = -1;
var g_function_armed: bool = true;
var g_ctlq: vring.Queue = undefined;
var g_txq: vring.Queue = undefined;
var g_queues_ready: bool = false;
var g_ctl: driver.Region = undefined;
var g_data: driver.Region = undefined;
var g_slots: [pcm.MAX_PERIODS]TxSlot = [_]TxSlot{.{}} ** pcm.MAX_PERIODS;
var g_step: CtlStep = .none;
var g_ctl_head: u16 = 0;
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
// TODO(#139): MSI_QUERY and MSI_BIND are synchronous requests to pci-bus during
// bring-up (driver.call), as is the "pci" lookup and the class registration in
// `prepare`; a pci-bus or process manager that never answers stalls the
// driver's start. Making them loop requests means creating the queues after
// the MSI-X answer, since queueEnable takes the vector entry.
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
    const data_pages: u32 = (pcm.MAX_PERIODS * pcm.MAX_PERIOD_BYTES + 0xFFF) / 0x1000;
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
    put32(req, 8, pcm.periodBytes() * pcm.periods()); // buffer_bytes
    put32(req, 12, pcm.periodBytes());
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

fn slotData(i: usize) []u8 {
    const period = pcm.periodBytes();
    return (g_data.base + i * period)[0..period];
}

fn slotDataPhys(i: usize) u64 {
    return g_data.phys + @as(u64, i) * pcm.periodBytes();
}

/// Fill slot `i` with the next period from the client's ring.
fn fillSlot(i: usize) void {
    pcm.fillPeriod(slotData(i));
}

fn queueSlot(i: usize) bool {
    put32(g_ctl.base, SLOT_BASE_OFF + @as(u32, @intCast(i)) * SLOT_STRIDE, g_dev.out_stream orelse 0);
    const bufs = [_]vring.Buf{
        .{ .addr = slotHeaderPhys(i), .len = 4, .flags = 0 },
        .{ .addr = slotDataPhys(i), .len = pcm.periodBytes(), .flags = 0 },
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
    while (i < pcm.periods()) : (i += 1) {
        if (g_slots[i].queued) continue;
        fillSlot(i);
        if (queueSlot(i)) any = true;
    }
    if (any) g_txq.kick();
}

fn slotForHead(head: u16) ?usize {
    var i: usize = 0;
    while (i < pcm.MAX_PERIODS) : (i += 1) {
        if (g_slots[i].queued and g_slots[i].head == head) return i;
    }
    return null;
}

// --- the pcm backend --------------------------------------------------------------

/// A control step failed: pcm_server answers the request it served.
fn ctlFailed(code: i32) void {
    g_step = .none;
    pcm.complete(code);
}

/// The device handed back the control request: run the step that follows it,
/// or report the request's end to pcm_server.
fn ctlCompleted() void {
    const step = g_step;
    g_step = .none;
    if (get32(ctlResp(), 0) != S_OK) return ctlFailed(status.WASMOS_ERR_AUDIO_DEVICE_ERROR);
    switch (step) {
        .info => {
            g_dev.out_stream = pickOutputStream() orelse return ctlFailed(status.WASMOS_ERR_AUDIO_UNSUPPORTED_FORMAT);
            if (!ctlSetParams()) ctlFailed(status.WASMOS_ERR_AUDIO_DEVICE_ERROR);
        },
        .set_params => {
            if (!ctlStream(.prepare, R_PCM_PREPARE)) ctlFailed(status.WASMOS_ERR_AUDIO_DEVICE_ERROR);
        },
        .prepare, .start, .stop, .release => pcm.complete(0),
        .none => {},
    }
}

fn pending(submitted: bool) pcm.Result {
    return if (submitted) .pending else .{ .failed = status.WASMOS_ERR_AUDIO_DEVICE_ERROR };
}

fn backendReady() bool {
    return g_dev.ready and g_queues_ready and g_function_armed;
}

/// PCM_INFO (once, to find the output stream), PCM_SET_PARAMS, PCM_PREPARE.
fn backendOpen(period_bytes: u32, periods: u32) pcm.Result {
    _ = period_bytes;
    _ = periods;
    return pending(if (g_dev.out_stream == null) ctlInfo() else ctlSetParams());
}

/// Every slot queued, then PCM_START.
fn backendStart() pcm.Result {
    queueAllSlots();
    return pending(ctlStream(.start, R_PCM_START));
}

fn backendStop() pcm.Result {
    return pending(ctlStream(.stop, R_PCM_STOP));
}

fn backendRelease() pcm.Result {
    return pending(ctlStream(.release, R_PCM_RELEASE));
}

const BACKEND = pcm.Backend{
    .tag = "[virtio-snd]",
    .ready = backendReady,
    .open = backendOpen,
    .start = backendStart,
    .stop = backendStop,
    .release = backendRelease,
};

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
    var requeued = false;
    while (g_txq.getUsed(null)) |head| {
        g_txq.freeChain(head);
        const i = slotForHead(head) orelse continue;
        g_slots[i].queued = false;
        if (!pcm.running()) continue;
        fillSlot(i);
        if (queueSlot(i)) requeued = true;
        pcm.periodPlayed();
    }
    if (requeued) g_txq.kick();
}

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    if (pcm.handle(msg)) return;
    switch (msg.type) {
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
    pcm.init(&BACKEND, endpoint);

    const proc_endpoint = driver.procEndpoint();
    if (proc_endpoint < 0 or endpoint() < 0) {
        driver.log("[virtio-snd] no process-manager endpoint");
        return;
    }
    // TODO(#139): synchronous lookup; see setupMsix.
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
    // TODO(#139): synchronous registration; see setupMsix.
    if (driver.registerService(proc_endpoint, endpoint(), name, driver.PCM_CLASS, driver.fingerprint(name), 1) == null) {
        driver.log("[virtio-snd] service registration failed");
        return;
    }
    if (driver.notifyReadyNowait(proc_endpoint) != 0) {
        driver.log("[virtio-snd] ready notification failed");
    }
}

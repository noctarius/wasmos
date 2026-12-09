//! ac97.zig — AC'97 sound driver: one PCM output stream, class "pcm".
//!
//! Plays the canonical stream of docs/architecture/39-audio.md (S16LE,
//! stereo, 48 kHz) on an Intel ICH AC'97 controller (8086:2415, QEMU's
//! `AC97`), x86_64 only. Without variable-rate audio the codec runs at
//! 48 kHz, which is the canonical rate, so nothing is converted. The `pcm`
//! protocol is pcm_server.zig; this file is its AC'97 backend.
//!
//! Hardware (Intel AC'97 2.3; ICH bus master)
//! ------------------------------------------
//! Region 0, BAR 0: the native audio mixer (NAM), the codec's registers.
//! Region 1, BAR 1: the native audio bus master (NABM). Its PCM-out box at
//! 0x10 walks a buffer descriptor list (BDL) of 32 entries, each a buffer
//! address, a length in 16-bit samples and an interrupt-on-completion flag.
//! The controller plays entries up to the last valid index (LVI) and reports
//! the one it is on in CIV; a buffer completion interrupt (BCIS) follows each
//! entry. The interrupt is the PCI pin (INTx), possibly shared.
//!
//! Periods
//! -------
//! The driver keeps `periods` buffers (a power of two up to 8) in its own DMA
//! memory, and BDL entry `e` points at buffer `e % periods`, so the 32-entry
//! list is a fixed ring that never needs rewriting. LVI runs `periods - 1`
//! entries ahead of CIV: when entry `e` completes, buffer `e % periods` is
//! free, and it is exactly the buffer entry `e + periods` -- the next to queue
//! -- points at. It is refilled from the client's ring, LVI advances, and the
//! client hears PCM_IPC_PERIOD. A controller that ran dry (DCH) resumes when
//! LVI is written again.
const driver = @import("driver.zig");
const pcm = @import("pcm_server.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

const PCI_VENDOR_INTEL: u32 = 0x8086;
const PCI_DEVICE_ICH_AC97: u32 = 0x2415;
const IPC_IRQ_EVENT_TYPE: i32 = 0xFF00;

// --- registers ----------------------------------------------------------------

const nam = driver.IoRegion{ .index = 0 };
const nabm = driver.IoRegion{ .index = 1 };

const NAM_RESET: u32 = 0x00;
const NAM_MASTER_VOLUME: u32 = 0x02;
const NAM_PCM_OUT_VOLUME: u32 = 0x18;
/// Master volume: unmuted, 0 dB attenuation.
const MASTER_0DB: u16 = 0x0000;
/// PCM-out gain: unmuted, 0 dB on both channels (0x08 is 0 dB of the 5-bit
/// gain field).
const PCM_OUT_0DB: u16 = 0x0808;

const PO_BDBAR: u32 = 0x10;
const PO_CIV: u32 = 0x14;
const PO_LVI: u32 = 0x15;
const PO_SR: u32 = 0x16;
const PO_CR: u32 = 0x1B;
const GLOB_CNT: u32 = 0x2C;
const GLOB_STA: u32 = 0x30;

const SR_DCH: u16 = 1 << 0;
const SR_LVBCI: u16 = 1 << 2;
const SR_BCIS: u16 = 1 << 3;
const SR_FIFOE: u16 = 1 << 4;
/// The status bits that raise the interrupt; each is write-1-to-clear.
const SR_IRQ_BITS: u16 = SR_LVBCI | SR_BCIS | SR_FIFOE;

const CR_RPBM: u8 = 1 << 0;
const CR_RR: u8 = 1 << 1;
const CR_IOCE: u8 = 1 << 4;

/// GLOB_CNT bit 1 is the AC-link cold reset, active low: 1 releases it.
const GLOB_CNT_COLD_RESET_OFF: u32 = 1 << 1;
const GLOB_STA_PRIMARY_READY: u32 = 1 << 8;

const BDL_ENTRIES: u32 = 32;
const BDL_IOC: u16 = 1 << 15;

// --- state --------------------------------------------------------------------

const Device = struct {
    ready: bool = false,
    bus: u32 = 0,
    slot: u32 = 0,
    function: u32 = 0,
    irq: u32 = driver.pci_irq_not_routed,
};

var g_dev: Device = .{};
var g_pci_endpoint: i32 = -1;
var g_bdl: driver.Region = undefined;
var g_data: driver.Region = undefined;
/// The entry the controller was on at the last completion handled.
var g_last_civ: u32 = 0;
var g_lvi: u32 = 0;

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

/// The loop's endpoint: the pcm service and the interrupt's destination.
fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

// --- buffers ------------------------------------------------------------------

fn buffer(i: u32) []u8 {
    const period = pcm.periodBytes();
    return (g_data.base + i * period)[0..period];
}

/// Point all 32 entries at the period buffers, entry e at buffer e % periods.
fn writeBdl() void {
    const period = pcm.periodBytes();
    const samples: u16 = @intCast(period / 2);
    var e: u32 = 0;
    while (e < BDL_ENTRIES) : (e += 1) {
        const at = g_bdl.base + e * 8;
        const phys: u32 = @intCast(g_data.phys + @as(u64, e % pcm.periods()) * period);
        at[0] = @truncate(phys);
        at[1] = @truncate(phys >> 8);
        at[2] = @truncate(phys >> 16);
        at[3] = @truncate(phys >> 24);
        at[4] = @truncate(samples);
        at[5] = @truncate(samples >> 8);
        at[6] = 0;
        at[7] = @truncate(BDL_IOC >> 8);
    }
}

/// Reset the PCM-out box: stop it and clear its registers. The reset bit
/// clears itself within the codec clock; the read count only bounds a stuck
/// controller.
fn resetBox() void {
    nabm.out8(PO_CR, CR_RR);
    var tries: u32 = 0;
    while (tries < 1000 and (nabm.in8(PO_CR) & CR_RR) != 0) : (tries += 1) {}
    nabm.out16(PO_SR, SR_IRQ_BITS);
}

// --- the pcm backend ----------------------------------------------------------

fn backendReady() bool {
    return g_dev.ready;
}

/// The BDL over `periods` buffers, rounded up to a power of two (2, 4 or 8)
/// so that 32 entries cycle through them evenly.
fn backendOpen(period_bytes: u32, periods: u32) pcm.Result {
    if (period_bytes / 2 > 0xFFFE) return .{ .failed = status.WASMOS_ERR_AUDIO_BAD_DESCRIPTOR };
    const n: u32 = if (periods <= 2) 2 else if (periods <= 4) 4 else 8;
    pcm.setPeriods(n);
    resetBox();
    writeBdl();
    return .done;
}

/// Fill every buffer, make entries 0..periods-1 valid, run. The box reset a
/// stop performs clears BDBAR along with CIV and LVI, so every start programs
/// the list base again.
fn backendStart() pcm.Result {
    const n = pcm.periods();
    resetBox();
    nabm.out32(PO_BDBAR, @intCast(g_bdl.phys));
    var i: u32 = 0;
    while (i < n) : (i += 1) pcm.fillPeriod(buffer(i));
    g_last_civ = 0;
    g_lvi = n - 1;
    nabm.out8(PO_LVI, @intCast(g_lvi));
    nabm.out8(PO_CR, CR_RPBM | CR_IOCE);
    return .done;
}

fn backendStop() pcm.Result {
    nabm.out8(PO_CR, 0);
    resetBox();
    return .done;
}

fn backendRelease() pcm.Result {
    resetBox();
    return .done;
}

const BACKEND = pcm.Backend{
    .tag = "[ac97]",
    .ready = backendReady,
    .open = backendOpen,
    .start = backendStart,
    .stop = backendStop,
    .release = backendRelease,
};

// --- interrupts ---------------------------------------------------------------

/// Refill the buffer of every entry completed since the last interrupt and
/// move LVI on past it. A halted controller (DCH: it played its last valid
/// entry) completed the entry CIV names as well, and resumes on the LVI write.
fn serviceCompletions(sr: u16) void {
    const civ: u32 = nabm.in8(PO_CIV) & 31;
    const end = if ((sr & SR_DCH) != 0) (civ + 1) & 31 else civ;
    var any = false;
    while (g_last_civ != end) {
        g_lvi = (g_lvi + 1) & 31;
        pcm.fillPeriod(buffer(g_lvi % pcm.periods()));
        pcm.periodPlayed();
        g_last_civ = (g_last_civ + 1) & 31;
        any = true;
    }
    if (any) nabm.out8(PO_LVI, @intCast(g_lvi));
}

/// The pin may be shared: a status with none of the box's interrupt bits set
/// is another device's interrupt.
fn onInterrupt() void {
    const sr = nabm.in16(PO_SR);
    if ((sr & SR_IRQ_BITS) != 0) {
        nabm.out16(PO_SR, sr & SR_IRQ_BITS);
        if (pcm.running()) serviceCompletions(sr);
    }
    driver.irqAck(g_dev.irq);
}

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    if (pcm.handle(msg)) return;
    // Unsolicited or unserved types get no answer: replying to them is how two
    // services end up exchanging errors forever.
    if (msg.type == IPC_IRQ_EVENT_TYPE) onInterrupt();
}

// --- probe and bring-up -------------------------------------------------------

/// The device identity the device manager packs for a PCI-rule spawn.
fn probeFromStartupArgs() bool {
    const args = driver.startupArgs();
    const pci = driver.findArg(args, "pci=") orelse return false;
    const vendor = driver.findArg(args, "vendor=") orelse return false;
    const device = driver.findArg(args, "device=") orelse return false;
    const irq = driver.findArg(args, "irq=") orelse return false;
    if (pci.len < 8 or pci[2] != ':' or pci[5] != '.') return false;
    g_dev.bus = driver.parseHex(pci, 2) orelse return false;
    g_dev.slot = driver.parseHex(pci[3..], 2) orelse return false;
    g_dev.function = driver.parseHex(pci[6..], 2) orelse return false;
    if ((driver.parseHex(vendor, 4) orelse 0) != PCI_VENDOR_INTEL) return false;
    if ((driver.parseHex(device, 4) orelse 0) != PCI_DEVICE_ICH_AC97) return false;
    g_dev.irq = driver.parseHex(irq, 2) orelse driver.pci_irq_not_routed;
    return true;
}

fn bdf() u32 {
    return (g_dev.bus << 8) | (g_dev.slot << 3) | g_dev.function;
}

/// Bus mastering on and INTx unmasked, which the kernel's quiesce of the
/// function cleared. Asked during bring-up, before the driver registers, so
/// no client reaches a card that cannot yet move data.
fn enableIntx() bool {
    if (g_pci_endpoint < 0) return false;
    const reply_ep = driver.privateReplyEndpoint();
    if (reply_ep < 0) return false;
    const reply = driver.call(g_pci_endpoint, reply_ep, op.PCI_IPC_INTX_ENABLE_REQ, 3, @intCast(bdf()), 0, 0, 0) orelse return false;
    return reply.type == op.PCI_IPC_RESP;
}

/// Release the AC-link reset, wait for the primary codec, reset the codec and
/// set unity gain: volume is the audio service's, not the card's.
fn initializeCodec() bool {
    nabm.out32(GLOB_CNT, GLOB_CNT_COLD_RESET_OFF);
    var tries: u32 = 0;
    while (tries < 100000 and (nabm.in32(GLOB_STA) & GLOB_STA_PRIMARY_READY) == 0) : (tries += 1) {}
    if ((nabm.in32(GLOB_STA) & GLOB_STA_PRIMARY_READY) == 0) return false;
    nam.out16(NAM_RESET, 1);
    nam.out16(NAM_MASTER_VOLUME, MASTER_0DB);
    nam.out16(NAM_PCM_OUT_VOLUME, PCM_OUT_0DB);
    resetBox();
    return true;
}

fn rootTask(user: ?*anyopaque, out_value: *usize) callconv(.c) i32 {
    _ = user;
    _ = out_value;
    g_wake_future.init(&g_wake_promise);
    _ = g_wake_future.awaitValue();
    return co.TaskResult.yielded;
}

var g_name_buf: [24]u8 = undefined;

fn serviceName() []const u8 {
    const prefix = "pcm:ac97:";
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

fn fail(what: []const u8) void {
    var line = driver.Line{};
    _ = line.str("[ac97] ").str(what);
    line.end();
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
    if (proc_endpoint < 0 or endpoint() < 0) return fail("no process-manager endpoint");
    g_pci_endpoint = driver.lookupService(proc_endpoint, "pci", 16, 1024) orelse -1;
    if (!probeFromStartupArgs()) return fail("startup args name no AC'97 controller");
    g_bdl = driver.regionAlloc(1, driver.REGION_CACHE_WB) orelse return fail("no memory for the BDL");
    const data_pages: u32 = (pcm.MAX_PERIODS * pcm.MAX_PERIOD_BYTES + 0xFFF) / 0x1000;
    g_data = driver.regionAlloc(data_pages, driver.REGION_CACHE_WB) orelse return fail("no memory for the periods");
    if (g_bdl.phys + 0x1000 > 0x1_0000_0000 or g_data.phys + g_data.bytes > 0x1_0000_0000) {
        return fail("DMA memory above 4 GiB");
    }
    if (!enableIntx()) return fail("pci-bus refused bus mastering and INTx");
    if (g_dev.irq == driver.pci_irq_not_routed or !driver.irqRoute(g_dev.irq, endpoint())) {
        return fail("interrupt line not routed");
    }
    if (!initializeCodec()) return fail("codec never became ready");
    g_dev.ready = true;
    var line = driver.Line{};
    _ = line.str("[ac97] ready irq=").dec(g_dev.irq);
    line.end();
    const name = serviceName();
    if (driver.registerService(proc_endpoint, endpoint(), name, driver.PCM_CLASS, driver.fingerprint(name), 1) == null) {
        return fail("service registration failed");
    }
    if (driver.notifyReadyNowait(proc_endpoint) != 0) fail("ready notification failed");
}

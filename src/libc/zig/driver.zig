//! Driver-side runtime for Zig WASM device drivers.
//!
//! `wasmos.zig` is the APPLICATION shim: it owns `wasmos_main`, calls the root
//! module's `main`, and offers a filesystem and a console. A driver is a
//! different kind of module. It is entered at `initialize` rather than
//! `wasmos_main`, it never returns, and what it needs is the surface an
//! application deliberately does not get -- granted I/O windows, pinned DMA
//! regions, interrupt routing, and the service registry. That surface is here,
//! so a driver can import this module alone and stay out of the application
//! entry contract (importing `wasmos.zig` would require the module to export a
//! `main` it has no use for).
//!
//! It offers no receive loop, no select set and no drain: a driver is an async
//! service (`async_initialize`, `wasmos_async_service`), and the libsys runner
//! owns its endpoint, event loop and pump. Serving work belongs in a coroutine
//! parked on a future, never in a loop written here -- see
//! `src/drivers/block/virtio_blk/virtio_blk.zig` for the shape, and
//! docs/architecture/32-coroutines-futures-promises.md for why.
//!
//! Everything below is a thin, typed face over the generated ABI in
//! `abi/generated/zig/`; the wire protocols it implements -- the service
//! register descriptor and the ready handshake -- are the same ones
//! `wasmos/ipc.h` and `wasmos/libsys.h` implement for C, and the two must stay
//! in step (see `src/drivers/include/wasmos_driver_abi.h`, which is the
//! authority for the descriptor layout).

const std = @import("std");
const abi = @import("wasmos_imports.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");

// --- the C heap ----------------------------------------------------------------

/// The alignment of every block the C heap hands out: the largest any C type on
/// wasm32 asks for (src/libc/zig/c_alloc_shim.c, C_ALLOC_ALIGN).
const C_ALLOC_ALIGN = std.mem.Alignment.@"16";

/// `n` bytes for the C heap of this module (src/libc/zig/c_alloc_shim.c, which
/// serves malloc, free, realloc and calloc to the C cores a Zig module compiles,
/// such as src/libsys/common/chan.c), from the Zig allocator, so C and Zig
/// share one heap grown with memory.grow. Null when memory cannot grow.
fn zigAlloc(n: usize) callconv(.c) ?[*]u8 {
    const mem = std.heap.wasm_allocator.alignedAlloc(u8, C_ALLOC_ALIGN, n) catch return null;
    return mem.ptr;
}

/// Give back `n` bytes zigAlloc handed out at `p`.
fn zigFree(p: [*]u8, n: usize) callconv(.c) void {
    const block: []align(16) u8 = @alignCast(p[0..n]);
    std.heap.wasm_allocator.free(block);
}

// Every WASM module importing this file exports the two as wasmos_zig_alloc
// and wasmos_zig_free, which is what lets the shim link; a host build (the
// unit tests) has no wasm allocator and exports neither.
comptime {
    if (@import("builtin").cpu.arch.isWasm()) {
        @export(&zigAlloc, .{ .name = "wasmos_zig_alloc" });
        @export(&zigFree, .{ .name = "wasmos_zig_free" });
    }
}

/// The one kernel IPC status the send helper acts on rather than propagates: a
/// destination queue that was full and is worth retrying. Mirrors the kernel's
/// IPC_ERR_FULL.
const IPC_ERR_FULL: i32 = -3;
/// Send attempts before a queue-full failure is reported, one scheduler yield
/// apart. Large because the peer only has to be scheduled once to drain its
/// queue: it bounds a livelock, not a latency.
const IPC_SEND_RETRY_LIMIT: u32 = 4096;
/// Cache policy for `regionAlloc`. Write-back is coherent and is what a
/// virtqueue ring wants; write-combining is reserved and refused with
/// DMA_INVALID.
pub const REGION_CACHE_WB: i32 = 0;
pub const REGION_CACHE_WC: i32 = 1;

/// Direction of a DMA mapping, named from the DEVICE's point of view, matching
/// the `WASMOS_DMA_DIR_*` BIT FLAGS in `wasmos_driver_abi.h`.
pub const DMA_DIR_TO_DEVICE: i32 = 1 << 0;
pub const DMA_DIR_FROM_DEVICE: i32 = 1 << 1;
pub const DMA_DIR_BIDIR: i32 = DMA_DIR_TO_DEVICE | DMA_DIR_FROM_DEVICE;

/// Operation of a DMA sync. These are ENUMERATED values (1/2/3) and not the bit
/// flags above, despite reading the same for the two single directions --
/// `WASMOS_DMA_SYNC_*` in `wasmos_driver_abi.h` is the authority.
pub const DMA_SYNC_TO_DEVICE: i32 = 1;
pub const DMA_SYNC_FROM_DEVICE: i32 = 2;
pub const DMA_SYNC_BIDIR: i32 = 3;

/// Service-name and class-name capacities, both INCLUDING the terminating NUL.
/// These fix the byte length of the register descriptor below, so they must
/// stay equal to WASMOS_SVC_NAME_MAX / WASMOS_SVC_CLASS_MAX in
/// `src/drivers/include/wasmos_driver_abi.h`.
const SVC_NAME_MAX: usize = 36;
const SVC_CLASS_MAX: usize = 16;
const SVC_REGISTER_DESC_VERSION: u32 = 2;

/// Register descriptor written to the transfer buffer for
/// SVC_IPC_REGISTER_DESC_REQ. Field order, types and therefore offsets mirror
/// `svc_register_desc_t`; the process manager discriminates v1 from v2 by the
/// byte length it receives, so this struct's size is ABI.
const SvcRegisterDesc = extern struct {
    version: u32 = SVC_REGISTER_DESC_VERSION,
    /// Endpoint clients send requests to.
    service_endpoint: u32 = 0,
    /// Reserved, 0.
    flags: u32 = 0,
    /// NUL-terminated service name.
    name: [SVC_NAME_MAX]u8 = @splat(0),
    /// Provider instance index within the class.
    instance: u32 = 0,
    /// NUL-terminated class name; all-zero means no class.
    class_name: [SVC_CLASS_MAX]u8 = @splat(0),
};

/// Label and canonical-id capacities of the block descriptor, both INCLUDING
/// the terminating NUL. Equal to BLOCK_DESCRIPTOR_LABEL_MAX /
/// BLOCK_DESCRIPTOR_ID_MAX in `abi/constants.yaml`.
pub const BLOCK_LABEL_MAX: usize = 144;
pub const BLOCK_ID_MAX: usize = 64;
pub const BLOCK_DESCRIPTOR_VERSION: u32 = 1;

/// One block device, mirroring `wasmos_block_descriptor_t` in
/// `src/drivers/include/wasmos_driver_abi.h`. Carried in a transfer buffer by
/// BLOCK_IPC_IDENTIFY_RESP and DEVMGR_PUBLISH_BLOCK_DEVICE.
///
/// The C side is `__attribute__((packed))` and this one is not, which is safe
/// only because the layout was chosen so the two coincide: every field sits at
/// its natural alignment and the total is a multiple of 8, so neither compiler
/// inserts padding. The assertions below are what keep that true — a field added
/// on one side alone shifts an offset and fails the build here rather than
/// silently misreading a peer's bytes.
pub const BlockDescriptor = extern struct {
    version: u32 = BLOCK_DESCRIPTOR_VERSION,
    /// BLOCK_BACKEND_*
    backend: u32 = 0,
    /// Backend-local device number.
    unit: u32 = 0,
    /// 0 = whole device, else partition-table slot.
    partition: u32 = 0,
    /// PARTITION_SCHEME_*
    scheme: u32 = 0,
    /// FS_TYPE_*, from a superblock probe.
    fs_type: u32 = 0,
    sector_bytes: u32 = 0,
    /// BLOCK_DESCRIPTOR_FLAG_*
    flags: u32 = 0,
    /// Absolute on the underlying device.
    lba_start: u64 = 0,
    lba_count: u64 = 0,
    /// GPT partition type; zero unless scheme is GPT.
    type_guid: [16]u8 = @splat(0),
    /// PARTUUID; zero unless scheme is GPT.
    part_guid: [16]u8 = @splat(0),
    /// MBR partition type byte; zero unless scheme is MBR.
    mbr_type: u8 = 0,
    reserved: [7]u8 = @splat(0),
    /// PARTLABEL, UTF-8, NUL-terminated.
    label: [BLOCK_LABEL_MAX]u8 = @splat(0),
    /// NUL-terminated canonical id; the device's identity.
    canonical_id: [BLOCK_ID_MAX]u8 = @splat(0),
};

pub const VOLUME_LABEL_MAX: usize = 64;
pub const VOLUME_UUID_MAX: usize = 16;
pub const VOLUME_ID_MAX: usize = 64;
pub const VOLUME_DESCRIPTOR_VERSION: u32 = 1;

/// One volume — a thing with a filesystem on it — mirroring
/// `wasmos_volume_descriptor_t` in `src/drivers/include/wasmos_driver_abi.h`.
/// Carried in a transfer buffer by VOLUME_IPC_IDENTIFY_RESP.
///
/// A volume is not a block device. `block` answers "what storage exists" and
/// this answers "what can be mounted", which differ in both directions: a
/// partition-table entry may hold no filesystem, and a disk with no table may
/// hold one.
///
/// Carries no way to READ the volume, deliberately. `backing_instance` names the
/// `block` device underneath and a client addresses that directly, which is what
/// keeps the volume manager out of the I/O path.
///
/// Layout coincides with the packed C side on the same terms as
/// `BlockDescriptor`: natural alignment throughout and a total that is a
/// multiple of 8. The assertions below fail the build if that stops holding.
pub const VolumeDescriptor = extern struct {
    version: u32 = VOLUME_DESCRIPTOR_VERSION,
    /// FS_TYPE_*, from a recogniser.
    fs_type: u32 = 0,
    /// The `block` class instance this volume sits on.
    backing_instance: u32 = 0,
    /// VOLUME_DESCRIPTOR_FLAG_*
    flags: u32 = 0,
    /// Offset within the backing device. Zero for every volume this version
    /// publishes, since a volume maps one whole device; the field is what makes
    /// a spanned volume expressible later without a version bump.
    lba_start: u64 = 0,
    /// The volume's size in sectors.
    lba_count: u64 = 0,
    sector_bytes: u32 = 0,
    /// Bytes of `uuid` the format defines, for rendering. A comparison covers
    /// the whole field regardless, so a short id cannot alias a long one.
    uuid_len: u32 = 0,
    uuid: [VOLUME_UUID_MAX]u8 = @splat(0),
    /// NUL-terminated; empty unless the HAS_LABEL flag is set.
    label: [VOLUME_LABEL_MAX]u8 = @splat(0),
    /// NUL-terminated `volume:` + the backing device's canonical id.
    canonical_id: [VOLUME_ID_MAX]u8 = @splat(0),
};

comptime {
    if (@sizeOf(VolumeDescriptor) != 40 + VOLUME_UUID_MAX + VOLUME_LABEL_MAX + VOLUME_ID_MAX) {
        @compileError("VolumeDescriptor size disagrees with wasmos_volume_descriptor_t");
    }
    if (@offsetOf(VolumeDescriptor, "lba_start") != 16) @compileError("volume lba_start moved");
    if (@offsetOf(VolumeDescriptor, "uuid") != 40) @compileError("volume uuid moved");
    if (@offsetOf(VolumeDescriptor, "label") != 56) @compileError("volume label moved");
    if (@offsetOf(VolumeDescriptor, "canonical_id") != 120) @compileError("volume id moved");
}

/// The destination kind of a block request, matching BLOCK_DST_XFER_BUFFER in
/// `abi/constants.yaml`: the only kind. The retired kind 0 named a block buffer
/// by physical address and is refused with WASMOS_ERR_BLOCK_DEV_DESTINATION_KIND.
pub const BLOCK_DST_XFER_BUFFER: u32 = 1;
pub const BLOCK_REQUEST_VERSION: u32 = 1;
/// Sectors one request may move: WASMOS_BLOCK_ZC_MAX_SECTORS in
/// `src/drivers/include/wasmos_driver_abi.h`.
pub const BLOCK_ZC_MAX_SECTORS: u32 = 128;

/// One block transfer, mirroring `wasmos_block_request_t` in
/// `src/drivers/include/wasmos_driver_abi.h`. Carried in a transfer buffer by
/// BLOCK_IPC_READ_REQ and BLOCK_IPC_WRITE_REQ.
///
/// The request says WHERE data goes and never carries the data: payload lands
/// directly in the named destination, which is what keeps a transfer zero-copy.
pub const BlockRequest = extern struct {
    version: u32 = BLOCK_REQUEST_VERSION,
    /// The device's `block` class instance; 0 means "the only device you serve".
    target: u32 = 0,
    lba: u64 = 0,
    sector_count: u32 = 0,
    /// BLOCK_DST_XFER_BUFFER, the only kind.
    dst_kind: u32 = BLOCK_DST_XFER_BUFFER,
    /// Zero: the word the retired kind 0 carried its physical address in.
    reserved: u32 = 0,
    /// The OBJECT id, for xfer_buffer read/write. A backend acts on it only
    /// when `bufferLentBorrow` says the request's sender lent it.
    dst_buffer_id: i32 = 0,
    /// The sender's record of its grant. A backend never maps it: it maps the
    /// borrow `bufferLentBorrow` answers.
    dst_borrow_id: i32 = 0,
    dst_offset: u32 = 0,
};

comptime {
    if (@sizeOf(BlockRequest) != 40) @compileError("BlockRequest size != 40");
    if (@offsetOf(BlockRequest, "lba") != 8) @compileError("BlockRequest.lba moved");
    if (@offsetOf(BlockRequest, "dst_kind") != 20) @compileError("BlockRequest.dst_kind moved");
    if (@offsetOf(BlockRequest, "dst_offset") != 36) @compileError("BlockRequest.dst_offset moved");
}

comptime {
    if (@sizeOf(BlockDescriptor) != 88 + BLOCK_LABEL_MAX + BLOCK_ID_MAX) {
        @compileError("BlockDescriptor size disagrees with wasmos_block_descriptor_t");
    }
    if (@offsetOf(BlockDescriptor, "lba_start") != 32) @compileError("lba_start moved");
    if (@offsetOf(BlockDescriptor, "type_guid") != 48) @compileError("type_guid moved");
    if (@offsetOf(BlockDescriptor, "part_guid") != 64) @compileError("part_guid moved");
    if (@offsetOf(BlockDescriptor, "label") != 88) @compileError("label moved");
    if (@offsetOf(BlockDescriptor, "canonical_id") != 232) @compileError("canonical_id moved");
    // Fingerprints of two real canonical ids, pinned to the values the C
    // implementation produces. tests/unit/test_block_descriptor.c asserts the
    // same numbers from the other side, so the pair fails the build if either
    // implementation drifts -- which matters because these are the addresses a
    // filesystem uses to find its disk, and a silent divergence means it never
    // does.
    if (blockFingerprint("block:ata:0") != 4118534846) @compileError("fnv ata:0 mismatch");
    if (blockFingerprint("block:virtio-blk:8") != 2695290355) @compileError("fnv virtio:8 mismatch");
    if (blockFingerprint("") != 0) @compileError("fnv empty must be 0");
}

/// FNV-1a 32 over `bytes`, and 0 for an empty slice.
///
/// What a service-class instance is DERIVED from. An instance must be unique per
/// provider and the registry REFUSES a second claim on a live one, so a provider
/// that hashes its own identity string needs nothing to allocate one for it and
/// two providers cannot disagree about which is which.
/// Audio (docs/architecture/39-audio.md); mirrors wasmos_driver_abi.h, which is
/// the authority.
pub const AUDIO_CLASS = "audio";
/// File chooser (wasmos_driver_abi.h is the authority).
pub const FILECHOOSER_NAME = "filechooser";
pub const FILECHOOSER_VERSION: u16 = 1;
pub const FILECHOOSER_FLAG_DIRECTORY: u32 = 0x1;

/// FILECHOOSER_IPC_OPEN_REQ's descriptor (wasmos_filechooser_request_t). Offsets
/// count from the region's start; the path list the answer writes at
/// `result_off` is absolute paths, each NUL-terminated, back to back.
pub const FileChooserRequest = extern struct {
    version: u16 align(1) = FILECHOOSER_VERSION,
    bytes: u16 align(1) = @sizeOf(FileChooserRequest),
    flags: u32 align(1) = 0,
    parent_window: u32 align(1) = 0,
    title_off: u32 align(1) = 0,
    title_len: u32 align(1) = 0,
    filter_off: u32 align(1) = 0,
    filter_len: u32 align(1) = 0,
    start_off: u32 align(1) = 0,
    start_len: u32 align(1) = 0,
    result_off: u32 align(1) = 0,
    result_cap: u32 align(1) = 0,
};

comptime {
    if (@sizeOf(FileChooserRequest) != 44) @compileError("FileChooserRequest layout");
}

pub const PCM_CLASS = "pcm";
pub const MIDI_CLASS = "midi";
pub const AUDIO_FMT_U8: u32 = 1;
pub const AUDIO_FMT_S16LE: u32 = 2;
pub const AUDIO_DIR_PLAYBACK: u32 = 1;
pub const PCM_RATE: u32 = 48000;
pub const PCM_CHANNELS: u32 = 2;
pub const PCM_FRAME_BYTES: u32 = 4;
pub const AUDIO_STREAM_OPEN_VERSION: u16 = 1;
pub const PCM_STREAM_OPEN_VERSION: u16 = 1;

/// AUDIO_IPC_OPEN_REQ's descriptor (wasmos_audio_stream_open_t).
pub const AudioStreamOpen = extern struct {
    version: u16 align(1) = AUDIO_STREAM_OPEN_VERSION,
    bytes: u16 align(1) = @sizeOf(AudioStreamOpen),
    direction: u32 align(1) = AUDIO_DIR_PLAYBACK,
    sample_format: u32 align(1) = 0,
    channels: u32 align(1) = 0,
    rate: u32 align(1) = 0,
    ring_buffer_id: u32 align(1) = 0,
    ring_borrow_id: u32 align(1) = 0,
    ring_bytes: u32 align(1) = 0,
};

/// PCM_IPC_OPEN_REQ's descriptor (wasmos_pcm_stream_open_t).
pub const PcmStreamOpen = extern struct {
    version: u16 align(1) = PCM_STREAM_OPEN_VERSION,
    bytes: u16 align(1) = @sizeOf(PcmStreamOpen),
    rate: u32 align(1) = PCM_RATE,
    channels: u32 align(1) = PCM_CHANNELS,
    sample_format: u32 align(1) = AUDIO_FMT_S16LE,
    period_bytes: u32 align(1) = 0,
    periods: u32 align(1) = 0,
    ring_buffer_id: u32 align(1) = 0,
    ring_borrow_id: u32 align(1) = 0,
    ring_bytes: u32 align(1) = 0,
};

comptime {
    if (@sizeOf(AudioStreamOpen) != 32) @compileError("AudioStreamOpen must match wasmos_audio_stream_open_t");
    if (@sizeOf(PcmStreamOpen) != 36) @compileError("PcmStreamOpen must match wasmos_pcm_stream_open_t");
}

pub fn fingerprint(bytes: []const u8) u32 {
    if (bytes.len == 0) return 0;
    var hash: u32 = 2166136261; // FNV offset basis
    for (bytes) |c| {
        hash ^= c;
        hash = hash *% 16777619; // FNV prime
    }
    return hash;
}

/// FNV-1a 32 over `id`: the `block` service class instance of a device whose
/// canonical id is that string. Must agree byte-for-byte with
/// wasmos_block_fingerprint() in `src/drivers/include/wasmos_driver_abi.h` —
/// the two compute the addresses C and Zig backends register under, and a
/// disagreement means a filesystem never finds its disk.
pub fn blockFingerprint(id: []const u8) u32 {
    return fingerprint(id);
}

/// Startup contract, mirroring `wasmos_spawn_info_t`.
const SPAWN_INFO_MAGIC: u32 = 0x57535049; // 'WSPI'
const SpawnInfo = extern struct {
    magic: u32 = 0,
    version: u32 = 0,
    header_size: u32 = 0,
    proc_endpoint: u32 = 0,
    tty: u32 = 0,
    module_count: u32 = 0,
    module_index: u32 = 0,
    args_off: u32 = 0,
    args_len: u32 = 0,
};

/// Longest startup-argument list a driver sees, matching libc's
/// WASMOS_STARTUP_ARGS_MAX; the process manager accepts at most 255 bytes.
const STARTUP_ARGS_MAX: usize = 256;

var g_spawn_info: SpawnInfo = .{};
var g_startup_args: [STARTUP_ARGS_MAX]u8 = @splat(0);
var g_startup_args_len: usize = 0;
var g_startup_loaded: bool = false;

/// Read this process's spawn info and startup arguments. Idempotent, and called
/// on demand by `procEndpoint` and `startupArgs`, so a driver never has to call
/// it -- unlike an application, a driver has no runtime entry that could.
fn loadStartup() void {
    if (g_startup_loaded) return;
    g_startup_loaded = true;

    const bid = abi.spawn_info_buffer();
    if (bid <= 0) return;
    if (abi.xfer_buffer_read(
        bid,
        @intCast(@intFromPtr(&g_spawn_info)),
        @intCast(@sizeOf(SpawnInfo)),
        0,
    ) != 0 or g_spawn_info.magic != SPAWN_INFO_MAGIC) {
        g_spawn_info = .{};
        return;
    }

    var n: usize = g_spawn_info.args_len;
    if (n == 0) return;
    if (n > STARTUP_ARGS_MAX) n = STARTUP_ARGS_MAX;
    if (abi.xfer_buffer_read(
        bid,
        @intCast(@intFromPtr(&g_startup_args[0])),
        @intCast(n),
        @intCast(g_spawn_info.args_off),
    ) != 0) return;
    // Bytes after the last NUL are an argument that was cut short.
    while (n > 0 and g_startup_args[n - 1] != 0) n -= 1;
    g_startup_args_len = n;
}

/// Build the service NAME a filesystem backend registers, for one serving
/// `mount`: `<prefix><mount>` when that fits in `out`, and `<prefix>` followed by
/// eight hex digits of the mount path's fingerprint when it does not.
///
/// Mirrors wasmos_svc_name_from_mount() in
/// `src/drivers/include/wasmos_driver_abi.h` and must produce the same bytes for
/// the same input; that header carries the reasoning for why the readable form
/// matters (the kernel's panic dump holds no other copy of a mount's identity)
/// and why the fallback exists (a mount path may be longer than a name).
///
/// `out` holds the name alone -- no terminator, since registerService takes a
/// slice. Returns the length written, or 0 when `out` cannot hold even the
/// fallback form.
pub fn serviceNameFromMount(out: []u8, prefix: []const u8, mount: []const u8) usize {
    if (out.len == 0 or prefix.len + 8 > out.len) return 0;
    @memcpy(out[0..prefix.len], prefix);
    var n = prefix.len;
    if (prefix.len + mount.len <= out.len) {
        @memcpy(out[n..][0..mount.len], mount);
        return n + mount.len;
    }
    const hash = fingerprint(mount);
    var i: usize = 0;
    while (i < 8) : (i += 1) {
        const shift: u5 = @intCast(28 - 4 * i);
        const nibble: u32 = (hash >> shift) & 0xF;
        out[n] = if (nibble < 10) @intCast('0' + nibble) else @intCast('a' + (nibble - 10));
        n += 1;
    }
    return n;
}

/// Ends this process with `status`, and does not return.
///
/// A driver normally never exits -- the libsys runner owns its loop -- so this
/// is for the one case that ends a driver's reason to exist: a backend told to
/// quiesce because the thing it served is being taken away. Exiting is what
/// RELEASES what the process holds, since both service tables are keyed on the
/// owner context: the class registry drops the provider and the process manager
/// frees the name, so whatever serves that role next can register them.
pub fn procExit(code: i32) noreturn {
    _ = abi.proc_exit(code);
    unreachable;
}

/// IPC endpoint of the process manager, or a negative value when this process
/// carries no spawn info (which for a driver means it was not launched by the
/// process manager and cannot register anything).
pub fn procEndpoint() i32 {
    loadStartup();
    if (g_spawn_info.magic != SPAWN_INFO_MAGIC) return -1;
    return @bitCast(g_spawn_info.proc_endpoint);
}

/// The startup-argument list the process manager passed at spawn time (each
/// argument followed by a NUL), empty when there was none. For a PCI-rule
/// spawn this is the matched device's identity -- see `findArg`.
pub fn startupArgs() []const u8 {
    loadStartup();
    return g_startup_args[0..g_startup_args_len];
}

/// Value of the first argument in the NUL-separated `args` list that starts
/// with `key` (`mount=`), or null when none does. The value is the rest of
/// that argument, spaces included.
///
/// This is how a PCI-matched driver learns which device it got: the device
/// manager packs the matched BAR/IRQ identity into the startup arguments
/// (`pci=00:04.0 vendor=1af4 device=1001 io=c040 irq=0b`) because a driver's
/// I/O grant is scoped to its device's window and does not reach the PCI
/// configuration ports a fresh bus scan would need.
pub fn findArg(args: []const u8, key: []const u8) ?[]const u8 {
    var i: usize = 0;
    while (i < args.len) {
        var end = i;
        while (end < args.len and args[end] != 0) end += 1;
        const arg = args[i..end];
        if (arg.len > key.len and startsWith(arg, key)) return arg[key.len..];
        i = end + 1;
    }
    return null;
}

fn startsWith(haystack: []const u8, needle: []const u8) bool {
    if (haystack.len < needle.len) return false;
    for (needle, 0..) |ch, i| {
        if (haystack[i] != ch) return false;
    }
    return true;
}

/// Parse exactly `digits` hexadecimal characters, or null when any of them is
/// not a hex digit or the slice is too short. Used to decode the fixed-width
/// fields of the PCI identity above, where a short value is a malformed
/// argument rather than a smaller number.
pub fn parseHex(s: []const u8, digits: usize) ?u32 {
    if (s.len < digits or digits == 0) return null;
    var value: u32 = 0;
    for (s[0..digits]) |ch| {
        const nibble: u32 = switch (ch) {
            '0'...'9' => ch - '0',
            'a'...'f' => 10 + (ch - 'a'),
            'A'...'F' => 10 + (ch - 'A'),
            else => return null,
        };
        value = (value << 4) | nibble;
    }
    return value;
}

// --- console ---------------------------------------------------------------

/// One line of driver log output, built in place and written by `end`.
///
/// Append pieces, then `end`. Content past the buffer is dropped rather than
/// growing it or splitting the line, so a log call can never fail or block.
/// `std.log` through `wasmos_io.zig` is the formatter for new code; it writes
/// each line in one console write the same way.
///
/// TODO(#573): the remaining drivers and services still format with Line and
/// `log`; once they use std.log, both are deleted.
pub const Line = struct {
    buf: [192]u8 = undefined,
    n: usize = 0,

    pub fn str(self: *Line, s: []const u8) *Line {
        for (s) |ch| {
            if (self.n >= self.buf.len) return self;
            self.buf[self.n] = ch;
            self.n += 1;
        }
        return self;
    }

    /// Append `v` in decimal.
    pub fn dec(self: *Line, v: u64) *Line {
        var digits: [20]u8 = undefined;
        var count: usize = 0;
        var rest = v;
        while (true) {
            digits[count] = @intCast('0' + (rest % 10));
            count += 1;
            rest /= 10;
            if (rest == 0) break;
        }
        while (count > 0) {
            count -= 1;
            _ = self.str(digits[count .. count + 1]);
        }
        return self;
    }

    /// Append `v` as exactly `digits` hexadecimal characters, zero-padded, with
    /// no `0x` prefix -- the register and identity values a driver logs are read
    /// against a fixed field width.
    pub fn hex(self: *Line, v: u64, digits: usize) *Line {
        const table = "0123456789ABCDEF";
        var i = digits;
        while (i > 0) {
            i -= 1;
            const nibble: usize = @intCast((v >> @intCast(i * 4)) & 0xF);
            _ = self.str(table[nibble .. nibble + 1]);
        }
        return self;
    }

    /// Terminate the line and write it to the console. The Line is reset, so it
    /// may be reused for the next line.
    pub fn end(self: *Line) void {
        if (self.n < self.buf.len) {
            self.buf[self.n] = '\n';
            self.n += 1;
        } else {
            self.buf[self.buf.len - 1] = '\n';
        }
        _ = abi.console_write(@intCast(@intFromPtr(&self.buf[0])), @intCast(self.n));
        self.n = 0;
    }
};

/// Write one complete line with no formatting.
pub fn log(s: []const u8) void {
    var line = Line{};
    _ = line.str(s);
    line.end();
}

// --- IPC -------------------------------------------------------------------

/// A decoded IPC message, in the layout ipc_recv_messages writes and the event
/// loop delivers (wasmos_ipc_message_t, `coroutine.IpcMessage`). Declared here so `call` can return one without a
/// driver having to import the coroutine bindings for a bring-up request.
pub const Message = extern struct {
    type: i32 = 0,
    request_id: i32 = 0,
    arg0: i32 = 0,
    arg1: i32 = 0,
    arg2: i32 = 0,
    arg3: i32 = 0,
    source: i32 = 0,
    destination: i32 = 0,
};

comptime {
    if (@sizeOf(Message) != 32) @compileError("Message must match wasmos_ipc_message_t");
}

/// Block until a message is queued on `endpoint` and receive it: one
/// ipc_recv_messages host call. Returns null on a receive error.
fn recvMessage(endpoint: i32) ?Message {
    var message: Message = .{};
    if (abi.ipc_recv_messages(endpoint, @intCast(@intFromPtr(&message)), @sizeOf(Message)) <= 0) return null;
    return message;
}

/// Send one message, yielding and retrying while the destination queue is full.
/// Returns 0, or the kernel's negative send status.
pub fn send(dest: i32, src: i32, msg_type: i32, request_id: i32, arg0: i32, arg1: i32, arg2: i32, arg3: i32) i32 {
    var tries: u32 = 0;
    while (true) {
        const rc = abi.ipc_send(dest, src, msg_type, request_id, arg0, arg1, arg2, arg3);
        if (rc == 0) return 0;
        tries += 1;
        if (rc != IPC_ERR_FULL or tries >= IPC_SEND_RETRY_LIMIT) return rc;
        _ = abi.sched_yield();
    }
}

/// Register that the end of whoever owns `awaited` now is owed to `waiter`, as a
/// WASMOS_IPC_HANGUP naming `awaited` in arg0 (docs/architecture/09, "Peer
/// Hangup"). One record per (waiter, awaited) pair; registering it again
/// changes nothing. Returns
/// 0, or WASMOS_NOENT when `awaited` has no live owner -- an end whose hangup
/// may still be queued -- so a caller learns the peer is gone before it sends to
/// an endpoint id someone else may own next. The `ipc_peer_await` host call,
/// which C reaches as `wasmos_ipc_peer_await`.
pub fn peerAwait(waiter: i32, awaited: i32) i32 {
    return abi.ipc_peer_await(waiter, awaited);
}

/// Synchronous request/reply, for BRING-UP ONLY: send from `reply_ep` to
/// `dest`, then BLOCK on `reply_ep` until the matching reply arrives.
///
/// A running driver must not call this. It is here for the window before the
/// coroutine runtime exists -- `prepare` resolving a bus service, claiming an
/// MSI vector, registering the service -- where there is no future to await on
/// because there is no runtime to await in. Once the runtime is pumping, a
/// request belongs on the event loop as an IpcFuture, which is why the drain
/// and select helpers a hand-rolled loop would need are deliberately NOT part
/// of this module.
///
/// Only a message carrying this `request_id` AND sent from `dest` is accepted;
/// every other message that lands on `reply_ep` meanwhile is consumed and
/// DISCARDED. `reply_ep` must therefore be a private reply endpoint, never a
/// live service endpoint. There is no timeout: a peer that never answers blocks
/// the caller indefinitely.
pub fn call(dest: i32, reply_ep: i32, msg_type: i32, request_id: i32, arg0: i32, arg1: i32, arg2: i32, arg3: i32) ?Message {
    if (send(dest, reply_ep, msg_type, request_id, arg0, arg1, arg2, arg3) != 0) return null;
    while (true) {
        const message = recvMessage(reply_ep) orelse return null;
        if (message.request_id == request_id and message.source == dest) return message;
    }
}

// --- transfer buffers ------------------------------------------------------

/// Copy `bytes` into the transfer buffer `buffer_id` at `offset`. The buffer is
/// either this process's own or one a client borrowed to it; the kernel admits
/// the write on the strength of that grant. Returns true on success.
pub fn bufferWrite(buffer_id: i32, bytes: []const u8, offset: u32) bool {
    if (bytes.len == 0) return true;
    return abi.xfer_buffer_write(
        buffer_id,
        @intCast(@intFromPtr(&bytes[0])),
        @intCast(bytes.len),
        @intCast(offset),
    ) == 0;
}

/// Acquire a transfer buffer of at least `len` bytes and fill it with `bytes`
/// at offset 0. Returns the owned buffer id, which the caller must release with
/// `bufferRelease` once the request that names it has completed.
fn bufferStage(bytes: []const u8) ?i32 {
    const bid = abi.xfer_buffer_acquire(@intCast(bytes.len));
    if (bid < 0) return null;
    if (!bufferWrite(bid, bytes, 0)) {
        _ = abi.xfer_buffer_release(bid);
        return null;
    }
    return bid;
}

pub fn bufferRelease(buffer_id: i32) void {
    _ = abi.xfer_buffer_release(buffer_id);
}

/// Grant flags for `bufferBorrow`, matching WASMOS_BUFFER_GRANT_* in
/// `src/drivers/include/wasmos_driver_abi.h`.
pub const BUFFER_GRANT_READ: i32 = 0x1;
pub const BUFFER_GRANT_WRITE: i32 = 0x2;

/// Copy `@sizeOf(T)` bytes out of transfer buffer `buffer_id` at `offset` into
/// `out`. The buffer is either this process's own or one a client borrowed to
/// it; the kernel admits the read on the strength of that grant. Returns true on
/// success.
pub fn bufferRead(buffer_id: i32, out: anytype, offset: i32) bool {
    const T = @typeInfo(@TypeOf(out)).pointer.child;
    return abi.xfer_buffer_read(
        buffer_id,
        @intCast(@intFromPtr(out)),
        @intCast(@sizeOf(T)),
        offset,
    ) == 0;
}

/// Copy `out.len` bytes out of transfer buffer `buffer_id` at `offset` into
/// `out`. The slice form of `bufferRead`, for a payload whose length is a runtime
/// value -- a path, a file's bytes -- rather than a struct's size. Returns true
/// on success.
pub fn bufferReadBytes(buffer_id: i32, out: []u8, offset: i32) bool {
    if (out.len == 0) return true;
    return abi.xfer_buffer_read(
        buffer_id,
        @intCast(@intFromPtr(&out[0])),
        @intCast(out.len),
        offset,
    ) == 0;
}

/// FS_IPC_READDIR_REQ's backend leg (abi/opcodes.yaml): the record fs-manager
/// puts at the start of the buffer it lends a backend READ, the mount-relative
/// path following it. Mirrors wasmos_fs_readdir_desc_t in
/// src/drivers/include/wasmos_driver_abi.h.
pub const FS_READDIR_DESC_VERSION: u32 = 1;
pub const FsReaddirDesc = extern struct {
    version: u32,
    path_len: u32,
    out_buffer_id: i32,
    out_cap: u32,
    cursor: u32,
    reserved: u32,
};
comptime {
    if (@sizeOf(FsReaddirDesc) != 24) @compileError("FsReaddirDesc is part of the FS_IPC_READDIR_REQ ABI");
}

/// The fs requests' SQ payloads on a completion channel, one encoding for the
/// client hop and the backend hop (docs/architecture/33-completion-ports.md,
/// "Request payloads"). Mirror wasmos_fs_path_req_t, wasmos_fs_fd_req_t,
/// wasmos_fs_write_req_t and wasmos_fs_readdir_req_t in
/// src/drivers/include/wasmos_driver_abi.h.
///
/// OPEN, STAT, UNLINK, MKDIR, RMDIR, RENAME, SYMLINK, CHDIR, READLINK,
/// READ_PATH: followed by `path_len` path bytes; RENAME and SYMLINK add a NUL
/// and `second_len` bytes. `path_len` 0 names the root for CHDIR only;
/// `flags` is OPEN's O_* or STAT's FS_PATH_NOFOLLOW; `opener_context` is 0 on
/// the client hop and, on the backend hop, the client an OPEN is for.
pub const FsPathReq = extern struct {
    path_len: u32,
    flags: u32,
    second_len: u32,
    opener_context: u32,
};
/// READ, SEEK, CLOSE. A READ names no count: the request's result_max is the
/// count. `arg1`/`arg2` are FS_IPC_SEEK_REQ's for a SEEK, else 0.
pub const FsFdReq = extern struct {
    fd: u32,
    arg1: u32,
    arg2: u32,
    reserved: u32,
};
/// WRITE: followed by `length` bytes when `data_buffer_id` is 0; else the
/// bytes start at `data_offset` of a buffer lent READ to the receiver.
pub const FsWriteReq = extern struct {
    fd: u32,
    length: u32,
    data_buffer_id: u32,
    data_offset: u32,
};
/// READDIR: `path_len` 0 on the client hop (the working directory is listed);
/// on the backend hop the mount-relative path follows.
pub const FsReaddirReq = extern struct {
    cursor: u32,
    path_len: u32,
};
comptime {
    if (@sizeOf(FsPathReq) != 16) @compileError("FsPathReq is part of the fs channel ABI");
    if (@sizeOf(FsFdReq) != 16) @compileError("FsFdReq is part of the fs channel ABI");
    if (@sizeOf(FsWriteReq) != 16) @compileError("FsWriteReq is part of the fs channel ABI");
    if (@sizeOf(FsReaddirReq) != 8) @compileError("FsReaddirReq is part of the fs channel ABI");
}

/// What an fs backend believes, and from whom: the binding of the C unit
/// src/drivers/fs/common/fs_backend_trust.{c,h}, which a Zig backend builds in
/// as it builds chan.c (docs/architecture/33-completion-ports.md, "What a
/// backend believes, and from whom"). One implementation serves C and Zig
/// backends alike; the contract of every entry is the header's. A unit is
/// created on the C heap (`create`), so its layout stays the C unit's own.
pub const trust = struct {
    pub const Trust = opaque {};

    pub const RESERVE_DEFAULT: u32 = 3;
    pub const RESERVE_SYSFS: u32 = 19;
    pub const POOL: u32 = 2;

    pub const INFO_IPC: u32 = 1;
    pub const INFO_CHAN: u32 = 2;

    /// A channel request's handle reference (wasmos_sys_chan_req_ref_t).
    pub const ReqRef = extern struct {
        index: u32,
        generation: u32,
    };

    /// One BACKEND_INFO owed an answer (fsbt_info_t): the message as received
    /// (`INFO_IPC`) or the request's reference (`INFO_CHAN`), and the asker's
    /// context.
    pub const Info = extern struct {
        kind: u32,
        context: u32,
        msg: Message,
        ref: ReqRef,
    };

    pub const AnswerFn = *const fn (user: ?*anyopaque, info: *const Info, from_holder: c_int) callconv(.c) void;
    pub const ReadyFn = *const fn (user: ?*anyopaque) callconv(.c) void;

    /// The backend's side (fsbt_ops_t).
    pub const Ops = extern struct {
        answer_info: ?AnswerFn,
        ready: ?ReadyFn,
    };

    /// The channel sizes a backend accepts (FSBT_LIMIT_*).
    pub const LIMIT_SQ_BYTES: u32 = 16384;
    pub const LIMIT_CQ_ENTRIES: u32 = 64;
    pub const LIMIT_INLINE_BYTES: u32 = 256;
    pub const LIMIT_MAX_REQUEST: u32 = 4064;

    pub extern fn fsbt_limits(out: *anyopaque, reserve: u32) void;
    pub extern fn fsbt_create(ops: *const Ops, user: ?*anyopaque, svc: ?*anyopaque, reserve: u32) ?*Trust;
    pub extern fn fsbt_watch_start_loop(t: *Trust, loop: *anyopaque, proc_endpoint: i32) i32;
    pub extern fn fsbt_bind(t: *Trust, endpoint: i32) void;
    pub extern fn fsbt_on_hangup(t: *Trust, arg0: u32, arg1: u32) void;
    pub extern fn fsbt_bound(t: *const Trust) c_int;
    pub extern fn fsbt_is_ready(t: *const Trust) c_int;
    pub extern fn fsbt_on_open(t: *Trust, chan: *const anyopaque, context: u32) i32;
    pub extern fn fsbt_on_drop(t: *Trust, chan: *const anyopaque) void;
    pub extern fn fsbt_backend_info(t: *Trust, info: *const Info) i32;
    pub extern fn fsbt_opener_of(t: *const Trust, context: u32, claimed: u32) u32;
    pub extern fn fsbt_may_unmount(t: *const Trust, context: u32) c_int;

    /// The limits a backend serves its channel with (fsbt_limits) into `out`,
    /// a `chan.Limits`: the fs protocol, the LIMIT_* sizes, `reserve`
    /// channels per context.
    pub fn limits(out: *anyopaque, reserve: u32) void {
        fsbt_limits(out, reserve);
    }
    /// A unit set up unbound; `svc` is the backend's channel service (a
    /// `chan.Service`), whose deferred offers re-run at the bind. Null when
    /// the C heap is exhausted.
    pub fn create(ops: *const Ops, user: ?*anyopaque, svc: ?*anyopaque, reserve: u32) ?*Trust {
        return fsbt_create(ops, user, svc, reserve);
    }
    /// Follow `fs.vfs` through the libsys service watch on `loop` (a
    /// `coroutine.EventLoop` with no watch set of its own).
    pub fn watchStart(t: *Trust, loop: *anyopaque, proc_endpoint: i32) i32 {
        return fsbt_watch_start_loop(t, loop, proc_endpoint);
    }
    pub fn bind(t: *Trust, endpoint: i32) void {
        fsbt_bind(t, endpoint);
    }
    /// A WASMOS_IPC_HANGUP the backend received, by its arguments.
    pub fn onHangup(t: *Trust, arg0: u32, arg1: u32) void {
        fsbt_on_hangup(t, arg0, arg1);
    }
    pub fn bound(t: *const Trust) bool {
        return fsbt_bound(t) != 0;
    }
    pub fn ready(t: *const Trust) bool {
        return fsbt_is_ready(t) != 0;
    }
    /// The channel service's on_open: 0, `chan.DEFER` or WASMOS_NOMEM.
    pub fn onOpen(t: *Trust, chan: *const anyopaque, context: u32) i32 {
        return fsbt_on_open(t, chan, context);
    }
    pub fn onDrop(t: *Trust, chan: *const anyopaque) void {
        fsbt_on_drop(t, chan);
    }
    pub fn backendInfo(t: *Trust, info: *const Info) i32 {
        return fsbt_backend_info(t, info);
    }
    pub fn openerOf(t: *const Trust, context: u32, claimed: u32) u32 {
        return fsbt_opener_of(t, context, claimed);
    }
    pub fn mayUnmount(t: *const Trust, context: u32) bool {
        return fsbt_may_unmount(t, context) != 0;
    }

    pub extern fn fsbt_may_serve(t: *const Trust, context: u32) i32;

    /// Whether a channel request other than BACKEND_INFO from `context` is
    /// served (fsbt_may_serve): 0 from the `fs.vfs` holder's context;
    /// chan.DEFER while the name is unbound, which on_request returns so the
    /// record waits in its SQ until the bind; WASMOS_ERR_FS_NOT_AUTHORIZED
    /// from any other context, which the request completes with.
    pub fn mayServe(t: *const Trust, context: u32) i32 {
        return fsbt_may_serve(t, context);
    }
};

/// A backend's side of FS_IPC_READDIR_REQ: the Zig form of
/// src/drivers/include/wasmos/fs_listing.h, with the same contract. `begin`
/// reads an IPC request (on a channel, `initBuffer` or `initInline` sets up
/// the request's result target); the backend offers every entry in its own stable order to
/// `add` until it returns false; then it answers `failure()` as an error, or
/// FS_IPC_RESP with `reply()`'s bytes, entries and next cursor (0 once the
/// directory has been listed to its end). A line is the name, "/" for a
/// directory or "/@" for a symbolic link, and a '\n', written whole into the
/// client's buffer; entries before the request's cursor are counted and skipped.
/// Both markers begin with '/', which no name can contain, so a name ending in
/// '@' is never taken for a link.
pub const FsListing = struct {
    pub const NAME_MAX: usize = 255;

    /// What an entry is, which decides the marker its line ends in.
    pub const Kind = enum { file, dir, link };

    /// The buffer the lines go into, from offset `base`, when `sink` is null.
    buffer: i32 = -1,
    base: u32 = 0,
    /// Memory the lines go into instead (a channel's INLINE target), `cap`
    /// bytes long.
    sink: ?[*]u8 = null,
    cap: u32 = 0,
    cursor: u32 = 0,
    index: u32 = 0,
    bytes: u32 = 0,
    entries: u32 = 0,
    full: bool = false,
    err: i32 = 0,

    /// A chunk of at most `cap` bytes into `buffer` from offset `base`,
    /// skipping the first `cursor` entries: a channel's ATTACHED or SLICE
    /// target (chan.Service.resultTarget), whose buffer the library checked is
    /// lent to this backend WRITE.
    pub fn initBuffer(self: *FsListing, buffer: i32, base: u32, cap: u32, cursor: u32) void {
        self.* = .{ .buffer = buffer, .base = base, .cap = cap, .cursor = cursor };
    }

    /// A chunk into `sink`, memory of the caller's whose bytes the completion
    /// carries inline, skipping the first `cursor` entries.
    pub fn initInline(self: *FsListing, sink: []u8, cursor: u32) void {
        self.* = .{ .sink = sink.ptr, .cap = @intCast(sink.len), .cursor = cursor };
    }

    /// Read the descriptor from `buffer` (`size` bytes) and the path after it
    /// into `path`. The client's buffer must have been lent to this backend
    /// WRITE by `requester_context`, the owner of the request's source endpoint
    /// (fs-manager). Returns the path, or the packed code to answer with:
    /// FS_BAD_ARGS, FS_PATH_TOO_LONG, FS_BUFFER or FS_NOT_LENT.
    pub fn begin(self: *FsListing, buffer: i32, size: i32, requester_context: i32, path: []u8) union(enum) { ok: []const u8, err: i32 } {
        self.* = .{};
        var desc: FsReaddirDesc = undefined;
        const desc_size: u32 = @sizeOf(FsReaddirDesc);
        if (size < 0 or @as(u32, @intCast(size)) < desc_size or path.len == 0) {
            return .{ .err = status.WASMOS_ERR_FS_BAD_ARGS };
        }
        if (!bufferRead(buffer, &desc, 0)) return .{ .err = status.WASMOS_ERR_FS_BUFFER };
        if (desc.version != FS_READDIR_DESC_VERSION or desc.out_cap == 0 or
            desc.out_cap > 0x7FFF_FFFF or desc.path_len > @as(u32, @intCast(size)) - desc_size)
        {
            return .{ .err = status.WASMOS_ERR_FS_BAD_ARGS };
        }
        if (desc.path_len >= path.len) return .{ .err = status.WASMOS_ERR_FS_PATH_TOO_LONG };
        const out = path[0..desc.path_len];
        if (!bufferReadBytes(buffer, out, @intCast(desc_size))) {
            return .{ .err = status.WASMOS_ERR_FS_BUFFER };
        }
        if (requester_context <= 0 or
            abi.xfer_buffer_lent_by(desc.out_buffer_id, requester_context, BUFFER_GRANT_WRITE) != 0)
        {
            return .{ .err = status.WASMOS_ERR_FS_NOT_LENT };
        }
        self.buffer = desc.out_buffer_id;
        self.cap = desc.out_cap;
        self.cursor = desc.cursor;
        return .{ .ok = out };
    }

    /// Offer the next entry. False once the chunk is complete or the listing
    /// failed: an entry that does not fit ends the chunk before it, one that
    /// does not fit an empty chunk fails with FS_SPAN_TOO_SMALL, and a name
    /// longer than NAME_MAX with FS_NAME.
    pub fn add(self: *FsListing, name: []const u8, kind: Kind) bool {
        if (self.full or self.err != 0) return false;
        if (self.index < self.cursor) {
            self.index += 1;
            return true;
        }
        if (name.len == 0 or name.len > NAME_MAX) {
            self.err = status.WASMOS_ERR_FS_NAME;
            return false;
        }
        var line: [NAME_MAX + 3]u8 = undefined;
        var n: usize = name.len;
        @memcpy(line[0..n], name);
        switch (kind) {
            .dir => {
                line[n] = '/';
                n += 1;
            },
            .link => {
                line[n] = '/';
                line[n + 1] = '@';
                n += 2;
            },
            .file => {},
        }
        line[n] = '\n';
        n += 1;
        if (n > self.cap - self.bytes) {
            self.full = true;
            if (self.entries == 0) self.err = status.WASMOS_ERR_FS_SPAN_TOO_SMALL;
            return false;
        }
        if (self.sink) |sink| {
            @memcpy(sink[self.bytes..][0..n], line[0..n]);
        } else if (!bufferWrite(self.buffer, line[0..n], self.base + self.bytes)) {
            self.err = status.WASMOS_ERR_FS_BUFFER;
            return false;
        }
        self.bytes += @intCast(n);
        self.entries += 1;
        self.index += 1;
        return true;
    }

    /// 0, or the packed code the backend answers with.
    pub fn failure(self: *const FsListing) i32 {
        return self.err;
    }

    /// FS_IPC_RESP words of a listing that succeeded: bytes, entries, next.
    pub fn reply(self: *const FsListing) [3]i32 {
        return .{
            @intCast(self.bytes),
            @intCast(self.entries),
            if (self.full) @intCast(self.index) else 0,
        };
    }
};

/// The context that owns `endpoint`, positive, or the kernel's negative code when
/// none does: WASMOS_NOENT for an endpoint that does not exist or that the kernel
/// owns, WASMOS_INVAL for a negative handle.
pub fn endpointOwner(endpoint: i32) i32 {
    return abi.ipc_endpoint_owner(endpoint);
}

/// Bytes one transfer buffer holds, which is the ceiling on any single-message
/// payload: a request naming more than this is refused rather than truncated.
/// Reports 0 when the host call fails, so a caller sizing a transfer against it
/// moves nothing rather than moving a guessed amount.
pub fn xferBufferSize() usize {
    const size = abi.xfer_buffer_size();
    return if (size <= 0) 0 else @intCast(size);
}

/// Acquire a transfer buffer of at least `len` bytes, left zeroed. The caller
/// owns it and must release it with `bufferRelease`.
pub fn bufferAcquire(len: usize) ?i32 {
    const bid = abi.xfer_buffer_acquire(@intCast(len));
    return if (bid < 0) null else bid;
}

/// Lend this process's buffer `buffer_id` to whoever owns `grantee_endpoint`
/// with `flags` rights, returning the grantee's borrow id.
///
/// Each call allocates its own borrow slot, so a server that re-grants the same
/// buffer to the same client on every request accumulates them; grant once per
/// client and let it address the buffer by object id afterwards, which any
/// grantee may do.
///
/// A borrow is held per CONTEXT: the kernel resolves the endpoint to its owning
/// process and allows one active borrow per object per process, so granting the
/// same buffer to a second endpoint of a client that already holds one returns
/// ALREADY_BORROWED. That is a sign the buffer is on the wrong side of the
/// exchange -- the CLIENT owns a transfer buffer and lends it to the server for
/// one request (docs/architecture/12-dma-transfers.md), which is the shape that
/// needs no such bookkeeping.
pub fn bufferBorrow(grantee_endpoint: i32, buffer_id: i32, flags: i32) ?i32 {
    const borrow = abi.xfer_buffer_borrow(grantee_endpoint, buffer_id, flags);
    return if (borrow < 0) null else borrow;
}

/// Sub-grant a borrow this process HOLDS to a further context, returning the
/// downstream borrow id.
///
/// What a PROXY needs. A borrow is held per context, so a server handed a
/// client's buffer cannot pass the client's own borrow id to a third process --
/// that id names a grant between the client and this server, and nothing
/// resolves it for anyone else. Reborrowing mints a distinct handle for the
/// grantee, within this borrow's own rights: `flags` may narrow them and may
/// never widen them.
///
/// Lifetime is a chain, not a copy. Dropping the upstream borrow -- or the owner
/// releasing the object -- cascade-revokes every reborrow beneath it, so a
/// grantee cannot outlive the grant it came from.
pub fn bufferReborrow(grantee_endpoint: i32, borrow_id: i32, flags: i32) ?i32 {
    const downstream = abi.xfer_buffer_reborrow(grantee_endpoint, borrow_id, flags);
    return if (downstream < 0) null else downstream;
}

/// Drop one (re)borrow this process holds, cascade-revoking anything reborrowed
/// from it.
pub fn bufferUnborrow(borrow_id: i32) void {
    _ = abi.xfer_buffer_unborrow(borrow_id);
}

/// Map a buffer this process OWNS into its linear memory and return the window.
/// Idempotent per buffer; the window detaches on `bufferUnmap`, a release, or
/// an ownership transfer (docs/architecture/12-dma-transfers.md, "CPU
/// windows").
pub fn bufferMap(buffer_id: i32) ?[*]u8 {
    const offset = abi.xfer_buffer_map(buffer_id);
    if (offset < 0) return null;
    return @ptrFromInt(@as(usize, @intCast(offset)));
}

pub fn bufferUnmap(buffer_id: i32) void {
    _ = abi.xfer_buffer_unmap(buffer_id);
}

/// Map the buffer behind a borrow this process HOLDS, with `flags` access
/// (BUFFER_GRANT_READ, or READ|WRITE) within the borrow's rights. The window
/// lives as long as the borrow: when the lender unborrows, or the owner
/// releases the buffer or exits, the kernel revokes it: it reads zeros and
/// its range stays reserved, refused to a new map, until bufferUnmapBorrow.
pub fn bufferMapBorrow(borrow_id: i32, flags: i32) ?[*]u8 {
    const offset = abi.xfer_buffer_map_borrow(borrow_id, flags);
    if (offset < 0) return null;
    return @ptrFromInt(@as(usize, @intCast(offset)));
}

pub fn bufferUnmapBorrow(borrow_id: i32) void {
    _ = abi.xfer_buffer_unmap_borrow(borrow_id);
}

/// Whether the process owning `requester_endpoint` lent this process
/// `buffer_id` with at least `flags`. A server asks before acting on a buffer a
/// request names, so one client cannot have it read another client's buffer.
pub fn bufferLentBy(buffer_id: i32, requester_endpoint: i32, flags: i32) bool {
    const ctx = endpointOwner(requester_endpoint);
    if (ctx <= 0) return false;
    return abi.xfer_buffer_lent_by(buffer_id, ctx, flags) == 0;
}

/// Whether context `lender` lent this process `buffer_id` with at least
/// `flags`: bufferLentBy for a requester known by its context, such as a
/// channel's client (wasmos/chan.h, `client_context`).
pub fn bufferLentByContext(buffer_id: i32, lender: i32, flags: i32) bool {
    if (lender <= 0) return false;
    return abi.xfer_buffer_lent_by(buffer_id, lender, flags) == 0;
}

/// The borrow this process holds on `buffer_id` when the owner of
/// `requester_endpoint` granted it with at least `flags` -- the kernel's answer
/// (`xfer_buffer_lent_borrow`), never an id the requester named -- or
/// `error.NotLent` when it did not: a non-positive id, an endpoint with no
/// owner, or any refusal of the kernel's. A server maps or reborrows exactly
/// this borrow, so one client cannot have it act on another client's grant.
/// Every caller answers the refusal with its own domain's code
/// (`block_dev.NOT_LENT`), so the kernel's reason is not passed through.
pub fn bufferLentBorrow(buffer_id: i32, requester_endpoint: i32, flags: i32) error{NotLent}!i32 {
    if (buffer_id <= 0) return error.NotLent;
    const ctx = endpointOwner(requester_endpoint);
    if (ctx <= 0) return error.NotLent;
    const borrow = abi.xfer_buffer_lent_borrow(buffer_id, ctx, flags);
    if (borrow <= 0) return error.NotLent;
    return borrow;
}

/// A READ|WRITE window on a buffer a requester lent this process.
pub const LentWindow = struct {
    /// The borrow the kernel resolved (`xfer_buffer_lent_borrow`), never an id
    /// the requester named: unmap the window by it.
    borrow: i32,
    base: [*]u8,
};

/// Map the buffer `buffer_id` that the owner of `requester_endpoint` lent this
/// process READ|WRITE, when its first `bytes` lie inside it. The borrow is the
/// one the kernel says that requester granted, so a client cannot name another
/// client's grant; the extent is proven by reading the buffer's byte at
/// `bytes - 1` (xfer_buffer_read refuses a range past the real end), so a
/// window can be trusted to `bytes` and no further.
pub fn mapLentBuffer(requester_endpoint: i32, buffer_id: i32, bytes: u32) ?LentWindow {
    // A transfer buffer holds at most 16 MiB (XFER_TRANSFER_MAX_SIZE).
    if (bytes == 0 or bytes > (16 << 20)) return null;
    const ctx = endpointOwner(requester_endpoint);
    if (ctx <= 0) return null;
    const flags = BUFFER_GRANT_READ | BUFFER_GRANT_WRITE;
    const borrow = abi.xfer_buffer_lent_borrow(buffer_id, ctx, flags);
    if (borrow <= 0) return null;
    var last: [1]u8 = undefined;
    if (!bufferReadBytes(buffer_id, &last, @intCast(bytes - 1))) return null;
    const base = bufferMapBorrow(borrow, flags) orelse return null;
    return .{ .borrow = borrow, .base = base };
}

// --- service registry ------------------------------------------------------

/// Reply endpoint for the registry handshakes below, created once and reused.
///
/// It is deliberately not the service endpoint: `call` matches one reply and
/// discards everything else that arrives meanwhile, so running it on a live
/// service endpoint would silently drop a client's first request.
var g_registry_reply_ep: i32 = -1;

/// The private reply endpoint above, for a driver's own synchronous requests
/// during bring-up -- resolving a bus service, programming an MSI vector. It is
/// the endpoint those calls belong on for the same reason the registry
/// handshakes use it, and sharing one costs nothing because bring-up is
/// sequential. Negative when no endpoint could be created.
pub fn privateReplyEndpoint() i32 {
    return registryReplyEndpoint();
}

fn registryReplyEndpoint() i32 {
    if (g_registry_reply_ep < 0) g_registry_reply_ep = abi.ipc_create_endpoint();
    return g_registry_reply_ep;
}

/// Pack up to 16 characters of a service name into four IPC argument words,
/// four bytes each, little end first. Unused positions stay zero, so a shorter
/// name is zero-padded and a 16-character one travels without a terminator;
/// anything longer is truncated to its first 16 bytes. Mirrors
/// wasmos_ipc_pack_name16.
pub fn packName16(name: []const u8) [4]i32 {
    var args = [4]i32{ 0, 0, 0, 0 };
    var i: usize = 0;
    while (i < name.len and i < 16) : (i += 1) {
        const slot = i / 4;
        const shift: u5 = @intCast((i % 4) * 8);
        args[slot] |= @as(i32, name[i]) << shift;
    }
    return args;
}

/// Resolve a service by name through the process manager, retrying `attempts`
/// times and yielding between tries so a service that has not registered yet
/// gets a chance to run. Returns its endpoint, or null once the attempts are
/// exhausted. Each attempt consumes one request id from `request_id_base`.
pub fn lookupService(proc_endpoint: i32, name: []const u8, request_id_base: i32, attempts: i32) ?i32 {
    const reply_ep = privateReplyEndpoint();
    if (reply_ep < 0) return null;
    const args = packName16(name);
    const tries = if (attempts > 0) attempts else 1;
    var i: i32 = 0;
    while (i < tries) : (i += 1) {
        if (call(
            proc_endpoint,
            reply_ep,
            op.SVC_IPC_LOOKUP_REQ,
            request_id_base + i,
            args[0],
            args[1],
            args[2],
            args[3],
        )) |reply| {
            // The registry reports "no such service" as an all-ones endpoint,
            // which is a valid reply rather than a failed call.
            if (reply.type == op.SVC_IPC_LOOKUP_RESP and @as(u32, @bitCast(reply.arg0)) != 0xFFFFFFFF) {
                return reply.arg0;
            }
        }
        // Bring-up only, and bounded: a service that has not registered yet
        // needs the scheduler to run it before the next attempt can succeed.
        _ = abi.sched_yield();
    }
    return null;
}

// --- message-signalled interrupts ------------------------------------------

/// The interrupt-controller address/data pair that makes a device raise a
/// vector, plus the vector itself. Layout mirrors `wasmos_msi_desc_t`.
///
/// A driver forwards the pair verbatim to the bus driver that owns config space
/// and never interprets it: the kernel owns the vector namespace but never
/// touches the device, and the bus driver touches the device but does not
/// allocate vectors.
pub const MsiDesc = extern struct {
    address_lo: u32 = 0,
    address_hi: u32 = 0,
    data: u32 = 0,
    vector: u32 = 0,
};

/// Allocate one MSI vector and bind it to `endpoint`, which must be owned by
/// the caller. Returns the descriptor to hand to the bus driver, or null on
/// failure. Requires the `irq.route` capability.
///
/// Unlike an IRQ line an MSI vector is edge-triggered and exclusively owned, so
/// its events need no `irqAck` and the vector is never masked -- none of the
/// shared-line ceremony applies. Events arrive as MSI_EVENT_TYPE with arg0 set
/// to the table entry the driver programmed, i.e. which of its own interrupt
/// sources fired.
pub fn msiAlloc(endpoint: i32) ?MsiDesc {
    var desc = MsiDesc{};
    if (abi.msi_alloc(endpoint, @intCast(@intFromPtr(&desc))) != 0) return null;
    return desc;
}

/// Release an MSI vector allocated by this process. Mask the device's table
/// entry first (the bus driver's unbind), or the device can raise a vector that
/// has been handed to someone else.
pub fn msiFree(vector: u32) void {
    _ = abi.msi_free(@intCast(vector));
}

/// IPC message type the kernel sends for an MSI event
/// (WASMOS_IPC_MSI_EVENT_TYPE, abi/opcodes.yaml).
pub const MSI_EVENT_TYPE: i32 = op.WASMOS_IPC_MSI_EVENT_TYPE;

fn copyName(dst: []u8, name: []const u8) void {
    var i: usize = 0;
    while (i + 1 < dst.len and i < name.len and name[i] != 0) : (i += 1) dst[i] = name[i];
    dst[i] = 0;
}

/// Publish `service_endpoint` to the process manager under the concrete name
/// `name` and, when `class_name` is non-empty, under the virtual class as
/// provider `instance`. Returns the assigned service handle, or null on
/// failure.
///
/// Prefer a class for a backend-neutral driver: a client that looks the class up
/// finds whichever provider is present without naming this driver. Claiming a
/// class requires the `svc.class` capability in the manifest -- the process
/// manager gates the claim on it.
pub fn registerService(proc_endpoint: i32, service_endpoint: i32, name: []const u8, class_name: []const u8, instance: u32, request_id: i32) ?i32 {
    const reply_ep = registryReplyEndpoint();
    if (reply_ep < 0) return null;

    var desc = SvcRegisterDesc{ .service_endpoint = @bitCast(service_endpoint), .instance = instance };
    copyName(&desc.name, name);
    copyName(&desc.class_name, class_name);

    const raw: [*]const u8 = @ptrCast(&desc);
    const bid = bufferStage(raw[0..@sizeOf(SvcRegisterDesc)]) orelse return null;
    defer bufferRelease(bid);

    const reply = call(
        proc_endpoint,
        reply_ep,
        op.SVC_IPC_REGISTER_DESC_REQ,
        request_id,
        0,
        @sizeOf(SvcRegisterDesc),
        bid,
        0,
    ) orelse return null;
    if (reply.type != op.SVC_IPC_REGISTER_RESP) return null;
    return reply.arg0;
}

// --- block buffer ------------------------------------------------------------

/// Physical address of this process's own 8 KiB block buffer, allocated on first
/// use below 2 GiB. A driver points its OWN device at it -- staging for a
/// transfer whose client buffer it cannot map, or descriptor memory -- and
/// reaches its bytes through `blockBufferMap`. No other process can use it: the
/// address is not an authorization, and the kernel refuses block_buffer_copy and
/// block_buffer_write on any buffer but the caller's own.
///
/// Returns null on any of the block_buffer_phys failure codes; the value shares
/// one signed word with them, so a negative result is never an address.
pub fn blockBufferPhys() ?u32 {
    const phys = abi.block_buffer_phys();
    return if (phys < 0) null else @intCast(phys);
}

/// This process's block buffer mapped into its linear memory, zero-copy: the
/// same pages `blockBufferPhys` names. Null when it could not be mapped.
pub fn blockBufferMap() ?[*]u8 {
    const offset = abi.block_buffer_map();
    if (offset < 0) return null;
    return @ptrFromInt(@as(usize, @intCast(offset)));
}

/// One resolved provider of a virtual class, mirroring `svc_class_entry_t` in
/// `src/drivers/include/wasmos_driver_abi.h`. This is the wire layout the
/// process manager writes, so the field order is ABI.
pub const ClassEntry = extern struct {
    /// The provider's instance within the class. Opaque: for the `block` class
    /// it is a fingerprint of the device's canonical id, and nothing may be
    /// decoded out of it.
    instance: u32 = 0,
    endpoint: u32 = 0,
    pid: u32 = 0,
};

comptime {
    if (@sizeOf(ClassEntry) != 12) @compileError("ClassEntry size disagrees with svc_class_entry_t");
}

/// Enumerate the providers of virtual class `class_name` into `out`.
///
/// Returns the TOTAL number of providers, which may exceed `out.len` — only
/// `min(total, out.len)` entries are written, so a caller that cares whether it
/// saw everything compares the two. Returns null on error.
///
/// Resolution by class rather than by a concrete name is what lets a client
/// reach whichever provider serves the thing it wants without naming a driver:
/// several providers share one class, and one provider may hold several
/// instances of it.
///
/// The buffer carries the class name IN and the entries OUT, and is NOT lent to
/// the process manager. That is not an oversight in the ownership model: the
/// process manager is the kernel, which reaches any buffer without a grant.
/// Adding a borrow here would be a grant to a peer that does not need one.
pub fn lookupClass(proc_endpoint: i32, class_name: []const u8, out: []ClassEntry, request_id: i32) ?i32 {
    const reply_ep = registryReplyEndpoint();
    if (reply_ep < 0) return null;

    var cn: [SVC_CLASS_MAX]u8 = @splat(0);
    copyName(&cn, class_name);

    // The one buffer must hold whichever is larger: the class name going in, or
    // the entries coming back.
    var size: usize = out.len * @sizeOf(ClassEntry);
    if (size < cn.len) size = cn.len;
    const bid = bufferAcquire(size) orelse return null;
    defer bufferRelease(bid);
    if (!bufferWrite(bid, cn[0..], 0)) return null;

    const reply = call(
        proc_endpoint,
        reply_ep,
        op.SVC_IPC_LOOKUP_CLASS_REQ,
        request_id,
        bid,
        @intCast(out.len),
        0,
        0,
    ) orelse return null;
    if (reply.type != op.SVC_IPC_LOOKUP_CLASS_RESP) return null;

    const total = reply.arg0;
    if (total < 0) return null;
    const got: usize = if (@as(usize, @intCast(total)) < out.len) @intCast(total) else out.len;
    if (got > 0) {
        const raw: [*]u8 = @ptrCast(out.ptr);
        if (abi.xfer_buffer_read(
            bid,
            @intCast(@intFromPtr(raw)),
            @intCast(got * @sizeOf(ClassEntry)),
            0,
        ) != 0) return null;
    }
    return total;
}

/// Subscribe `notify_endpoint` to existence events for virtual class
/// `class_name`. Returns true on success.
///
/// SVC_IPC_CLASS_EVENT is then pushed to that endpoint when a provider is added,
/// removed or dies: arg0 = SVC_CLASS_EVENT_*, arg1 = instance, arg2 = endpoint,
/// arg3 = pid. Subscribing is what lets a client react to a provider appearing
/// LATER instead of polling the registry, which matters when the provider is a
/// driver that may still be probing.
///
/// The notify endpoint should not be the one a service takes requests on: an
/// event arriving mid-request would be drained by a reply-matching loop and
/// discarded.
pub fn subscribeClass(proc_endpoint: i32, notify_endpoint: i32, class_name: []const u8, request_id: i32) bool {
    const reply_ep = registryReplyEndpoint();
    if (reply_ep < 0) return false;

    var cn: [SVC_CLASS_MAX]u8 = @splat(0);
    copyName(&cn, class_name);

    const bid = bufferStage(cn[0..]) orelse return false;
    defer bufferRelease(bid);

    const reply = call(
        proc_endpoint,
        reply_ep,
        op.SVC_IPC_SUBSCRIBE_CLASS_REQ,
        request_id,
        notify_endpoint,
        bid,
        0,
        0,
    ) orelse return false;
    return reply.type == op.SVC_IPC_SUBSCRIBE_CLASS_RESP;
}

/// A service registration in flight (SVC_IPC_REGISTER_DESC_REQ): the
/// asynchronous form of `registerService`, for a service that is already
/// serving.
///
/// `registerService` blocks the whole process until the process manager
/// answers, and the process manager does not answer while it is itself blocked
/// -- on a module read for a spawn, which travels fs-manager -> filesystem ->
/// partition manager -> disk. A process on that path that registers a service
/// synchronously while it is serving therefore waits on a reply that waits on
/// it. `start` returns as soon as the request is away, and the answer arrives
/// at `reply_endpoint` for the caller's dispatcher to match on `request_id`:
/// SVC_IPC_REGISTER_RESP when the registration took, SVC_IPC_ERROR carrying a
/// packed code in arg0 when it was refused.
///
/// Holding the struct until then is not optional, for the same reason as
/// `ClassRetire`: the descriptor travels in a transfer buffer this owns, the
/// process manager reads it when it reaches the message, and `release` is what
/// ends the exchange.
pub const ClassRegister = struct {
    /// The buffer carrying the descriptor, or -1 when nothing is in flight.
    bid: i32 = -1,

    /// Ask the process manager to register `service_endpoint` as `name` and,
    /// when `class_name` is non-empty, as provider `instance` of that class.
    ///
    /// `reply_endpoint` is also the SOURCE of the request, and must belong to
    /// this process, which the process manager checks against
    /// `service_endpoint`. A service passes the endpoint its dispatcher reads,
    /// so the answer lands with the rest of its traffic. That is safe only
    /// because nothing waits for it: a SYNCHRONOUS registrant must use a
    /// dedicated endpoint (see `registerService`).
    pub fn start(
        self: *ClassRegister,
        proc_endpoint: i32,
        reply_endpoint: i32,
        service_endpoint: i32,
        name: []const u8,
        class_name: []const u8,
        instance: u32,
        request_id: i32,
    ) bool {
        if (self.bid >= 0) return false;
        var desc = SvcRegisterDesc{ .service_endpoint = @bitCast(service_endpoint), .instance = instance };
        copyName(&desc.name, name);
        copyName(&desc.class_name, class_name);
        const raw: [*]const u8 = @ptrCast(&desc);
        const bid = bufferStage(raw[0..@sizeOf(SvcRegisterDesc)]) orelse return false;
        if (send(
            proc_endpoint,
            reply_endpoint,
            op.SVC_IPC_REGISTER_DESC_REQ,
            request_id,
            0,
            @sizeOf(SvcRegisterDesc),
            bid,
            0,
        ) != 0) {
            bufferRelease(bid);
            return false;
        }
        self.bid = bid;
        return true;
    }

    /// Whether a request is in flight and its answer still owed.
    pub fn pending(self: *const ClassRegister) bool {
        return self.bid >= 0;
    }

    /// Release the staged descriptor. Called once the answer has arrived, or to
    /// abandon an exchange whose answer will never come.
    pub fn release(self: *ClassRegister) void {
        if (self.bid < 0) return;
        bufferRelease(self.bid);
        self.bid = -1;
    }
};

/// A class registration being withdrawn (SVC_IPC_UNREGISTER_CLASS_REQ).
///
/// ASYNCHRONOUS, like `ClassRegister`, and that is the point of its existence
/// rather than an option it offers. The caller this is for is
/// the partition manager retiring a partition whose table was rewritten: an
/// async service whose message loop is the only thing that can produce the
/// replies its peers owe it, so a wrapper that blocked on the process manager
/// would stop it dispatching for the duration. `send` returns as soon as the
/// request is away, and the reply arrives at the caller's own endpoint as an
/// ordinary SVC_IPC_UNREGISTER_CLASS_RESP for its dispatcher to match on
/// `request_id`.
///
/// Holding the struct until then is not bookkeeping the caller may skip. The
/// class name travels in a transfer buffer this owns, the process manager reads
/// it when it reaches the message rather than when the message is sent, and
/// releasing the buffer before that hands it an id naming nothing. `release`
/// is what ends the exchange.
///
/// Only the OWNER of a registration may retire it, and ownership is the context
/// behind the endpoint the request is sent from -- never anything the request
/// names. A caller cannot retire another process's registration by naming it,
/// and cannot retire its own from an endpoint it does not own.
pub const ClassRetire = struct {
    /// The buffer carrying the class name, or -1 when nothing is in flight.
    bid: i32 = -1,

    /// Ask the process manager to retire this process's registration of
    /// `instance` under `class_name`, replying to `reply_endpoint`.
    ///
    /// `reply_endpoint` is also the SOURCE of the request, because the process
    /// manager answers the sender and authenticates it: a service passes the
    /// endpoint its dispatcher reads, not a private one, so the reply lands
    /// where the rest of its traffic does.
    pub fn start(
        self: *ClassRetire,
        proc_endpoint: i32,
        reply_endpoint: i32,
        class_name: []const u8,
        instance: u32,
        request_id: i32,
    ) bool {
        if (self.bid >= 0) return false;
        var cn: [SVC_CLASS_MAX]u8 = @splat(0);
        copyName(&cn, class_name);
        // The name is read from offset 0 of the buffer and nowhere else, which
        // is pm_handle_class_unregister's contract and why there is no offset
        // argument to get wrong.
        const bid = bufferStage(cn[0..]) orelse return false;
        if (send(
            proc_endpoint,
            reply_endpoint,
            op.SVC_IPC_UNREGISTER_CLASS_REQ,
            request_id,
            bid,
            @bitCast(instance),
            0,
            0,
        ) != 0) {
            bufferRelease(bid);
            return false;
        }
        self.bid = bid;
        return true;
    }

    /// Release the staged class name. Called once the reply has arrived, or to
    /// abandon an exchange whose reply will never come.
    pub fn release(self: *ClassRetire) void {
        if (self.bid < 0) return;
        bufferRelease(self.bid);
        self.bid = -1;
    }
};

/// Tell the process manager this driver is ready to serve, and wait for the
/// acknowledgement.
///
/// The wait is load-bearing, not politeness: a parent doing a synchronous spawn
/// is blocked until the process manager has marked this child ready, so a
/// fire-and-forget notification would race the parent's launch step.
pub fn notifyReady(proc_endpoint: i32) void {
    const reply_ep = registryReplyEndpoint();
    if (reply_ep < 0) return;
    _ = call(proc_endpoint, reply_ep, op.PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, 0);
}

/// Tell the process manager this driver is ready to serve, without waiting for
/// the acknowledgement; the Zig form of wasmos_sys_notify_ready_nowait.
///
/// For a driver whose clients may already be calling it synchronously -- one
/// whose class registration made a client probe it. Waiting for the ack closes
/// a cycle: the process manager may be reading a module through fs-manager,
/// whose backend waits on that client, which waits on this driver, which waits
/// on the process manager. A parent that spawned it watched (the supervisor)
/// learns of the READY from PROC_IPC_CHILD_READY and does not race it.
///
/// The ack goes to an endpoint created here and never read; one ack fits its
/// queue. Returns the send's status, or the endpoint creation's failure.
pub fn notifyReadyNowait(proc_endpoint: i32) i32 {
    const ep = abi.ipc_create_endpoint();
    if (ep < 0) return ep;
    return send(proc_endpoint, ep, op.PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, 0);
}

// --- device resources ------------------------------------------------------

/// A pinned, contiguous DMA region, mapped into this module's linear memory.
pub const Region = struct {
    /// The module's own view of the region. A device also reads and writes this
    /// memory, so take a volatile view of any field the device may change under
    /// the driver -- a completion status byte, a ring index -- rather than
    /// reading it through this pointer directly.
    base: [*]u8,
    /// The address the DEVICE uses for the same memory.
    phys: u64,
    bytes: u64,
};

/// Allocate `pages` of driver-owned, pinned, contiguous memory below 2 GiB and
/// map it into this module's linear memory. Returns null on failure, which
/// includes having no `dma.buffer` capability or a budget too small for the
/// request.
///
/// The mapping is a real page remap, so writes through `base` reach the exact
/// physical pages the device reads. The region is placed ABOVE the module's
/// live data, which is why a DMA-capable driver must declare enough linear
/// memory in its manifest's `[link]` section to contain the window.
pub fn regionAlloc(pages: u32, cache_policy: i32) ?Region {
    var phys: u64 = 0;
    const offset = abi.region_alloc(
        @intCast(pages),
        cache_policy,
        @intCast(@intFromPtr(&phys)),
    );
    if (offset < 0) return null;
    return .{
        .base = @ptrFromInt(@as(usize, @intCast(offset))),
        .phys = phys,
        .bytes = @as(u64, pages) * 4096,
    };
}

/// A device's I/O-port window, based at the address the spawn profile granted.
///
/// Every access is capability-checked by the kernel against the window the
/// driver holds, so naming a port outside it fails rather than reaching a
/// neighbouring device. Reads return the device's float value (all ones) when
/// the kernel refuses, because a port read has no value that could encode a
/// failure -- 0xFFFF is exactly what an absent device presents, so a caller that
/// already handles an absent device handles this too.
pub const Ports = struct {
    base: u16,

    /// Absolute port for `offset` within the window. The sum is taken in i32
    /// because that is the host call's parameter type, and because a window
    /// near the top of the port space would otherwise wrap in u16 arithmetic
    /// and silently address the bottom of it.
    fn port(self: Ports, offset: u16) i32 {
        return @as(i32, self.base) + @as(i32, offset);
    }

    pub fn in8(self: Ports, offset: u16) u8 {
        var value: u32 = 0xFF;
        if (abi.io_in8(self.port(offset), @intCast(@intFromPtr(&value))) != 0) return 0xFF;
        return @intCast(value & 0xFF);
    }

    pub fn in16(self: Ports, offset: u16) u16 {
        var value: u32 = 0xFFFF;
        if (abi.io_in16(self.port(offset), @intCast(@intFromPtr(&value))) != 0) return 0xFFFF;
        return @intCast(value & 0xFFFF);
    }

    pub fn in32(self: Ports, offset: u16) u32 {
        var value: u32 = 0xFFFFFFFF;
        if (abi.io_in32(self.port(offset), @intCast(@intFromPtr(&value))) != 0) return 0xFFFFFFFF;
        return value;
    }

    pub fn out8(self: Ports, offset: u16, value: u8) void {
        _ = abi.io_out8(self.port(offset), value);
    }

    pub fn out16(self: Ports, offset: u16, value: u16) void {
        _ = abi.io_out16(self.port(offset), value);
    }

    pub fn out32(self: Ports, offset: u16, value: u32) void {
        _ = abi.io_out32(self.port(offset), @bitCast(value));
    }
};

/// A register window the spawn profile granted, by its index in the
/// manifest's `[[regions]]` order (io_region_* host calls): I/O ports or
/// device memory. The kernel adds the base and bounds-checks every offset, so
/// a driver never names an absolute port. Reads return all ones when refused,
/// which is what an absent device reads as.
pub const IoRegion = struct {
    index: i32,

    pub fn in8(self: IoRegion, offset: u32) u8 {
        var value: u32 = 0xFF;
        if (abi.io_region_in8(self.index, @intCast(offset), @intCast(@intFromPtr(&value))) != 0) return 0xFF;
        return @truncate(value);
    }

    pub fn in16(self: IoRegion, offset: u32) u16 {
        var value: u32 = 0xFFFF;
        if (abi.io_region_in16(self.index, @intCast(offset), @intCast(@intFromPtr(&value))) != 0) return 0xFFFF;
        return @truncate(value);
    }

    pub fn in32(self: IoRegion, offset: u32) u32 {
        var value: u32 = 0xFFFFFFFF;
        if (abi.io_region_in32(self.index, @intCast(offset), @intCast(@intFromPtr(&value))) != 0) return 0xFFFFFFFF;
        return value;
    }

    pub fn out8(self: IoRegion, offset: u32, value: u8) void {
        _ = abi.io_region_out8(self.index, @intCast(offset), value);
    }

    pub fn out16(self: IoRegion, offset: u32, value: u16) void {
        _ = abi.io_region_out16(self.index, @intCast(offset), value);
    }

    pub fn out32(self: IoRegion, offset: u32, value: u32) void {
        _ = abi.io_region_out32(self.index, @intCast(offset), @bitCast(value));
    }
};

/// The irq=XX startup argument of a PCI function whose interrupt pin is wired
/// to nothing the platform knows (WASMOS_PCI_IRQ_NOT_ROUTED in
/// wasmos_driver_abi.h). Any other value is an interrupt identifier: an ISA line
/// on x86_64, a GIC SPI INTID on aarch64.
pub const pci_irq_not_routed: u32 = 0xFF;

/// Deliver interrupts on `irq_line` to `endpoint` as IPC. Returns true when the
/// line is routed. Requires the `irq.route` capability.
pub fn irqRoute(irq_line: u32, endpoint: i32) bool {
    return abi.irq_route_ipc(@intCast(irq_line), endpoint) == 0;
}

/// Acknowledge and re-arm `irq_line` after handling an interrupt.
///
/// The kernel keeps a dispatched line masked until EVERY driver sharing it has
/// acked, so skipping this stalls the other sharers' interrupts as well as this
/// driver's. On a level-triggered PCI line the device must ALSO be made to stop
/// asserting -- for virtio that is reading the ISR register -- or the line
/// re-fires immediately on unmask.
pub fn irqAck(irq_line: u32) void {
    _ = abi.irq_ack(@intCast(irq_line));
}

/// Map `length` bytes at `offset` of a client's borrowed transfer buffer for the
/// device to access directly, returning the device address. Null means the
/// mapping was refused and the caller must fall back to staging the data
/// through its own memory.
///
/// The borrow is what makes this admissible: it is the client's own grant, so
/// the mapping cannot reach memory the client did not offer, and the kernel
/// bounds the range.
pub fn dmaMapBorrow(borrow_id: i32, offset: u32, length: u32, direction: i32) ?u32 {
    const addr = abi.dma_map_borrow(borrow_id, @intCast(offset), @intCast(length), direction);
    if (addr <= 0) return null;
    return @intCast(addr);
}

/// Make the device's writes visible to the client (or the client's writes
/// visible to the device) over `[offset, offset+length)` of the MAPPING -- the
/// offset is relative to where `dmaMapBorrow` started, not to the buffer.
pub fn dmaSyncBorrow(borrow_id: i32, offset: u32, length: u32, op_direction: i32) void {
    _ = abi.dma_sync_borrow(borrow_id, @intCast(offset), @intCast(length), op_direction);
}

pub fn dmaUnmapBorrow(borrow_id: i32) void {
    _ = abi.dma_unmap_borrow(borrow_id);
}

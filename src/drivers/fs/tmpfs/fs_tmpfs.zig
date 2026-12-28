//! fs_tmpfs.zig — a read-write filesystem held in memory.
//!
//! What it is
//! ----------
//! One in-memory filesystem, mounted at the path the process that spawned it
//! named. It reports `FSMGR_BACKEND_PSEUDO` and `FS_TYPE_TMPFS`, so it is named
//! from one row of fs-manager's per-type lookup like every other filesystem.
//!
//! There is nothing root-specific about it. The mount comes from the `mount=`
//! startup argument, and a second instance mounted at `/tmp` is another process
//! with another argument and its own separate contents -- which is why every
//! identity here is DERIVED from the mount path rather than fixed: the service
//! class instance is a fingerprint of it, so two instances mounted at different
//! paths cannot claim one registry address, and two asked for the SAME path are
//! refused the claim rather than silently answering for each other.
//!
//! Contents are not persisted and are not meant to be.
//!
//! Why the VFS root wants one
//! --------------------------
//! `/` is the mount the system cannot do without, which is why the kernel's init
//! sequence spawns an instance for it and why `/` is what this driver falls back
//! to when no `mount=` is given. fs-manager routes a path to the longest mount
//! path that prefixes it on a whole-segment boundary, with `/` as the owner of
//! last resort, so the root instance serves every path no other mount owns:
//! `ls /` reads its directory, and the mount point of every other filesystem is a
//! directory fs-manager creates in the filesystem that covers it
//! (`docs/architecture/18-filesystem-stack.md`).
//!
//! Storage model
//! -------------
//! A fixed node table, plus a block pool that GROWS. Blocks come in chunks taken
//! from `memory.grow`, so an instance that stores nothing costs a table of null
//! pointers rather than its whole capacity -- which matters because the mount is
//! per-instance and a system may run several. A chunk is never moved and never
//! freed, so a block INDEX is stable for the life of the process; chains and the
//! free scan address blocks by index, never by pointer. Each chunk carries the
//! chain and allocation metadata for its own blocks, so the bookkeeping grows
//! with the pool instead of being an array that outgrows it.
//!
//! The ceiling is `MAX_BLOCK_CHUNKS` chunks, bounded in turn by the manifest's
//! `max_memory` -- which must exceed `initial_memory`, or `memory.grow` fails and
//! the pool cannot grow at all.
//!
//! Every static here is ZERO-initialized, which is load-bearing: a Zig WASM
//! module's initialized data must stay under the layout budget
//! `scripts/wasm_stack_check.py` enforces, so the sentinels are chosen to be
//! zero. Block 0 is never allocated, which is what lets `0` mean "no block" in
//! both `Node.first` and a chunk's `next`; the root is node 0 and is its own
//! parent, which is what makes `..` at the root stay at the root.
//!
//! Names are case-SENSITIVE, as in WFS. FAT is the outlier there, and a mount's
//! own name is matched case-insensitively by fs-manager either way.
//!
//! No current directory
//! --------------------
//! A backend sees every client through fs-manager and cannot tell two clients
//! apart, so it holds no working directory: fs-manager owns every client's and
//! rewrites each path to a mount-relative absolute one before forwarding, and
//! READDIR names the directory it lists in the request itself; see
//! docs/architecture/18-filesystem-stack.md.
//!
//! Two transports
//! --------------
//! A request arrives as a plain IPC message or as a record on a completion
//! channel fs-manager opened (docs/architecture/33-completion-ports.md, "The
//! backend protocol"). One set of handlers serves both through `Rq`, which
//! reads a request's arguments and answers it in its own transport's form.
//! The channel service runs on the same event loop, and the trust rule
//! (driver.trust) decides which context's channels are admitted and believed:
//! fs-manager's, as the `fs.vfs` holder, owns the mount.
//!
//! Why an async service
//! --------------------
//! The manifest entry is `async_initialize`: the libsys runner owns the endpoint,
//! the event loop and the coroutine runtime, and `onMessage` is dispatched from
//! that loop. Every operation here completes in memory with no downstream call,
//! so the root task has nothing to do and parks forever on a future nothing
//! resolves — which is what makes the runner's poll park on the select set
//! instead of spinning.
const std = @import("std");
const driver = @import("driver.zig");
const chan = @import("chan.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");
const abi = @import("wasmos_constants.zig");
const store = @import("fs_tmpfs_store.zig");

// The namespace and storage core, aliased under the names the operations below
// already use. It lives in its own module because it depends on nothing in the
// guest environment and is therefore exercised on the host
// (tests/unit/test_fs_tmpfs_store.zig); everything this file adds is the parts
// that cannot be: IPC, transfer buffers, and the pool's memory.
const Node = store.Node;
const Fd = store.Fd;
const BlockChunk = store.BlockChunk;
const Split = store.Split;
const NAME_MAX = store.NAME_MAX;
const MAX_NODES = store.MAX_NODES;
const BLOCK = store.BLOCK;
const BLOCKS_PER_CHUNK = store.BLOCKS_PER_CHUNK;
const MAX_BLOCK_CHUNKS = store.MAX_BLOCK_CHUNKS;
const MAX_FDS = store.MAX_FDS;
const FD_BASE = store.FD_BASE;
const ROOT = store.ROOT;
/// Pointer to the table, so `g_nodes[i]` below still indexes it directly.
const g_nodes = &store.g_nodes;
const g_fds = &store.g_fds;
const nameOf = store.nameOf;
const lookup = store.lookup;
const lookupAny = store.lookupAny;
const isAncestor = store.isAncestor;
const blockAlloc = store.blockAlloc;
const releaseBlock = store.releaseBlock;
const truncateBlocks = store.truncateBlocks;
const readAt = store.readAt;
const writeAt = store.writeAt;
const nodeAlloc = store.nodeAlloc;
const nodeFree = store.nodeFree;
const nodeIsOpen = store.nodeIsOpen;
const resolve = store.resolve;
const splitPath = store.splitPath;
const walk = store.walk;
const splitWalk = store.splitWalk;
const linkCreate = store.linkCreate;
const Redirect = store.Redirect;

// --- limits ------------------------------------------------------------------
// Storage limits (node count, block size, pool chunking) belong to
// fs_tmpfs_store.zig; what follows is what only a running instance needs.

/// Bytes per WASM page, the granularity `memory.grow` works in.
const PAGE: u32 = 65536;
/// Longest path this driver will resolve in one request. It must exceed NAME_MAX
/// by enough to carry a parent path as well, or a maximum-length component would
/// be creatable only at the root.
const PATH_MAX: usize = 512;

/// The virtual class FS backends register under, and the backend KIND this one
/// reports. Declared here rather than imported because they live in
/// `src/drivers/include/wasmos_driver_abi.h`, which is C. PSEUDO is the kind of a
/// backend served from something other than a block device; it says nothing about
/// WHICH filesystem, which is what `FS_TYPE_TMPFS` answers.
const BACKEND_CLASS = "fs.backend";
/// WASMOS_IPC_SHUTDOWN_REQ arg0, mirroring WASMOS_SHUTDOWN_REASON_UNMOUNT in
/// `src/drivers/include/wasmos_driver_abi.h`: this mount is going away while the
/// machine keeps running, as opposed to the machine itself coming down.
const SHUTDOWN_REASON_UNMOUNT: i32 = 2;
const BACKEND_PSEUDO: i32 = 2;

/// This backend reports no unit. `unit` distinguishes two block-backed backends
/// on one disk; an in-memory filesystem sits on no device, so its identity is its
/// mount path and nothing else.
/// FSMGR_IPC_BACKEND_INFO_RESP's device-id length for a filesystem with no
/// block device behind it.
const NO_DEVICE_ID: i32 = 0;

/// Where this instance mounts when the spawner named no `mount=`. The kernel's
/// init sequence spawns the root instance by module index, which carries no
/// arguments, so this is the mount it gets.
const DEFAULT_MOUNT = "/";

/// Longest mount path this backend can report. fs-manager holds a mount PATH in
/// FSMGR_MOUNT_PATH_MAX bytes (`fs_backend_t.mount_path`, 64) and refuses a longer
/// one, so a path past this could not be registered even if it were accepted here.
const MOUNT_MAX: usize = 63;

/// Longest service NAME this driver builds: WASMOS_SVC_NAME_MAX minus its
/// terminating NUL, so the name that registers is the name built here. The
/// registration path truncates silently at that width -- driver.registerService
/// into the descriptor, and the process manager again reading it -- so a longer
/// name would register as something other than what this file spells.
const SVC_NAME_MAX: usize = 35;

/// Open flags, POSIX-valued, mirroring `src/libc/include/fcntl.h`. The low two
/// bits are the access mode; the rest are modifiers. `abi.FS_PATH_NOFOLLOW`
/// (O_NOFOLLOW) shares the word and every backend accepts it
/// (abi/constants.yaml). Any other bit makes the open bad-args, which is the
/// contract `open()` documents.
const O_RDONLY: i32 = 0;
const O_WRONLY: i32 = 1;
const O_RDWR: i32 = 2;
const O_APPEND: i32 = 0x0008;
const O_CREAT: i32 = 0x0040;
const O_TRUNC: i32 = 0x0200;
const O_ACCESS_MASK: i32 = O_WRONLY | O_RDWR;
const O_KNOWN_MASK: i32 = O_ACCESS_MASK | O_APPEND | O_CREAT | O_TRUNC | abi.FS_PATH_NOFOLLOW;

/// `whence` values for SEEK, mirroring `src/libc/include/unistd.h`.
const SEEK_SET: i32 = 0;
const SEEK_CUR: i32 = 1;
const SEEK_END: i32 = 2;

/// File-type bits of a STAT reply's mode word. The FS reply carries no
/// permission bits that any client reads -- libc masks everything except these
/// two -- but the mode is reported whole so a future client need not guess.
const S_IFREG: i32 = 0x8000;
const S_IFDIR: i32 = 0x4000;
const S_IFLNK: i32 = 0xA000;

// --- state -------------------------------------------------------------------

/// The bump arena the chunks come from, in linear-memory addresses. Both zero
/// until the first allocation, which is what makes the first call take a fresh
/// run of pages rather than trusting a base it was never given.
var g_arena_next: u32 = 0;
var g_arena_end: u32 = 0;

// --- pool memory -------------------------------------------------------------

/// Bump-allocate `size` bytes from pages taken with `memory.grow`, returning the
/// linear-memory address.
///
/// `memory.grow` answers with the PREVIOUS page count, which is the first page of
/// the region it just added, so this needs no linker symbol to find a base above
/// the module's static data -- and cannot collide with it. Grown pages are
/// zero-initialized by the WASM specification, which is what lets a fresh chunk
/// skip clearing itself.
///
/// Nothing is ever freed. A chunk outlives every block in it and the pool only
/// grows, so a free list here would be bookkeeping for an event that does not
/// happen. Returns null once the runtime refuses to grow, which is the
/// manifest's max_memory being reached.
fn arenaAlloc(size: usize) ?u32 {
    const want: u32 = @intCast((size + 7) & ~@as(usize, 7));
    if (g_arena_end - g_arena_next < want) {
        const pages: u32 = (want + PAGE - 1) / PAGE;
        const prev = @wasmMemoryGrow(0, pages);
        if (prev < 0) return null;
        const base: u32 = @as(u32, @intCast(prev)) * PAGE;
        // The new region begins exactly where memory ended, so when that is the
        // run already in hand the leftover tail stays usable and the allocation
        // simply spans the boundary; otherwise this is the first run.
        if (base != g_arena_end) g_arena_next = base;
        g_arena_end = base + pages * PAGE;
    }
    const at = g_arena_next;
    g_arena_next += want;
    return at;
}

/// The store's chunk source on the guest: one `BlockChunk` out of the arena.
///
/// This is the whole of what the storage core cannot do for itself, and the only
/// reason it needs a seam -- `memory.grow` exists nowhere but a WASM guest, so a
/// host test supplies its own source and exercises everything else unchanged.
fn wasmChunk() ?*store.BlockChunk {
    const addr = arenaAlloc(@sizeOf(store.BlockChunk)) orelse return null;
    return @ptrFromInt(addr);
}

/// Path scratch, static rather than stack: a Zig WASM module here runs on an
/// 8 KiB shadow stack, so a per-request buffer of this size belongs in .bss.
var g_path: [PATH_MAX]u8 = @splat(0);
var g_path2: [PATH_MAX]u8 = @splat(0);
/// One block's worth of staging for a read or a write, for the same reason.
var g_stage: [BLOCK]u8 = @splat(0);
/// A link's target on its way into a redirect; a target is at most a path.
var g_link: [PATH_MAX]u8 = @splat(0);

var g_proc_endpoint: i32 = -1;

/// This instance's mount path, and the concrete service name derived from it.
/// Both are settled in `prepare` and never change: a mount is decided by whoever
/// spawned this process, not by anything it can observe later.
var g_mount: [MOUNT_MAX]u8 = @splat(0);
var g_mount_len: usize = 0;
var g_service_name: [SVC_NAME_MAX]u8 = @splat(0);
var g_service_name_len: usize = 0;

fn mountPath() []const u8 {
    return g_mount[0..g_mount_len];
}

/// The root task's park. Nothing resolves this promise: every request is served
/// from the message handler, so the root has no work and the loop's poll is what
/// this process sleeps in.
var g_park_future: co.Future = .{};
var g_park_promise: co.Promise = .{};
/// Set when an UNMOUNT quiesce has been honoured, so the root task completes on
/// its next resume instead of parking again. Read only by rootTask.
var g_unmounted: bool = false;

// --- async service contract --------------------------------------------------

/// Definition of one async WASM guest, mirroring `wasmos_sys_wasm_async_config_t`.
/// The runtime, root task, event loop and reply endpoint are scratch the libsys
/// runner fills in; only `resume`, `prepare` and `user` are inputs.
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

/// The endpoint the runner created. This filesystem is served on it and it is
/// what the `fs.backend` class registration publishes.
fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

// --- request plumbing --------------------------------------------------------

/// A path taken out of a client's transfer buffer, or the packed reason it could
/// not be.
const Path = union(enum) { ok: []const u8, err: i32 };

/// Copy a path out of the buffer the client lent this backend.
///
/// An EMPTY path is bad-args rather than too-long: a caller told "too long"
/// would shorten a name it never sent. `out` is one of the static scratch
/// buffers, so the returned slice is valid until the next request reuses it.
fn takePath(buffer_id: i32, len: i32, offset: i32, out: []u8) Path {
    if (buffer_id <= 0 or len <= 0) return .{ .err = status.WASMOS_ERR_FS_BAD_ARGS };
    if (offset < 0) return .{ .err = status.WASMOS_ERR_FS_BAD_ARGS };
    const want: usize = @intCast(len);
    if (want >= out.len) return .{ .err = status.WASMOS_ERR_FS_PATH_TOO_LONG };
    if (want + @as(usize, @intCast(offset)) > driver.xferBufferSize()) {
        return .{ .err = status.WASMOS_ERR_FS_PATH_TOO_LONG };
    }
    if (!driver.bufferReadBytes(buffer_id, out[0..want], offset)) {
        return .{ .err = status.WASMOS_ERR_FS_BUFFER };
    }
    return .{ .ok = out[0..want] };
}

/// One request, as it arrived: a message (plain IPC) or a record on a
/// completion channel (docs/architecture/33-completion-ports.md, "The backend
/// protocol"). The handlers read its arguments and answer it through the
/// methods here, so one set of handlers serves both transports and a request
/// means the same on either.
///
/// On IPC the arguments are the message's words and the bytes travel in the
/// client's buffer (arg2). On a channel they are the payload's record
/// (wasmos_driver_abi.h, "Completion-channel fs requests"), paths and inline
/// write data follow it, results go into the request's result target, and the
/// completion carries the IPC response's words in reply[] (doc 33,
/// "Completion encoding").
const Rq = struct {
    msg: ?*const co.IpcMessage = null,
    req: ?*const chan.Req = null,

    fn opcode(self: *const Rq) i32 {
        if (self.msg) |m| return m.type;
        return @bitCast(self.req.?.opcode);
    }

    /// The channel payload's leading record of type `T` (driver.FsPathReq,
    /// FsFdReq, FsWriteReq, FsReaddirReq: wasmos_driver_abi.h,
    /// "Completion-channel fs requests"), null for a payload too short.
    fn record(self: *const Rq, comptime T: type) ?T {
        const b = self.req.?.bytes();
        if (b.len < @sizeOf(T)) return null;
        return std.mem.bytesToValue(T, b[0..@sizeOf(T)]);
    }

    /// The request's path `which` (0: the path; 1: RENAME's destination or
    /// SYMLINK's target) copied into `out`. On IPC the first is at offset 0 of
    /// the client's buffer (arg0 bytes) and the second after it and a NUL
    /// (arg1 bytes); on a channel they follow the path record in the same
    /// order (path_len and second_len).
    fn path(self: *const Rq, which: u1, out: []u8) Path {
        if (self.msg) |m| {
            return if (which == 0)
                takePath(m.arg2, m.arg0, 0, out)
            else
                takePath(m.arg2, m.arg1, m.arg0 + 1, out);
        }
        const b = self.req.?.bytes();
        const rec = self.record(driver.FsPathReq) orelse
            return .{ .err = status.WASMOS_ERR_FS_BAD_ARGS };
        const head: usize = @sizeOf(driver.FsPathReq);
        const first: usize = rec.path_len;
        const at: usize = if (which == 0) head else head + first + 1;
        const len: usize = if (which == 0) first else rec.second_len;
        if (len == 0 or at > b.len or len > b.len - at) {
            return .{ .err = status.WASMOS_ERR_FS_BAD_ARGS };
        }
        if (len >= out.len) return .{ .err = status.WASMOS_ERR_FS_PATH_TOO_LONG };
        @memcpy(out[0..len], b[at..][0..len]);
        return .{ .ok = out[0..len] };
    }

    /// OPEN's flags and STAT's FS_PATH_NOFOLLOW.
    fn flags(self: *const Rq) i32 {
        if (self.msg) |m| return m.arg1;
        const rec = self.record(driver.FsPathReq) orelse return 0;
        return @bitCast(rec.flags);
    }

    /// The fd of READ, SEEK and CLOSE (FsFdReq) and of WRITE (FsWriteReq,
    /// whose fd is also its first word); -1, which names no fd, for a payload
    /// too short.
    fn fd(self: *const Rq) i32 {
        if (self.msg) |m| return m.arg0;
        const rec = self.record(driver.FsFdReq) orelse return -1;
        return @bitCast(rec.fd);
    }

    /// SEEK's delta and whence.
    fn seekArgs(self: *const Rq) [2]i32 {
        if (self.msg) |m| return .{ m.arg1, m.arg2 };
        const rec = self.record(driver.FsFdReq) orelse return .{ 0, -1 };
        return .{ @bitCast(rec.arg1), @bitCast(rec.arg2) };
    }

    /// The bytes a READ reads at most: arg1 on IPC; on a channel the
    /// request's result_max, which is its count (doc 33, "Completion
    /// encoding"). Negative for a bad count.
    fn readCount(self: *const Rq) i64 {
        if (self.msg) |m| return m.arg1;
        return self.req.?.result_max;
    }

    /// The bytes a WRITE writes: arg1 on IPC, the write record's length on a
    /// channel.
    fn writeCount(self: *const Rq) i64 {
        if (self.msg) |m| return m.arg1;
        const rec = self.record(driver.FsWriteReq) orelse return -1;
        return rec.length;
    }

    /// Place `bytes` at offset `at` of a READ's result: the client's buffer on
    /// IPC, the request's result target on a channel. 0, or the packed reason
    /// they could not be placed.
    fn putResult(self: *const Rq, at: usize, bytes: []const u8) i32 {
        if (self.msg) |m| {
            return if (driver.bufferWrite(m.arg2, bytes, @intCast(at))) 0 else status.WASMOS_ERR_FS_BUFFER;
        }
        return g_svc.resultWrite(self.req.?.ref, @intCast(at), bytes);
    }

    /// Take a WRITE's bytes from offset `at` of its data into `out`: the
    /// client's buffer on IPC; on a channel the bytes after the write record,
    /// or the buffer it names (data_buffer_id), which must be lent READ to
    /// this backend by the channel's client (fs-manager's reborrow on the
    /// backend hop). 0, or the packed reason.
    fn takeData(self: *const Rq, at: usize, out: []u8) i32 {
        if (self.msg) |m| {
            return if (driver.bufferReadBytes(m.arg2, out, @intCast(at))) 0 else status.WASMOS_ERR_FS_BUFFER;
        }
        const r = self.req.?;
        const b = r.bytes();
        const rec = self.record(driver.FsWriteReq) orelse return status.WASMOS_ERR_FS_BAD_ARGS;
        if (rec.data_buffer_id == 0) {
            const from = @sizeOf(driver.FsWriteReq) + at;
            if (from > b.len or out.len > b.len - from) return status.WASMOS_ERR_FS_BAD_ARGS;
            @memcpy(out, b[from..][0..out.len]);
            return 0;
        }
        const ctx: i32 = @bitCast(r.client_context);
        if (!driver.bufferLentByContext(@bitCast(rec.data_buffer_id), ctx, driver.BUFFER_GRANT_READ)) {
            return status.WASMOS_ERR_FS_NOT_LENT;
        }
        const offset: u64 = @as(u64, rec.data_offset) + at;
        if (offset + out.len > std.math.maxInt(i32)) return status.WASMOS_ERR_FS_BAD_ARGS;
        return if (driver.bufferReadBytes(@bitCast(rec.data_buffer_id), out, @intCast(offset)))
            0
        else
            status.WASMOS_ERR_FS_BUFFER;
    }

    /// Answer with the datum `a0` (>= 0) and `a1`, or the packed reason `a0`
    /// (< 0): FS_IPC_RESP or FS_IPC_ERROR on IPC; on a channel the completion's
    /// status and reply[0..1].
    fn reply(self: *const Rq, a0: i32, a1: i32) void {
        self.answer(a0, .{ a0, a1, 0, 0 }, null);
    }

    fn fail(self: *const Rq, code: i32) void {
        self.answer(code, .{ code, 0, 0, 0 }, null);
    }

    /// Answer with the four words `w` (w[0] the datum or the packed reason) and
    /// on a channel the result bytes `result`.
    fn answer(self: *const Rq, a0: i32, w: [4]i32, result: ?[]const u8) void {
        if (self.msg) |m| {
            const kind: i32 = if (a0 >= 0) op.FS_IPC_RESP else op.FS_IPC_ERROR;
            _ = driver.send(m.source, endpoint(), kind, m.request_id, w[0], w[1], w[2], w[3]);
            return;
        }
        const words: [4]u32 = if (a0 >= 0)
            .{ @bitCast(w[0]), @bitCast(w[1]), @bitCast(w[2]), @bitCast(w[3]) }
        else
            .{ 0, 0, 0, 0 };
        _ = g_svc.complete(self.req.?.ref, if (a0 >= 0) 0 else a0, &words, result);
    }

    /// Answer a request whose walk met the link `r.node`: the target, `which`
    /// the request's path that was walked (1: RENAME's destination). On IPC
    /// FS_IPC_SYMLINK_REDIRECT (abi/opcodes.yaml) with the target at offset 0
    /// of the request's path buffer, which fs-manager owns and lends
    /// READ|WRITE; on a channel WASMOS_ERR_FS_SYMLINK_REDIRECT with the same
    /// words and the target as its result (doc 33, "The backend protocol").
    /// fs-manager follows it. This filesystem never follows a link itself: a
    /// target may name another mount.
    fn redirect(self: *const Rq, r: Redirect, which: i32) void {
        const len: usize = readAt(r.node, 0, &g_link);
        if (len == 0 or len != g_nodes[r.node].size) {
            return self.fail(status.WASMOS_ERR_FS_CORRUPT);
        }
        if (self.msg) |m| {
            if (!driver.bufferWrite(m.arg2, g_link[0..len], 0)) {
                return self.fail(status.WASMOS_ERR_FS_BUFFER);
            }
            _ = driver.send(
                m.source,
                endpoint(),
                op.FS_IPC_SYMLINK_REDIRECT,
                m.request_id,
                @intCast(r.consumed),
                @intCast(len),
                which,
                0,
            );
            return;
        }
        const words: [4]u32 = .{ @intCast(r.consumed), @intCast(len), @bitCast(which), 0 };
        _ = g_svc.complete(self.req.?.ref, status.WASMOS_ERR_FS_SYMLINK_REDIRECT, &words, g_link[0..len]);
    }
};

fn fdLookup(fd: i32) ?*Fd {
    if (fd < FD_BASE or fd >= FD_BASE + @as(i32, MAX_FDS)) return null;
    const slot = &g_fds[@intCast(fd - FD_BASE)];
    return if (slot.in_use) slot else null;
}

// --- operations --------------------------------------------------------------

/// Answer a BACKEND_INFO, IPC or channel, once the trust rule has judged it
/// (driver.trust): `kind` PSEUDO places this backend outside the block-backed
/// set and `fs_type` names the filesystem; the mount path is the name, and a
/// reply whose name length is 0 is malformed and the backend is not
/// registered. On IPC the name goes into the buffer fs-manager supplied
/// (arg0): fs-manager is the CLIENT of this exchange and owns any buffer it
/// carries (docs/architecture/12-dma-transfers.md), so this writes into a
/// grant and owns nothing. On a channel the name, followed by the source id,
/// is the result (doc 33, "The backend protocol").
///
/// The last word is the length of the DEVICE ID that would follow the name,
/// and it is 0: this filesystem is held in linear memory and sits on no block
/// device, so `mount` names no device for it. That is an absence, not an
/// unknown. `from_holder` changes nothing in the answer: the trust rule keeps
/// the mount owner it implies.
fn answerInfo(user: ?*anyopaque, info: *const driver.trust.Info, from_holder: c_int) callconv(.c) void {
    _ = user;
    _ = from_holder;
    if (info.kind == driver.trust.INFO_IPC) {
        const msg = &info.msg;
        var name_len: i32 = 0;
        if (msg.arg0 > 0 and g_mount_len > 0 and driver.bufferWrite(msg.arg0, mountPath(), 0)) {
            name_len = @intCast(g_mount_len);
        }
        _ = driver.send(
            msg.source,
            endpoint(),
            op.FSMGR_IPC_BACKEND_INFO_RESP,
            msg.request_id,
            BACKEND_PSEUDO,
            abi.FS_TYPE_TMPFS,
            name_len,
            NO_DEVICE_ID,
        );
        return;
    }
    const words: [4]u32 = .{ @intCast(BACKEND_PSEUDO), @intCast(abi.FS_TYPE_TMPFS), @intCast(g_mount_len), @intCast(NO_DEVICE_ID) };
    const ref: chan.ReqRef = .{ .index = info.ref.index, .generation = info.ref.generation };
    _ = g_svc.complete(ref, 0, &words, mountPath());
}

/// OPEN: the path (Rq.path) and the flags (Rq.flags). Replies with the fd.
fn handleOpen(cwd: u16, rq: *const Rq) void {
    const path = switch (rq.path(0, &g_path)) {
        .err => |code| return rq.fail(code),
        .ok => |p| p,
    };
    const flags = rq.flags();
    if ((flags & ~O_KNOWN_MASK) != 0 or (flags & O_ACCESS_MASK) == O_ACCESS_MASK) {
        return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    }
    const writable = (flags & O_ACCESS_MASK) != 0;
    if (!writable and (flags & (O_APPEND | O_TRUNC)) != 0) {
        return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    }

    // A final link is followed unless the open says O_NOFOLLOW, and then it is
    // refused: a link has no contents to open. O_CREAT through a dangling link
    // is followed too, and creates the target where fs-manager resolves it.
    const nofollow = (flags & abi.FS_PATH_NOFOLLOW) != 0;
    const target: u16 = switch (walk(cwd, path, !nofollow)) {
        .link => |r| return rq.redirect(r, 0),
        .node => |n| n,
        .missing, .not_dir => created: {
            if ((flags & O_CREAT) == 0) {
                return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND);
            }
            switch (splitWalk(cwd, path)) {
                .link => |r| return rq.redirect(r, 0),
                .split => |split| break :created nodeAlloc(split.parent, split.name, false) orelse
                    return rq.fail(status.WASMOS_ERR_FS_NO_SPACE),
                else => return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND),
            }
        },
    };
    if (g_nodes[target].is_link) {
        return rq.fail(status.WASMOS_ERR_FS_IS_SYMLINK);
    }
    if (g_nodes[target].is_dir) {
        return rq.fail(status.WASMOS_ERR_FS_IS_DIR);
    }

    // O_TRUNC applies BEFORE the descriptor is handed out, so the offset an
    // O_APPEND open latches is the truncated size rather than the old one.
    if ((flags & O_TRUNC) != 0 and g_nodes[target].size != 0) {
        truncateBlocks(target, 0);
        g_nodes[target].size = 0;
    }

    for (g_fds, 0..) |*fd, i| {
        if (fd.in_use) continue;
        fd.* = .{
            .in_use = true,
            .node = target,
            .flags = flags,
            .offset = if ((flags & O_APPEND) != 0) g_nodes[target].size else 0,
        };
        return rq.reply(FD_BASE + @as(i32, @intCast(i)), 0);
    }
    rq.fail(status.WASMOS_ERR_FS_NO_FD);
}

/// STAT: the path and FS_PATH_NOFOLLOW or 0 (Rq.flags). Replies with the size
/// and the mode (reply[0] and reply[1] on a channel). A final link is
/// followed, or reported itself under FS_PATH_NOFOLLOW: S_IFLNK | 0777, with the
/// target's length as its size.
fn handleStat(cwd: u16, rq: *const Rq) void {
    const path = switch (rq.path(0, &g_path)) {
        .err => |code| return rq.fail(code),
        .ok => |p| p,
    };
    const node: u16 = switch (walk(cwd, path, (rq.flags() & abi.FS_PATH_NOFOLLOW) == 0)) {
        .link => |r| return rq.redirect(r, 0),
        .node => |n| n,
        else => return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND),
    };
    const mode: i32 = if (g_nodes[node].is_link)
        S_IFLNK | 0o777
    else if (g_nodes[node].is_dir)
        S_IFDIR | 0o755
    else
        S_IFREG | 0o644;
    rq.reply(@intCast(g_nodes[node].size), mode);
}

/// READ: the fd, the count (IPC arg1; a channel's result_max) and where the
/// bytes go (Rq.putResult). At most one transfer buffer's worth is read; a
/// shorter answer is a short read.
fn handleRead(rq: *const Rq) void {
    const fd = fdLookup(rq.fd()) orelse
        return rq.fail(status.WASMOS_ERR_FS_BAD_FD);
    const count = rq.readCount();
    if (count < 0) return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    if ((fd.flags & O_ACCESS_MASK) == O_WRONLY) {
        return rq.fail(status.WASMOS_ERR_FS_ACCESS);
    }

    var want: usize = @intCast(count);
    const room = driver.xferBufferSize();
    if (want > room) want = room;

    var done: usize = 0;
    while (done < want) {
        var chunk: usize = want - done;
        if (chunk > BLOCK) chunk = BLOCK;
        const got: usize = readAt(fd.node, fd.offset + @as(u32, @intCast(done)), g_stage[0..chunk]);
        if (got == 0) break;
        const placed = rq.putResult(done, g_stage[0..got]);
        if (placed != 0) return rq.fail(placed);
        done += got;
        if (got < chunk) break;
    }
    fd.offset += @intCast(done);
    rq.reply(@intCast(done), 0);
}

/// WRITE: the fd, the count and where the bytes come from (Rq.takeData). At
/// most one transfer buffer's worth is written; a full pool is a short write,
/// and nothing written at all is NO_SPACE.
fn handleWrite(rq: *const Rq) void {
    const fd = fdLookup(rq.fd()) orelse
        return rq.fail(status.WASMOS_ERR_FS_BAD_FD);
    const count = rq.writeCount();
    if (count < 0) return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    // An access-mode violation on the descriptor, whatever the filesystem
    // permits: this one was opened for reading.
    if ((fd.flags & O_ACCESS_MASK) == 0) {
        return rq.fail(status.WASMOS_ERR_FS_ACCESS);
    }

    var want: usize = @intCast(count);
    const room = driver.xferBufferSize();
    if (want > room) want = room;

    var done: usize = 0;
    while (done < want) {
        var chunk: usize = want - done;
        if (chunk > BLOCK) chunk = BLOCK;
        const taken = rq.takeData(done, g_stage[0..chunk]);
        if (taken != 0) return rq.fail(taken);
        const stored: usize = writeAt(fd.node, fd.offset + @as(u32, @intCast(done)), g_stage[0..chunk]);
        done += stored;
        if (stored < chunk) break; // the pool is full: report a short write
    }
    if (done == 0 and want != 0) {
        return rq.fail(status.WASMOS_ERR_FS_NO_SPACE);
    }
    fd.offset += @intCast(done);
    rq.reply(@intCast(done), 0);
}

/// SEEK: the fd, a delta and a whence. An offset outside [0, size] is refused
/// rather than clamped, so SEEK_END with a positive delta fails instead of
/// extending the file.
fn handleSeek(rq: *const Rq) void {
    const fd = fdLookup(rq.fd()) orelse
        return rq.fail(status.WASMOS_ERR_FS_BAD_FD);
    const args = rq.seekArgs();
    const size: i64 = g_nodes[fd.node].size;
    const base: i64 = switch (args[1]) {
        SEEK_SET => 0,
        SEEK_CUR => @intCast(fd.offset),
        SEEK_END => size,
        else => return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS),
    };
    const target = base + @as(i64, args[0]);
    if (target < 0 or target > size) {
        return rq.fail(status.WASMOS_ERR_FS_RANGE);
    }
    fd.offset = @intCast(target);
    rq.reply(@intCast(target), 0);
}

/// CLOSE: the fd.
fn handleClose(rq: *const Rq) void {
    const fd = fdLookup(rq.fd()) orelse
        return rq.fail(status.WASMOS_ERR_FS_BAD_FD);
    fd.* = .{};
    rq.reply(0, 0);
}

/// READDIR: list the directory the request NAMES into the client's buffer,
/// from the request's cursor, as many whole lines as fit (driver.FsListing),
/// and answer once with bytes, entries and the cursor to continue from.
///
/// On IPC the request carries a descriptor and the path in fs-manager's buffer
/// (arg0 = their size, arg2 = the buffer); on a channel a cursor and the path
/// follow in the payload and the listing goes into the result target. This
/// driver holds no working directory of
/// its own: fs-manager owns the cwd and resolves it to a mount-relative path
/// before forwarding, so a listing depends on the request rather than on
/// whatever the previous request left behind.
///
/// Directories carry a trailing "/" and links a trailing "/@", which is what the
/// CLI renders. `.` and `..` are not listed, matching every other backend: they
/// resolve whether or not they appear. The cursor counts entries in node-table
/// order.
///
/// The directory is fs-manager's working directory, already resolved, so a link
/// on the way to it means one replaced a directory since: NOT_FOUND, as for any
/// directory that is gone.
fn handleReaddir(rq: *const Rq) void {
    var listing: driver.FsListing = .{};
    var inline_sink: [FS_INLINE_MAX]u8 = undefined;
    var target: chan.ResultTarget = .{};
    const path: []const u8 = if (rq.msg) |m|
        switch (listing.begin(m.arg2, m.arg0, driver.endpointOwner(m.source), &g_path)) {
            .err => |code| return rq.fail(code),
            .ok => |p| p,
        }
    else listed: {
        // A channel request: the cursor and the path after it; the listing
        // goes into the request's result target, inline or at its offset.
        const r = rq.req.?;
        const b = r.bytes();
        const rec = rq.record(driver.FsReaddirReq) orelse
            return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS);
        const head: usize = @sizeOf(driver.FsReaddirReq);
        const cursor = rec.cursor;
        const len: usize = rec.path_len;
        if (len > b.len - head) return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS);
        if (len >= g_path.len) return rq.fail(status.WASMOS_ERR_FS_PATH_TOO_LONG);
        @memcpy(g_path[0..len], b[head..][0..len]);
        const got = g_svc.resultTarget(r.ref, &target);
        if (got != 0) return rq.fail(got);
        if (target.kind == chan.RESULT_INLINE) {
            const cap: usize = @min(target.capacity, inline_sink.len);
            listing.initInline(inline_sink[0..cap], cursor);
        } else {
            listing.initBuffer(@bitCast(target.buffer_id), target.offset, target.capacity, cursor);
        }
        break :listed g_path[0..len];
    };
    if (path.len == 0) return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    const dir = resolve(ROOT, path) orelse
        return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND);
    if (!g_nodes[dir].is_dir) {
        return rq.fail(status.WASMOS_ERR_FS_NOT_DIR);
    }
    var i: u16 = 0;
    while (i < MAX_NODES) : (i += 1) {
        if (!g_nodes[i].in_use or i == ROOT or g_nodes[i].parent != dir) continue;
        const kind: driver.FsListing.Kind = if (g_nodes[i].is_link)
            .link
        else if (g_nodes[i].is_dir)
            .dir
        else
            .file;
        if (!listing.add(nameOf(i), kind)) break;
    }
    if (listing.failure() != 0) return rq.fail(listing.failure());
    const words = listing.reply();
    const result: ?[]const u8 = if (rq.req != null and target.kind == chan.RESULT_INLINE)
        inline_sink[0..@intCast(words[0])]
    else
        null;
    rq.answer(0, .{ 0, words[0], words[1], words[2] }, result);
}

/// MKDIR, UNLINK and RMDIR: the path (Rq.path).
///
/// The last component is never followed: UNLINK of a link removes the link, RMDIR
/// of one is NOT_DIR, and MKDIR over one is EXISTS. A link on the way to it is
/// redirected.
///
/// A node with a descriptor open on it is refused rather than freed: a descriptor
/// holds the node index, so removing it underneath one would leave that
/// descriptor addressing a slot the next create reuses.
fn handleNamespace(cwd: u16, rq: *const Rq) void {
    const path = switch (rq.path(0, &g_path)) {
        .err => |code| return rq.fail(code),
        .ok => |p| p,
    };
    const split = switch (splitWalk(cwd, path)) {
        .split => |sp| sp,
        .link => |r| return rq.redirect(r, 0),
        else => return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND),
    };
    const existing = lookup(split.parent, split.name);

    switch (rq.opcode()) {
        op.FS_IPC_MKDIR_REQ => {
            if (existing != null) {
                return rq.fail(status.WASMOS_ERR_FS_EXISTS);
            }
            _ = nodeAlloc(split.parent, split.name, true) orelse
                return rq.fail(status.WASMOS_ERR_FS_NO_SPACE);
        },
        op.FS_IPC_UNLINK_REQ => {
            const node = existing orelse
                return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND);
            if (g_nodes[node].is_dir) {
                return rq.fail(status.WASMOS_ERR_FS_IS_DIR);
            }
            if (nodeIsOpen(node)) {
                return rq.fail(status.WASMOS_ERR_FS_OPEN);
            }
            nodeFree(node);
        },
        op.FS_IPC_RMDIR_REQ => {
            const node = existing orelse
                return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND);
            if (!g_nodes[node].is_dir) {
                return rq.fail(status.WASMOS_ERR_FS_NOT_DIR);
            }
            if (lookupAny(node) != null) {
                return rq.fail(status.WASMOS_ERR_FS_NOT_EMPTY);
            }
            nodeFree(node);
        },
        else => return rq.fail(status.WASMOS_ERR_FS_UNSUPPORTED),
    }
    rq.reply(0, 0);
}

/// RENAME: the source (Rq.path 0) and the destination (Rq.path 1), as
/// fs-manager writes them. Neither last component is followed: a link is renamed, or replaced,
/// as itself. A link on the way to either is redirected, naming which path.
///
/// An existing destination FILE is replaced and its data released, as POSIX
/// requires; an existing destination DIRECTORY is refused, because freeing what
/// it holds would be a recursive delete rather than a rename. An open source or
/// destination is refused, since a descriptor names the node it was opened on.
fn handleRename(cwd: u16, rq: *const Rq) void {
    const from = switch (rq.path(0, &g_path)) {
        .err => |code| return rq.fail(code),
        .ok => |p| p,
    };
    const to = switch (rq.path(1, &g_path2)) {
        .err => |code| return rq.fail(code),
        .ok => |p| p,
    };
    const from_split = switch (splitWalk(cwd, from)) {
        .split => |sp| sp,
        .link => |r| return rq.redirect(r, 0),
        // The root, or a name ending in `.` or `..`, names nothing to move.
        .invalid => return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS),
        else => return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND),
    };
    const src = lookup(from_split.parent, from_split.name) orelse
        return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND);
    const dst = switch (splitWalk(cwd, to)) {
        .split => |sp| sp,
        .link => |r| return rq.redirect(r, 1),
        else => return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND),
    };
    if (nodeIsOpen(src)) return rq.fail(status.WASMOS_ERR_FS_BUSY);
    // A directory cannot be moved beneath itself: the subtree would leave the
    // root and be unreachable from every path.
    if (g_nodes[src].is_dir and isAncestor(src, dst.parent)) {
        return rq.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    }

    if (lookup(dst.parent, dst.name)) |victim| {
        if (victim == src) return rq.reply(0, 0);
        if (g_nodes[victim].is_dir) {
            return rq.fail(status.WASMOS_ERR_FS_IS_DIR);
        }
        if (nodeIsOpen(victim)) {
            return rq.fail(status.WASMOS_ERR_FS_BUSY);
        }
        nodeFree(victim);
    }
    g_nodes[src].parent = dst.parent;
    g_nodes[src].name_len = @intCast(dst.name.len);
    @memset(&g_nodes[src].name, 0);
    @memcpy(g_nodes[src].name[0..dst.name.len], dst.name);
    rq.reply(0, 0);
}

/// SYMLINK: the link's path (Rq.path 0) and its target (Rq.path 1), as
/// fs-manager writes them. The target is stored verbatim; it
/// need not exist. An existing entry at the path, a link included, is EXISTS.
fn handleSymlink(cwd: u16, rq: *const Rq) void {
    const path = switch (rq.path(0, &g_path)) {
        .err => |code| return rq.fail(code),
        .ok => |p| p,
    };
    const target = switch (rq.path(1, &g_path2)) {
        .err => |code| return rq.fail(code),
        .ok => |p| p,
    };
    const split = switch (splitWalk(cwd, path)) {
        .split => |sp| sp,
        .link => |r| return rq.redirect(r, 0),
        else => return rq.fail(status.WASMOS_ERR_FS_NOT_FOUND),
    };
    if (lookup(split.parent, split.name) != null) {
        return rq.fail(status.WASMOS_ERR_FS_EXISTS);
    }
    _ = linkCreate(split.parent, split.name, target) orelse
        return rq.fail(status.WASMOS_ERR_FS_NO_SPACE);
    rq.reply(0, 0);
}

// --- dispatch ----------------------------------------------------------------

/// Serve one FS_IPC_* request, from either transport.
///
/// Every path is resolved from ROOT: this driver holds no working directory.
/// fs-manager owns the cwd and rewrites each path to a mount-relative absolute
/// one before forwarding, so a request means the same thing whoever sent it and
/// whatever came before it. FS_IPC_CHDIR_REQ is consequently NOT served here --
/// it is a client-to-fs-manager opcode, and a backend that answered it would be
/// keeping a second copy of state it is not the authority on.
fn dispatch(rq: *const Rq) void {
    switch (rq.opcode()) {
        op.FS_IPC_READY_REQ => rq.reply(0, 0),
        op.FS_IPC_OPEN_REQ => handleOpen(ROOT, rq),
        op.FS_IPC_STAT_REQ => handleStat(ROOT, rq),
        op.FS_IPC_READ_REQ => handleRead(rq),
        op.FS_IPC_WRITE_REQ => handleWrite(rq),
        op.FS_IPC_SEEK_REQ => handleSeek(rq),
        op.FS_IPC_CLOSE_REQ => handleClose(rq),
        op.FS_IPC_READDIR_REQ => handleReaddir(rq),
        op.FS_IPC_MKDIR_REQ, op.FS_IPC_UNLINK_REQ, op.FS_IPC_RMDIR_REQ => handleNamespace(ROOT, rq),
        op.FS_IPC_RENAME_REQ => handleRename(ROOT, rq),
        op.FS_IPC_SYMLINK_REQ => handleSymlink(ROOT, rq),
        // Everything else, including the retired READ_APP: this backend says so
        // rather than staying silent, because a client with no reply waits
        // forever.
        else => rq.fail(status.WASMOS_ERR_FS_UNSUPPORTED),
    }
}

/// An UNMOUNT quiesce from `context`, which ends this process when the context
/// is the mount owner's (driver.trust): the context of the `fs.vfs` holder's
/// BACKEND_INFO.
///
/// The UNMOUNT ends the process because, after an unmount, the machine keeps
/// running and the path may be mounted again -- but this process still holds
/// the two registrations derived from that path, the `fs.backend` class
/// instance and its service name, and both are keyed on the OWNER CONTEXT. A
/// surviving backend therefore blocks its own replacement: the next driver
/// cannot claim either, never reports ready, and the mount fails on
/// fs-manager's spawn deadline. Ending the process is what releases them.
///
/// It ends by RESOLVING THE ROOT TASK'S PARK, not by calling proc_exit here.
/// This runs inside the event loop's dispatch, with the runner's frames live
/// below it; exiting from that point leaves the runner mid-callback and wedged
/// the next mount rather than failing it. Resolving the park lets this handler
/// unwind, the root task complete, and the runner tear the process down on its
/// own terms.
///
/// Only the mount's OWNER may end this process: an ordinary client that found
/// this backend through the `fs.backend` class could otherwise unmount it,
/// bypassing fs-manager's busy and bootstrap rules, and for the root instance
/// taking the whole namespace down. Returns whether it was honoured.
fn unmountFrom(context: u32) bool {
    const t = g_trust orelse return false;
    if (!driver.trust.mayUnmount(t, context)) {
        driver.log("[fs-tmpfs] ignoring an unmount from something that does not own this mount");
        return false;
    }
    g_unmounted = true;
    _ = g_park_promise.resolve(0);
    return true;
}

/// The context owning `endpoint`, 0 when none does.
fn contextOf(endpoint_id: i32) u32 {
    const ctx = driver.endpointOwner(endpoint_id);
    return if (ctx > 0) @intCast(ctx) else 0;
}

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    // A hangup or an offer is the kernel's (abi/opcodes.yaml `sender:
    // kernel`), no request, and never answered: the channel service and the
    // hangup hook take them.
    if (msg.type == op.WASMOS_IPC_HANGUP or msg.type == op.WASMOS_IPC_BORROW_OFFER) return;
    if (msg.type == op.FSMGR_IPC_BACKEND_INFO_REQ) {
        // Judged by the trust rule: held until `fs.vfs` binds, then answered,
        // naming the mount owner when it came from the holder.
        var info: driver.trust.Info = std.mem.zeroes(driver.trust.Info);
        info.kind = driver.trust.INFO_IPC;
        info.context = contextOf(msg.source);
        info.msg = .{
            .type = msg.type,
            .request_id = msg.request_id,
            .arg0 = msg.arg0,
            .arg1 = msg.arg1,
            .arg2 = msg.arg2,
            .arg3 = msg.arg3,
            .source = msg.source,
            .destination = msg.destination,
        };
        const t = g_trust orelse return answerInfo(null, &info, 0);
        _ = driver.trust.backendInfo(t, &info);
        return;
    }
    // A quiesce, for either reason. There is nothing to flush: this filesystem
    // IS memory, so its contents do not outlive the process and no write makes
    // them recoverable. DONE is owed all the same -- fs-manager waits for it
    // before dropping the mount, and the machine shutdown sequence is sequential,
    // so a participant that never answers stalls everyone behind it.
    //
    // The namespace is NOT cleared: fs-manager has already stopped routing to
    // this backend by the time it sends WASMOS_SHUTDOWN_REASON_UNMOUNT, and
    // freeing the arena here would only race a request already in flight.
    //
    // DONE is sent FIRST, so fs-manager has the reply queued before an UNMOUNT
    // ends the process; a machine shutdown is not gated and does not end it.
    if (msg.type == op.WASMOS_IPC_SHUTDOWN_REQ) {
        _ = driver.send(msg.source, endpoint(), op.WASMOS_IPC_SHUTDOWN_DONE, msg.request_id, 0, 0, 0, 0);
        if (msg.arg0 == SHUTDOWN_REASON_UNMOUNT) _ = unmountFrom(contextOf(msg.source));
        return;
    }
    const rq: Rq = .{ .msg = msg };
    dispatch(&rq);
}

// --- the channel ---------------------------------------------------------------

/// The channel service: fs-manager's control, ipc and data channels and the
/// shared pool, admitted by the trust rule (doc 33, "What a backend believes,
/// and from whom").
var g_svc: chan.Service = .{};
var g_trust: ?*driver.trust.Trust = null;
var g_hangup_hook: co.HangupHook = .{};

/// The largest inline result this backend writes (driver.trust.LIMIT_INLINE_BYTES).
const FS_INLINE_MAX: usize = driver.trust.LIMIT_INLINE_BYTES;

/// The service's on_request: every request completes inside it, as on IPC.
/// The UNMOUNT `WASMOS_IPC_SHUTDOWN_REQ` ({u32 reason}) is honoured only on the
/// mount owner's channels and completes WASMOS_ERR_FS_NOT_AUTHORIZED on any
/// other; an opcode outside the backend protocol (an FSMGR_IPC_* administration
/// opcode, anything else) completes WASMOS_ERR_CHAN_BAD_REQUEST.
fn onRequest(svc: *chan.Service, req: *const chan.Req, user: ?*anyopaque) callconv(.c) i32 {
    _ = user;
    const rq: Rq = .{ .req = req };
    const opcode: i32 = @bitCast(req.opcode);
    if (opcode == op.FSMGR_IPC_BACKEND_INFO_REQ) {
        var info: driver.trust.Info = std.mem.zeroes(driver.trust.Info);
        info.kind = driver.trust.INFO_CHAN;
        info.context = req.client_context;
        info.ref = .{ .index = req.ref.index, .generation = req.ref.generation };
        const t = g_trust orelse {
            answerInfo(null, &info, 0);
            return 0;
        };
        _ = driver.trust.backendInfo(t, &info);
        return 0;
    }
    // Anything but the backend protocol is a bad request, from anyone; a
    // protocol request is served only from the `fs.vfs` holder's context
    // (driver.trust.mayServe), and waits in its SQ while the name is unbound
    // (doc 33, "What a backend believes, and from whom").
    if (opcode != op.WASMOS_IPC_SHUTDOWN_REQ and
        (opcode < op.FS_IPC_OPEN_REQ or opcode >= op.FSMGR_IPC_BACKEND_INFO_REQ))
    {
        _ = svc.complete(req.ref, status.WASMOS_ERR_CHAN_BAD_REQUEST, null, null);
        return 0;
    }
    const serve = if (g_trust) |t|
        driver.trust.mayServe(t, req.client_context)
    else
        status.WASMOS_ERR_FS_NOT_AUTHORIZED;
    if (serve == chan.DEFER) return chan.DEFER;
    if (serve != 0) {
        _ = svc.complete(req.ref, serve, null, null);
        return 0;
    }
    if (opcode == op.WASMOS_IPC_SHUTDOWN_REQ) {
        // The quiesce's payload: {u32 reason}.
        const b = req.bytes();
        const reason: u32 = if (b.len >= 4) std.mem.readInt(u32, b[0..4], .little) else 0;
        if (reason != @as(u32, @intCast(SHUTDOWN_REASON_UNMOUNT))) {
            _ = svc.complete(req.ref, status.WASMOS_ERR_CHAN_BAD_REQUEST, null, null);
        } else if (unmountFrom(req.client_context)) {
            _ = svc.complete(req.ref, 0, null, null);
        } else {
            _ = svc.complete(req.ref, status.WASMOS_ERR_FS_NOT_AUTHORIZED, null, null);
        }
        return 0;
    }
    dispatch(&rq);
    return 0;
}

fn onOpen(svc: *chan.Service, c: *chan.SvcChan, context: u32, user: ?*anyopaque) callconv(.c) i32 {
    _ = svc;
    _ = user;
    const t = g_trust orelse return status.WASMOS_NOMEM;
    return driver.trust.onOpen(t, c, context);
}

fn onDrop(svc: *chan.Service, c: *chan.SvcChan, context: u32, user: ?*anyopaque) callconv(.c) void {
    _ = svc;
    _ = context;
    _ = user;
    if (g_trust) |t| driver.trust.onDrop(t, c);
}

const g_chan_ops: chan.ServiceOps = .{
    .on_open = onOpen,
    .on_request = onRequest,
    .on_drop = onDrop,
};

/// The trust rule's hangups: the holder's end unbinds `fs.vfs`.
fn onHangup(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    if (g_trust) |t| driver.trust.onHangup(t, @bitCast(msg.arg0), @bitCast(msg.arg1));
}

/// The trust rule's ready: nothing. tmpfs signals ready at bring-up
/// (driver.notifyReady in prepare): the root instance is spawned before
/// fs-manager exists, so its ready cannot wait for fs-manager's BACKEND_INFO.
fn trustReady(user: ?*anyopaque) callconv(.c) void {
    _ = user;
}

const g_trust_ops: driver.trust.Ops = .{ .answer_info = answerInfo, .ready = trustReady };

/// Serve the backend protocol on channels beside IPC: the channel service on
/// the runner's loop and the trust rule following `fs.vfs` through the libsys
/// service watch on the same loop. A failure leaves the IPC path serving and is
/// logged.
fn serveChannels() void {
    var limits: chan.Limits = .{};
    driver.trust.limits(&limits, driver.trust.RESERVE_DEFAULT);
    g_trust = driver.trust.create(&g_trust_ops, null, &g_svc, driver.trust.RESERVE_DEFAULT);
    const t = g_trust orelse return driver.log("[fs-tmpfs] channel trust: out of memory");
    if (g_svc.serve(loop(), &limits, &g_chan_ops, null) != 0) {
        return driver.log("[fs-tmpfs] channel service did not start");
    }
    g_hangup_hook.on_hangup = onHangup;
    _ = loop().addHangupHook(&g_hangup_hook);
    if (driver.trust.watchStart(t, loop(), g_proc_endpoint) != 0) {
        driver.log("[fs-tmpfs] fs.vfs watch did not start");
    }
}

// --- bring-up ----------------------------------------------------------------

/// Settle this instance's mount path from the `mount=` startup argument, falling
/// back to the root when the spawner named none.
///
/// The mount is a decision made by whoever spawned this process, not something
/// this one can observe, so it is read once and never revisited. The root
/// instance the kernel's init spawns by module index gets no arguments at all,
/// which is what the fallback is for. A path that is not absolute is refused
/// rather than repaired: a relative mount would name a different directory
/// depending on who asked.
///
/// Returns false when the argument is present but unusable, which leaves this
/// process running but unregistered rather than mounted somewhere it was not
/// asked to be.
///
/// TODO: a SUBSYSTEM=="boot" device-manager rule parses only SUBSYSTEM and RUN
/// (parse_always_spawn_rule_line), so it cannot carry ENV{MOUNT} and a second
/// tmpfs instance cannot yet be spawned from the rule files. Until it can, a
/// non-root instance needs a spawner that passes startup arguments itself.
fn resolveMount() bool {
    const requested = driver.findArg(driver.startupArgs(), "mount=") orelse DEFAULT_MOUNT;
    if (requested.len == 0 or requested[0] != '/' or requested.len > MOUNT_MAX) {
        var line = driver.Line{};
        _ = line.str("[fs-tmpfs] unusable mount=").str(requested).str("; not registering");
        line.end();
        return false;
    }
    @memcpy(g_mount[0..requested.len], requested);
    g_mount_len = requested.len;

    // Named after the MOUNT, not the driver. Nothing looks a filesystem backend
    // up by name -- fs-manager finds them by CLASS -- but the kernel's panic dump
    // reads it, and it is the only copy of this mount's identity the kernel has.
    // A path too deep to name falls back to a fingerprint rather than being
    // truncated, since two truncated paths could claim one name; see
    // driver.serviceNameFromMount.
    g_service_name_len = driver.serviceNameFromMount(&g_service_name, "tmpfs", requested);
    if (g_service_name_len == 0) {
        var line = driver.Line{};
        _ = line.str("[fs-tmpfs] service name could not be built for ").str(requested);
        line.end();
        return false;
    }
    return true;
}

fn prepare(user: ?*anyopaque, arg0: i32, arg1: i32, arg2: i32, arg3: i32) callconv(.c) void {
    _ = user;
    _ = arg0;
    _ = arg1;
    _ = arg2;
    _ = arg3;

    loop().default_on_message = @ptrCast(&onMessage);
    g_proc_endpoint = driver.procEndpoint();

    // Hand the storage core its memory before anything can ask it for a block,
    // and seed the filesystem's own root -- the one node no request creates or
    // removes.
    store.chunk_source = &wasmChunk;
    store.reset();

    if (!resolveMount()) return;

    // The channel side starts before the class registration, so the `fs.vfs`
    // holder is being resolved by the time fs-manager can know this backend.
    serveChannels();

    // Register the concrete name plus the `fs.backend` class. fs-manager
    // discovers backends through that class and PULLS the mount info, so there is
    // no push registration here. Claiming a class needs the svc.class capability
    // (see linker.metadata).
    //
    // The instance is a fingerprint of the mount path rather than a packed
    // (kind, unit) pair: a tmpfs has no unit, and the path is the only thing that
    // tells two instances apart. The registry refuses a second claim on a live
    // instance, so two instances asked to mount at one path cannot both serve it.
    // The refusal does not surface here as a failure, though: the process manager
    // answers a refused claim with no reply at all, so this call blocks rather
    // than returning null (FIXME in process_manager_services.c).
    if (driver.registerService(
        g_proc_endpoint,
        endpoint(),
        g_service_name[0..g_service_name_len],
        BACKEND_CLASS,
        driver.fingerprint(mountPath()),
        1,
    ) == null) {
        var line = driver.Line{};
        _ = line.str("[fs-tmpfs] fs.backend register failed for mount ").str(mountPath());
        line.end();
        return;
    }

    var line = driver.Line{};
    _ = line.str("[fs-tmpfs] ready mount=").str(mountPath());
    _ = line.str(" nodes=").dec(MAX_NODES);
    _ = line.str(" capacity<=").dec(MAX_BLOCK_CHUNKS * BLOCKS_PER_CHUNK * BLOCK).str("B");
    line.end();

    // Ready is signalled here rather than deferred until fs-manager's first pull,
    // as fs-init defers it: nothing in the system waits on this driver's readiness
    // to decide whether a mount exists, and a deferral would leave the process
    // unready forever if the class pull never came.
    driver.notifyReady(g_proc_endpoint);
}

/// The root task parks and stays parked.
///
/// Every request is served from `onMessage`, which runs on the event loop, so
/// there is no work here at all. Parking on a future nothing resolves is what
/// keeps the runner in `wasmos_sys_event_loop_poll`, which blocks on the loop's
/// select set -- an idle tmpfs therefore sleeps rather than spins.
fn rootTask(user: ?*anyopaque, out_value: *usize) callconv(.c) i32 {
    _ = user;
    _ = out_value;
    if (g_unmounted) {
        // Resumed because the park was resolved by an UNMOUNT quiesce. Completing
        // ends the runner's loop, which is how this filesystem goes away: its
        // process exits, and the class instance and service name derived from its
        // mount path are released for whatever mounts there next.
        return co.TaskResult.complete;
    }
    g_park_future.init(&g_park_promise);
    switch (g_park_future.awaitValue()) {
        .pending => return co.TaskResult.yielded,
        // The runtime refused the park, which it does only for a future owned by
        // another runtime. Yield rather than complete: a completed root task ends
        // the runner's loop and takes the filesystem down with it.
        else => return co.TaskResult.yielded,
    }
}

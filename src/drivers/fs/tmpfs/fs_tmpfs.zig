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
//! One current directory per connection
//! ------------------------------------
//! A backend sees every client through fs-manager's single reply endpoint and
//! cannot tell two clients apart, so the working directory tracked here is
//! fs-manager's, not any one client's. READDIR names the directory it lists in
//! the request itself, so a listing never depends on it; see
//! docs/architecture/18-filesystem-stack.md.
//!
//! Why an async service
//! --------------------
//! The manifest entry is `async_initialize`: the libsys runner owns the endpoint,
//! the event loop and the coroutine runtime, and `onMessage` is dispatched from
//! that loop. Every operation here completes in memory with no downstream call,
//! so the root task has nothing to do and parks forever on a future nothing
//! resolves — which is what makes the runner's poll park on the select set
//! instead of spinning.
const driver = @import("driver.zig");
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
/// Set when an UNMOUNT quiesce has been answered, so the root task completes on
/// its next resume instead of parking again. Read only by rootTask.
/// The endpoint that pulled this backend's info: fs-manager, which owns the
/// mount. Only it may end this process by unmounting. -1 until the first pull.
var g_mount_owner: i32 = -1;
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

/// The working directory held for the endpoint `source`, claiming a slot on first
/// sight. Null when every slot is taken.
/// Answer a request. A negative `a0` is a packed reason and makes this an error
/// reply, which is why every status this driver produces is either a datum or a
/// code from `abi/errors.yaml`.
fn reply(dest: i32, request_id: i32, a0: i32, a1: i32) void {
    const kind: i32 = if (a0 >= 0) op.FS_IPC_RESP else op.FS_IPC_ERROR;
    _ = driver.send(dest, endpoint(), kind, request_id, a0, a1, 0, 0);
}

fn fail(dest: i32, request_id: i32, code: i32) void {
    _ = driver.send(dest, endpoint(), op.FS_IPC_ERROR, request_id, code, 0, 0, 0);
}

/// Answer a request whose walk met the link `r.node` with FS_IPC_SYMLINK_REDIRECT
/// (abi/opcodes.yaml): the target goes to offset 0 of the request's path buffer,
/// which fs-manager owns and lends READ|WRITE, and fs-manager follows it. `which`
/// is the request's path that was walked (1: RENAME's destination). This
/// filesystem never follows a link itself: a target may name another mount.
fn redirect(msg: *const co.IpcMessage, r: Redirect, which: i32) void {
    const len: usize = readAt(r.node, 0, &g_link);
    if (len == 0 or len != g_nodes[r.node].size) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_CORRUPT);
    }
    if (!driver.bufferWrite(msg.arg2, g_link[0..len], 0)) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BUFFER);
    }
    _ = driver.send(
        msg.source,
        endpoint(),
        op.FS_IPC_SYMLINK_REDIRECT,
        msg.request_id,
        @intCast(r.consumed),
        @intCast(len),
        which,
        0,
    );
}

fn fdLookup(fd: i32) ?*Fd {
    if (fd < FD_BASE or fd >= FD_BASE + @as(i32, MAX_FDS)) return null;
    const slot = &g_fds[@intCast(fd - FD_BASE)];
    return if (slot.in_use) slot else null;
}

// --- operations --------------------------------------------------------------

/// Report this backend's identity into the buffer fs-manager supplied.
///
/// fs-manager is the CLIENT of this exchange and owns any buffer it carries
/// (docs/architecture/12-dma-transfers.md), so this writes into a grant and owns
/// nothing. `kind` places this backend outside the block-backed set and `fs_type`
/// names the filesystem; a reply whose name length is 0 is malformed and the
/// backend is not registered.
///
/// The last argument is the length of the DEVICE ID that would follow the name in
/// the same buffer, and it is 0 here: this filesystem is held in linear memory
/// and sits on no block device, so `mount` names no device for it. That is an
/// absence, not an unknown.
fn handleBackendInfo(msg: *const co.IpcMessage) void {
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
}

/// OPEN: arg0 = path length, arg1 = flags, arg2 = the client's buffer holding the
/// path.
fn handleOpen(cwd: u16, msg: *const co.IpcMessage) void {
    const path = switch (takePath(msg.arg2, msg.arg0, 0, &g_path)) {
        .err => |code| return fail(msg.source, msg.request_id, code),
        .ok => |p| p,
    };
    const flags = msg.arg1;
    if ((flags & ~O_KNOWN_MASK) != 0 or (flags & O_ACCESS_MASK) == O_ACCESS_MASK) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_ARGS);
    }
    const writable = (flags & O_ACCESS_MASK) != 0;
    if (!writable and (flags & (O_APPEND | O_TRUNC)) != 0) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_ARGS);
    }

    // A final link is followed unless the open says O_NOFOLLOW, and then it is
    // refused: a link has no contents to open. O_CREAT through a dangling link
    // is followed too, and creates the target where fs-manager resolves it.
    const nofollow = (flags & abi.FS_PATH_NOFOLLOW) != 0;
    const target: u16 = switch (walk(cwd, path, !nofollow)) {
        .link => |r| return redirect(msg, r, 0),
        .node => |n| n,
        .missing, .not_dir => created: {
            if ((flags & O_CREAT) == 0) {
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND);
            }
            switch (splitWalk(cwd, path)) {
                .link => |r| return redirect(msg, r, 0),
                .split => |split| break :created nodeAlloc(split.parent, split.name, false) orelse
                    return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NO_SPACE),
                else => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND),
            }
        },
    };
    if (g_nodes[target].is_link) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_IS_SYMLINK);
    }
    if (g_nodes[target].is_dir) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_IS_DIR);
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
        return reply(msg.source, msg.request_id, FD_BASE + @as(i32, @intCast(i)), 0);
    }
    fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NO_FD);
}

/// STAT: arg0 = path length, arg1 = FS_PATH_NOFOLLOW or 0, arg2 = the path's
/// buffer. Replies with the size in arg0 and the mode in arg1. A final link is
/// followed, or reported itself under FS_PATH_NOFOLLOW: S_IFLNK | 0777, with the
/// target's length as its size.
fn handleStat(cwd: u16, msg: *const co.IpcMessage) void {
    const path = switch (takePath(msg.arg2, msg.arg0, 0, &g_path)) {
        .err => |code| return fail(msg.source, msg.request_id, code),
        .ok => |p| p,
    };
    const node: u16 = switch (walk(cwd, path, (msg.arg1 & abi.FS_PATH_NOFOLLOW) == 0)) {
        .link => |r| return redirect(msg, r, 0),
        .node => |n| n,
        else => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND),
    };
    const mode: i32 = if (g_nodes[node].is_link)
        S_IFLNK | 0o777
    else if (g_nodes[node].is_dir)
        S_IFDIR | 0o755
    else
        S_IFREG | 0o644;
    reply(msg.source, msg.request_id, @intCast(g_nodes[node].size), mode);
}

/// READ: arg0 = fd, arg1 = byte count, arg2 = the client's buffer to fill.
fn handleRead(msg: *const co.IpcMessage) void {
    const fd = fdLookup(msg.arg0) orelse
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_FD);
    if (msg.arg1 < 0) return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_ARGS);
    if ((fd.flags & O_ACCESS_MASK) == O_WRONLY) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_ACCESS);
    }

    var want: usize = @intCast(msg.arg1);
    const room = driver.xferBufferSize();
    if (want > room) want = room;

    var done: usize = 0;
    while (done < want) {
        var chunk: usize = want - done;
        if (chunk > BLOCK) chunk = BLOCK;
        const got: usize = readAt(fd.node, fd.offset + @as(u32, @intCast(done)), g_stage[0..chunk]);
        if (got == 0) break;
        if (!driver.bufferWrite(msg.arg2, g_stage[0..got], @intCast(done))) {
            return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BUFFER);
        }
        done += got;
        if (got < chunk) break;
    }
    fd.offset += @intCast(done);
    reply(msg.source, msg.request_id, @intCast(done), 0);
}

/// WRITE: arg0 = fd, arg1 = byte count, arg2 = the client's buffer to drain.
fn handleWrite(msg: *const co.IpcMessage) void {
    const fd = fdLookup(msg.arg0) orelse
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_FD);
    if (msg.arg1 < 0) return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_ARGS);
    // An access-mode violation on the descriptor, whatever the filesystem
    // permits: this one was opened for reading.
    if ((fd.flags & O_ACCESS_MASK) == 0) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_ACCESS);
    }

    var want: usize = @intCast(msg.arg1);
    const room = driver.xferBufferSize();
    if (want > room) want = room;

    var done: usize = 0;
    while (done < want) {
        var chunk: usize = want - done;
        if (chunk > BLOCK) chunk = BLOCK;
        if (!driver.bufferReadBytes(msg.arg2, g_stage[0..chunk], @intCast(done))) {
            return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BUFFER);
        }
        const stored: usize = writeAt(fd.node, fd.offset + @as(u32, @intCast(done)), g_stage[0..chunk]);
        done += stored;
        if (stored < chunk) break; // the pool is full: report a short write
    }
    if (done == 0 and want != 0) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NO_SPACE);
    }
    fd.offset += @intCast(done);
    reply(msg.source, msg.request_id, @intCast(done), 0);
}

/// SEEK: arg0 = fd, arg1 = delta, arg2 = whence. An offset outside [0, size] is
/// refused rather than clamped, so SEEK_END with a positive delta fails instead
/// of extending the file.
fn handleSeek(msg: *const co.IpcMessage) void {
    const fd = fdLookup(msg.arg0) orelse
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_FD);
    const size: i64 = g_nodes[fd.node].size;
    const base: i64 = switch (msg.arg2) {
        SEEK_SET => 0,
        SEEK_CUR => @intCast(fd.offset),
        SEEK_END => size,
        else => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_ARGS),
    };
    const target = base + @as(i64, msg.arg1);
    if (target < 0 or target > size) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_RANGE);
    }
    fd.offset = @intCast(target);
    reply(msg.source, msg.request_id, @intCast(target), 0);
}

/// CLOSE: arg0 = fd.
fn handleClose(msg: *const co.IpcMessage) void {
    const fd = fdLookup(msg.arg0) orelse
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_FD);
    fd.* = .{};
    reply(msg.source, msg.request_id, 0, 0);
}

/// CHDIR: arg0 = path length, arg2 = the client's buffer. A zero length names the
/// filesystem's own root, which is how fs-manager asks for it.
/// READDIR: list the directory the request NAMES into the client's buffer,
/// from the request's cursor, as many whole lines as fit (driver.FsListing),
/// and answer once with bytes, entries and the cursor to continue from.
///
/// The request carries a descriptor and the path in fs-manager's buffer (arg0 =
/// their size, arg2 = the buffer). This driver holds no working directory of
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
fn handleReaddir(msg: *const co.IpcMessage) void {
    var listing: driver.FsListing = .{};
    const path = switch (listing.begin(msg.arg2, msg.arg0, driver.endpointOwner(msg.source), &g_path)) {
        .err => |code| return fail(msg.source, msg.request_id, code),
        .ok => |p| p,
    };
    if (path.len == 0) return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_ARGS);
    const dir = resolve(ROOT, path) orelse
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND);
    if (!g_nodes[dir].is_dir) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_DIR);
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
    if (listing.failure() != 0) return fail(msg.source, msg.request_id, listing.failure());
    const words = listing.reply();
    _ = driver.send(msg.source, endpoint(), op.FS_IPC_RESP, msg.request_id, 0, words[0], words[1], words[2]);
}

/// MKDIR, UNLINK and RMDIR: arg0 = path length, arg2 = the path's buffer.
///
/// The last component is never followed: UNLINK of a link removes the link, RMDIR
/// of one is NOT_DIR, and MKDIR over one is EXISTS. A link on the way to it is
/// redirected.
///
/// A node with a descriptor open on it is refused rather than freed: a descriptor
/// holds the node index, so removing it underneath one would leave that
/// descriptor addressing a slot the next create reuses.
fn handleNamespace(cwd: u16, msg: *const co.IpcMessage) void {
    const path = switch (takePath(msg.arg2, msg.arg0, 0, &g_path)) {
        .err => |code| return fail(msg.source, msg.request_id, code),
        .ok => |p| p,
    };
    const split = switch (splitWalk(cwd, path)) {
        .split => |sp| sp,
        .link => |r| return redirect(msg, r, 0),
        else => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND),
    };
    const existing = lookup(split.parent, split.name);

    switch (msg.type) {
        op.FS_IPC_MKDIR_REQ => {
            if (existing != null) {
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_EXISTS);
            }
            _ = nodeAlloc(split.parent, split.name, true) orelse
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NO_SPACE);
        },
        op.FS_IPC_UNLINK_REQ => {
            const node = existing orelse
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND);
            if (g_nodes[node].is_dir) {
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_IS_DIR);
            }
            if (nodeIsOpen(node)) {
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_OPEN);
            }
            nodeFree(node);
        },
        op.FS_IPC_RMDIR_REQ => {
            const node = existing orelse
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND);
            if (!g_nodes[node].is_dir) {
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_DIR);
            }
            if (lookupAny(node) != null) {
                return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_EMPTY);
            }
            nodeFree(node);
        },
        else => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_UNSUPPORTED),
    }
    reply(msg.source, msg.request_id, 0, 0);
}

/// RENAME: both paths travel in one buffer, the source at offset 0 and the
/// destination at arg0 + 1, as fs-manager writes them. arg0 and arg1 are their
/// lengths. Neither last component is followed: a link is renamed, or replaced,
/// as itself. A link on the way to either is redirected, naming which path.
///
/// An existing destination FILE is replaced and its data released, as POSIX
/// requires; an existing destination DIRECTORY is refused, because freeing what
/// it holds would be a recursive delete rather than a rename. An open source or
/// destination is refused, since a descriptor names the node it was opened on.
fn handleRename(cwd: u16, msg: *const co.IpcMessage) void {
    const from = switch (takePath(msg.arg2, msg.arg0, 0, &g_path)) {
        .err => |code| return fail(msg.source, msg.request_id, code),
        .ok => |p| p,
    };
    const to = switch (takePath(msg.arg2, msg.arg1, msg.arg0 + 1, &g_path2)) {
        .err => |code| return fail(msg.source, msg.request_id, code),
        .ok => |p| p,
    };
    const from_split = switch (splitWalk(cwd, from)) {
        .split => |sp| sp,
        .link => |r| return redirect(msg, r, 0),
        // The root, or a name ending in `.` or `..`, names nothing to move.
        .invalid => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_ARGS),
        else => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND),
    };
    const src = lookup(from_split.parent, from_split.name) orelse
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND);
    const dst = switch (splitWalk(cwd, to)) {
        .split => |sp| sp,
        .link => |r| return redirect(msg, r, 1),
        else => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND),
    };
    if (nodeIsOpen(src)) return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BUSY);
    // A directory cannot be moved beneath itself: the subtree would leave the
    // root and be unreachable from every path.
    if (g_nodes[src].is_dir and isAncestor(src, dst.parent)) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BAD_ARGS);
    }

    if (lookup(dst.parent, dst.name)) |victim| {
        if (victim == src) return reply(msg.source, msg.request_id, 0, 0);
        if (g_nodes[victim].is_dir) {
            return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_IS_DIR);
        }
        if (nodeIsOpen(victim)) {
            return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_BUSY);
        }
        nodeFree(victim);
    }
    g_nodes[src].parent = dst.parent;
    g_nodes[src].name_len = @intCast(dst.name.len);
    @memset(&g_nodes[src].name, 0);
    @memcpy(g_nodes[src].name[0..dst.name.len], dst.name);
    reply(msg.source, msg.request_id, 0, 0);
}

/// SYMLINK: the link's path at offset 0 (arg0 bytes) and its target at arg0 + 1
/// (arg1 bytes), as fs-manager writes them. The target is stored verbatim; it
/// need not exist. An existing entry at the path, a link included, is EXISTS.
fn handleSymlink(cwd: u16, msg: *const co.IpcMessage) void {
    const path = switch (takePath(msg.arg2, msg.arg0, 0, &g_path)) {
        .err => |code| return fail(msg.source, msg.request_id, code),
        .ok => |p| p,
    };
    const target = switch (takePath(msg.arg2, msg.arg1, msg.arg0 + 1, &g_path2)) {
        .err => |code| return fail(msg.source, msg.request_id, code),
        .ok => |p| p,
    };
    const split = switch (splitWalk(cwd, path)) {
        .split => |sp| sp,
        .link => |r| return redirect(msg, r, 0),
        else => return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NOT_FOUND),
    };
    if (lookup(split.parent, split.name) != null) {
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_EXISTS);
    }
    _ = linkCreate(split.parent, split.name, target) orelse
        return fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_NO_SPACE);
    reply(msg.source, msg.request_id, 0, 0);
}

// --- dispatch ----------------------------------------------------------------

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    if (msg.type == op.FSMGR_IPC_BACKEND_INFO_REQ) {
        // The mount's owner, learned rather than configured: fs-manager is the
        // only thing that pulls backend info, and it does so before this driver
        // reports ready. Recorded because an UNMOUNT ends this process, and the
        // sender of a shutdown is otherwise unchecked.
        g_mount_owner = msg.source;
        handleBackendInfo(msg);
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
    if (msg.type == op.WASMOS_IPC_SHUTDOWN_REQ) {
        _ = driver.send(msg.source, endpoint(), op.WASMOS_IPC_SHUTDOWN_DONE, msg.request_id, 0, 0, 0, 0);
        // An UNMOUNT quiesce ends this process, a machine shutdown does not.
        //
        // The difference is what happens next. After an unmount the machine
        // keeps running and the path may be mounted again -- but this process
        // still holds the two registrations derived from that path, the
        // `fs.backend` class instance and its service name, and both are keyed
        // on the OWNER CONTEXT. A surviving backend therefore blocks its own
        // replacement: the next driver cannot claim either, never reports ready,
        // and the mount fails on fs-manager's spawn deadline. Ending the process
        // is what releases them.
        //
        // It ends by RESOLVING THE ROOT TASK'S PARK, not by calling proc_exit
        // here. This runs inside the event loop's message dispatch, with the
        // runner's frames live below it; exiting from that point leaves the
        // runner mid-callback and wedged the next mount rather than failing it.
        // Resolving the park lets this handler unwind, the root task complete,
        // and the runner tear the process down on its own terms -- which is what
        // the root task's own comment describes as taking the filesystem down.
        //
        // DONE is sent FIRST and the send is synchronous, so fs-manager has the
        // reply queued before any of that begins.
        //
        // Only the mount's OWNER may end this process. IPC checks that a message
        // came from the endpoint it claims, not that its sender is entitled to
        // what it asks, so an ordinary client that found this backend through the
        // `fs.backend` class could otherwise unmount it by naming reason 2 --
        // bypassing fs-manager's busy and bootstrap rules, and for the root
        // instance taking the whole namespace down. A machine shutdown is not
        // gated: it does not end this process here.
        if (msg.arg0 == SHUTDOWN_REASON_UNMOUNT) {
            if (g_mount_owner >= 0 and msg.source == g_mount_owner) {
                g_unmounted = true;
                _ = g_park_promise.resolve(0);
            } else {
                driver.log("[fs-tmpfs] ignoring an unmount from something that does not own this mount");
            }
        }
        return;
    }
    // Every path is resolved from ROOT: this driver holds no working directory.
    // fs-manager owns the cwd and rewrites each path to a mount-relative absolute
    // one before forwarding, so a request means the same thing whoever sent it and
    // whatever came before it. FS_IPC_CHDIR_REQ is consequently NOT served here --
    // it is a client-to-fs-manager opcode, and a backend that answered it would be
    // keeping a second copy of state it is not the authority on.
    switch (msg.type) {
        op.FS_IPC_READY_REQ => reply(msg.source, msg.request_id, 0, 0),
        op.FS_IPC_OPEN_REQ => handleOpen(ROOT, msg),
        op.FS_IPC_STAT_REQ => handleStat(ROOT, msg),
        op.FS_IPC_READ_REQ => handleRead(msg),
        op.FS_IPC_WRITE_REQ => handleWrite(msg),
        op.FS_IPC_SEEK_REQ => handleSeek(msg),
        op.FS_IPC_CLOSE_REQ => handleClose(msg),
        op.FS_IPC_READDIR_REQ => handleReaddir(msg),
        op.FS_IPC_MKDIR_REQ, op.FS_IPC_UNLINK_REQ, op.FS_IPC_RMDIR_REQ => handleNamespace(ROOT, msg),
        op.FS_IPC_RENAME_REQ => handleRename(ROOT, msg),
        op.FS_IPC_SYMLINK_REQ => handleSymlink(ROOT, msg),
        // Everything else, including the retired READ_APP: this backend says so
        // rather than staying silent, because a client with no reply waits
        // forever.
        else => fail(msg.source, msg.request_id, status.WASMOS_ERR_FS_UNSUPPORTED),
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

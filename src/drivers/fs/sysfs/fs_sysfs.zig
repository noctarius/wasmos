//! fs_sysfs.zig — the system introspection filesystem, mounted at /sys.
//!
//! What it is
//! ----------
//! A filesystem backend whose tree holds NAMES, each registered by the service
//! that owns the data it shows, and whose values those owners render when a
//! file is opened (docs/architecture/40-sysfs.md). It reports
//! `FSMGR_BACKEND_PSEUDO` and `FS_TYPE_SYSFS` and answers the FS protocol on the
//! endpoint fs-manager reaches it on, like tmpfs.
//!
//! Two endpoints
//! -------------
//! - The FS endpoint (the runner's): fs-manager's requests, registered as the
//!   `fs.backend` instance of the mount path. They arrive as plain IPC
//!   messages or on completion channels fs-manager opens by borrow offer to
//!   the same endpoint (docs/architecture/33-completion-ports.md, "The backend
//!   protocol"); one set of handlers serves both through `To`, and the trust
//!   rule (driver.trust) decides which context's channels are admitted and
//!   believed: fs-manager's, as the `fs.vfs` holder, owns the mount and names
//!   OPEN's opener.
//! - The OWNER endpoint: the `sysfs` service class. Owners send REGISTER and
//!   UNREGISTER here, and sysfs sends RENDER, LIST and LOOKUP from here, so their
//!   answers and the hangup of an owner that ends all land on it. The process
//!   manager's answers to the lookups the entitlement check needs land here too.
//!
//! Never blocking
//! --------------
//! No request here waits for an answer. An FS request that needs an owner
//! becomes a JOB: sysfs lends the owner a buffer it owns, sends the request and
//! returns to its loop; the answer, the owner's hangup or the job's deadline
//! completes it and answers fs-manager. A channel request's job holds its
//! handle reference and completes it at the job's end. A registration whose entitlement needs
//! a service name resolved is PARKED while the process manager is asked, and
//! applied when the answer arrives. fs-manager reading /sys/mounts asks sysfs,
//! which asks fs-manager: both serve from their loops, so neither waits on the
//! other (docs/architecture/40-sysfs.md, "Never Blocking").
//!
//! Built-in nodes
//! --------------
//! sysfs serves /sys/version and the device streams in /sys/devices/char
//! itself (/dev links there): `null` reads as end of file and discards every
//! write, `zero` fills every read, and `urandom` fills every read from the
//! `hrng` class provider (virtio-rng), asked once per READ as an ENTROPY job,
//! as a render is asked of an owner. The provider is found by class: sysfs
//! subscribes to `hrng`, then enumerates it, and follows its ADD and REMOVE
//! events. WASI random_get is not used: it reads the CPU's random-number
//! instruction and fails on a CPU without one.
//!
//! Lifetimes
//! ---------
//! An owner's context ending (WASMOS_IPC_HANGUP on the owner endpoint) sweeps
//! every node it registered and fails every job pending on it. A snapshot is
//! held in the transfer buffer the owner rendered into: the owner's grant on it
//! is dropped when its answer arrives, so the text a reader sees cannot change
//! under it, and CLOSE releases the buffer.
const std = @import("std");
const driver = @import("driver.zig");
const chan = @import("chan.zig");
const co = @import("coroutine.zig");
const op = @import("wasmos_opcodes.zig");
const status = @import("wasmos_status.zig");
const abi = @import("wasmos_constants.zig");
const host = @import("wasmos_imports.zig");
const store = @import("fs_sysfs_store.zig");

const Store = store.Store;
const Node = store.Node;
const Kind = store.Kind;

// --- limits ------------------------------------------------------------------

/// Longest mount-relative path this backend resolves in one request.
const PATH_MAX: usize = 1024;

/// Bytes of the buffer lent to an owner for one render, list or lookup: the
/// request record, then the region the owner writes. A value is a line or a
/// short list, and a listing continues in the next request, so one page is
/// enough.
const OWNER_BUFFER: u32 = 4096;
/// Where the owner's answer starts in that buffer: after the request record.
const OUT_OFFSET: u32 = @sizeOf(store.Request);

/// How long an owner has to answer, in milliseconds, and the same in scheduler
/// ticks. A render past it fails the OPEN with OWNER_TIMEOUT and is not retried
/// (docs/architecture/40-sysfs.md, "Rendering").
const OWNER_TIMEOUT_MS: u32 = 5000;
const OWNER_TIMEOUT_TICKS: u32 = (OWNER_TIMEOUT_MS * @as(u32, @intCast(abi.WASMOS_SCHED_TICK_HZ)) + 999) / 1000;
/// How often the loop wakes while a job is pending, so a deadline is seen even
/// when no message arrives.
const DEADLINE_POLL_MS: i32 = 250;

/// The most open descriptors holding a snapshot one opener context may have,
/// its renders in flight included. An OPEN past it is refused with the final
/// WASMOS_ERR_SYSFS_SNAPSHOT_LIMIT, which clears as that context's readers
/// close (docs/architecture/33-completion-ports.md, "Bounds").
const SNAPSHOT_LIMIT: u32 = 64;

/// The most bytes one stream READ or WRITE on a channel moves: the data buffer
/// sysfs lends the owner for it (docs/architecture/33-completion-ports.md,
/// "The backend protocol": an owner stream never reborrows the reader's buffer
/// downstream). A stream answers short reads.
const STREAM_STAGE: u32 = 4096;

/// The first id of the requests sysfs originates, far from the event loop's own
/// ids (which start at 1) so a reply can never be taken for another's.
const REQUEST_ID_BASE: i32 = 0x5359_0000;

/// What /sys/version reads: the protocol version, one line.
const VERSION_TEXT = "1\n";

/// The class of the entropy provider urandom is read from, and the most bytes
/// one HRNG_IPC_GET_BYTES_REQ asks for (HRNG_MAX_BYTES_PER_REQ,
/// wasmos_driver_abi.h; docs/architecture/15-drivers-and-services.md).
const HRNG_CLASS = "hrng";
const HRNG_MAX_BYTES_PER_REQ: usize = 4096;
/// WASMOS_SVC_CLASS_MAX: a class name travels zero-padded to this many bytes.
const SVC_CLASS_MAX: usize = 16;
/// Providers one hrng enumeration reads; the first is used.
const HRNG_LOOKUP_ENTRIES: usize = 4;

const BACKEND_CLASS = "fs.backend";
const SYSFS_CLASS = "sysfs";
const SYSFS_SERVICE = "sysfs";
/// fs-manager's service name: the only sender whose opener record is believed.
const FS_VFS_SERVICE = "fs.vfs";
const BACKEND_PSEUDO: i32 = 2;
const NO_DEVICE_ID: i32 = 0;
const DEFAULT_MOUNT = "/sys";
/// fs-manager holds a mount path in FSMGR_MOUNT_PATH_MAX (64) bytes.
const MOUNT_MAX: usize = 63;
/// WASMOS_SVC_NAME_MAX minus its terminator.
const SVC_NAME_MAX: usize = 35;
/// WASMOS_SHUTDOWN_REASON_UNMOUNT (wasmos_driver_abi.h).
const SHUTDOWN_REASON_UNMOUNT: i32 = 2;

/// Open flags, POSIX-valued (src/libc/include/fcntl.h).
const O_WRONLY: i32 = 1;
const O_RDWR: i32 = 2;
const O_APPEND: i32 = 0x0008;
const O_CREAT: i32 = 0x0040;
const O_TRUNC: i32 = 0x0200;
const O_ACCESS_MASK: i32 = O_WRONLY | O_RDWR;
const O_KNOWN_MASK: i32 = O_ACCESS_MASK | O_APPEND | O_CREAT | O_TRUNC | abi.FS_PATH_NOFOLLOW;
const O_WRITING: i32 = O_ACCESS_MASK | O_APPEND | O_CREAT | O_TRUNC;

const SEEK_SET: i32 = 0;
const SEEK_CUR: i32 = 1;
const SEEK_END: i32 = 2;

/// File-type bits of a STAT reply's mode word, POSIX-valued
/// (src/libc/include/sys/stat.h). Only the built-in null is writable, so every
/// other node reports read-only permission bits.
const S_IFCHR: i32 = 0x2000;
const S_IFREG: i32 = 0x8000;
const S_IFDIR: i32 = 0x4000;
const S_IFLNK: i32 = 0xA000;

// --- state -------------------------------------------------------------------

const alloc = std.heap.wasm_allocator;

var g_store: Store = undefined;
var g_store_ready: bool = false;

var g_proc_endpoint: i32 = -1;
/// The process manager's context: the holder of services/, class/ and proc/.
var g_pm_ctx: i32 = -1;
var g_owner_ep: i32 = -1;
var g_next_id: i32 = REQUEST_ID_BASE;
/// Counts the messages handled. An entitlement answer stamped after a
/// registration arrived is fresh enough to refuse it on.
var g_stamp: u64 = 0;

var g_mount: [MOUNT_MAX]u8 = @splat(0);
var g_mount_len: usize = 0;
var g_service_name: [SVC_NAME_MAX]u8 = @splat(0);
var g_service_name_len: usize = 0;
var g_unmounted: bool = false;

var g_backend_register: driver.ClassRegister = .{};
var g_sysfs_register: driver.ClassRegister = .{};
var g_backend_register_id: i32 = 0;
var g_sysfs_register_id: i32 = 0;

/// The entropy provider urandom reads from: the endpoint and context of the
/// first `hrng` provider, or -1 while there is none.
var g_hrng_ep: i32 = -1;
var g_hrng_ctx: i32 = -1;
/// The class request in flight to the process manager (subscribe, then
/// enumerate) and its id. `g_hrng_subscribed` records that the subscription
/// stands, so a retry enumerates rather than subscribing again. One buffer,
/// owned here, carries the class name in and the enumerated providers out:
/// the process manager is the kernel and reads it without a grant.
const HrngQuery = enum { none, subscribe, lookup };
var g_hrng_query: HrngQuery = .none;
var g_hrng_query_id: i32 = 0;
var g_hrng_subscribed: bool = false;
var g_hrng_bid: i32 = -1;

/// Scratch, static rather than stack: a Zig WASM module here runs on an 8 KiB
/// shadow stack.
var g_path: [PATH_MAX]u8 = @splat(0);
var g_stage: [OWNER_BUFFER]u8 = @splat(0);

fn mountPath() []const u8 {
    return g_mount[0..g_mount_len];
}

fn nextId() i32 {
    const id = g_next_id;
    g_next_id = if (g_next_id == std.math.maxInt(i32)) REQUEST_ID_BASE else g_next_id + 1;
    return id;
}

fn ticks() u32 {
    return @bitCast(host.sched_ticks());
}

// --- async service contract --------------------------------------------------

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

/// The FS endpoint: fs-manager's requests arrive here.
fn endpoint() i32 {
    return wasmos_async_service.reply_endpoint;
}

var g_park_future: co.Future = .{};
var g_park_promise: co.Promise = .{};

// --- FS replies --------------------------------------------------------------

/// Where an FS request came from, and how it is answered: a plain IPC message,
/// answered FS_IPC_RESP or FS_IPC_ERROR to its source, or a channel request,
/// completed through its handle reference with the IPC response's words in
/// reply[] (docs/architecture/33-completion-ports.md, "Completion encoding").
/// Neither set answers nobody: a CLOSE sysfs sends an owner on its own. A
/// deferred request keeps it in its job and is answered at the job's end; a
/// completion on a channel that has since dropped is refused by the library
/// and changes nothing.
const To = struct {
    opcode: i32 = 0,
    /// The message of an IPC request: its source and id, and arg2, the
    /// buffer fs-manager lent for its path and its result.
    msg: ?co.IpcMessage = null,
    /// The handle of a channel request.
    ref: ?chan.ReqRef = null,
    /// The context the request came from: the IPC source's owner or the
    /// channel's client.
    context: u32 = 0,

    fn ofMessage(msg: *const co.IpcMessage) To {
        const owner = driver.endpointOwner(msg.source);
        return .{ .opcode = msg.type, .msg = msg.*, .context = if (owner > 0) @intCast(owner) else 0 };
    }

    fn ofRequest(req: *const chan.Req) To {
        return .{ .opcode = @bitCast(req.opcode), .ref = req.ref, .context = req.client_context };
    }

    /// Answer the datum `a0` (>= 0) and `a1`, or the packed reason `a0` (< 0).
    fn reply(self: *const To, a0: i32, a1: i32) void {
        self.answer(a0, .{ a0, a1, 0, 0 }, null);
    }

    fn fail(self: *const To, code: i32) void {
        self.answer(code, .{ code, 0, 0, 0 }, null);
    }

    /// Answer with the four words `w` (`a0` >= 0: success) and, on a channel,
    /// the result bytes `result`, which a failure never carries.
    fn answer(self: *const To, a0: i32, w: [4]i32, result: ?[]const u8) void {
        if (self.msg) |m| {
            const kind: i32 = if (a0 >= 0) op.FS_IPC_RESP else op.FS_IPC_ERROR;
            _ = driver.send(m.source, endpoint(), kind, m.request_id, w[0], w[1], w[2], w[3]);
            return;
        }
        const ref = self.ref orelse return;
        const words: [4]u32 = if (a0 >= 0)
            .{ @bitCast(w[0]), @bitCast(w[1]), @bitCast(w[2]), @bitCast(w[3]) }
        else
            .{ 0, 0, 0, 0 };
        _ = g_svc.complete(ref, if (a0 >= 0) 0 else a0, &words, if (a0 >= 0) result else null);
    }

    /// Answer a path request whose walk met a link: the target and `consumed`
    /// bytes of the path up to and including the link's name. On IPC
    /// FS_IPC_SYMLINK_REDIRECT with the target at offset 0 of the request's
    /// path buffer (fs-manager's, lent READ|WRITE); on a channel
    /// WASMOS_ERR_FS_SYMLINK_REDIRECT with the same words and the target as
    /// its result. fs-manager follows it; a backend never does.
    fn redirect(self: *const To, target: []const u8, consumed: usize) void {
        if (target.len == 0) return self.fail(status.WASMOS_ERR_FS_CORRUPT);
        if (self.msg) |m| {
            if (!driver.bufferWrite(m.arg2, target, 0)) return self.fail(status.WASMOS_ERR_FS_BUFFER);
            _ = driver.send(m.source, endpoint(), op.FS_IPC_SYMLINK_REDIRECT, m.request_id, @intCast(consumed), @intCast(target.len), 0, 0);
            return;
        }
        const ref = self.ref orelse return;
        const words: [4]u32 = .{ @intCast(consumed), @intCast(target.len), 0, 0 };
        _ = g_svc.complete(ref, status.WASMOS_ERR_FS_SYMLINK_REDIRECT, &words, target);
    }

    /// Place `bytes` at offset `at` of a READ's result: the client's buffer
    /// (arg2) on IPC, the request's result target on a channel. 0, or the
    /// packed reason they could not be placed.
    fn putResult(self: *const To, at: u32, bytes: []const u8) i32 {
        if (self.msg) |m| return if (driver.bufferWrite(m.arg2, bytes, at)) 0 else status.WASMOS_ERR_FS_BUFFER;
        const ref = self.ref orelse return 0;
        return g_svc.resultWrite(ref, at, bytes);
    }

    /// Answer a READDIR that succeeded with its listing's words, and on a
    /// channel whose target is INLINE the listing's bytes as the result.
    fn answerListing(self: *const To, listing: *const driver.FsListing) void {
        const words = listing.reply();
        const result: ?[]const u8 = if (listing.sink) |sink| sink[0..@intCast(words[0])] else null;
        self.answer(0, .{ 0, words[0], words[1], words[2] }, result);
    }
};

/// Answer an IPC message that arrived before sysfs could serve it.
fn failMsg(msg: *const co.IpcMessage, code: i32) void {
    To.ofMessage(msg).fail(code);
}

const Path = union(enum) { ok: []const u8, err: i32 };

/// Copy a path out of the buffer fs-manager lent. An empty path is bad-args.
fn takePath(buffer_id: i32, len: i32, out: []u8) Path {
    if (buffer_id <= 0 or len <= 0) return .{ .err = status.WASMOS_ERR_FS_BAD_ARGS };
    const want: usize = @intCast(len);
    if (want >= out.len or want > driver.xferBufferSize()) return .{ .err = status.WASMOS_ERR_FS_PATH_TOO_LONG };
    if (!driver.bufferReadBytes(buffer_id, out[0..want], 0)) return .{ .err = status.WASMOS_ERR_FS_BUFFER };
    return .{ .ok = out[0..want] };
}

// --- node references ---------------------------------------------------------

/// A node an FS request has reached: a registered one (`node` set, valid only
/// until the handler returns) or a child an owner named in a LOOKUP answer.
const Ref = struct {
    kind: Kind,
    owner_ep: i32,
    owner_ctx: i32,
    token: u64,
    builtin: store.Builtin = .none,
    node: ?*Node = null,
    target_len: usize = 0,
};

fn refOf(node: *Node) Ref {
    return .{
        .kind = node.kind,
        .owner_ep = node.endpoint,
        .owner_ctx = node.owner,
        .token = node.token,
        .builtin = node.builtin,
        .node = node,
        .target_len = node.target.len,
    };
}

fn listingKind(kind: Kind) driver.FsListing.Kind {
    return switch (kind) {
        .dir, .listed_dir => .dir,
        .link => .link,
        else => .file,
    };
}

// --- jobs ----------------------------------------------------------------------

/// An FS request in progress: whom it answers, and for a walk that an owner
/// continues, the path and how far it has been walked.
const FsCtx = struct {
    to: To,
    /// Owned copy of the mount-relative path; empty when no walk continues.
    path: []u8 = &.{},
    pos: usize = 0,
    follow_final: bool = true,
    /// An OPEN for writing: admitted by the built-in null and by an owner's
    /// stream alone.
    writing: bool = false,
    /// An OPEN for writing only: its descriptor takes no READ.
    write_only: bool = false,
    /// An OPEN: the context it is for, as fs-manager names it after the path
    /// (0 when it names none or the OPEN did not come from fs-manager), and
    /// its O_* flags. An owner's stream is told both.
    opener: u32 = 0,
    flags: u32 = 0,
    listing: driver.FsListing = .{},
    /// Owned memory a channel READDIR whose target is INLINE lists into
    /// (`listing.sink` points here), carried with the request until it is
    /// answered; empty otherwise.
    sink: []u8 = &.{},

    fn free(self: *FsCtx) void {
        alloc.free(self.path);
        self.path = &.{};
        alloc.free(self.sink);
        self.sink = &.{};
    }
};

const JobOp = enum { render, list, lookup, entropy, stream_open, stream_read, stream_write, stream_close };

fn isStreamOp(job_op: JobOp) bool {
    return switch (job_op) {
        .stream_open, .stream_read, .stream_write, .stream_close => true,
        else => false,
    };
}

/// A request sysfs sent an owner -- or, for `entropy`, the hrng provider --
/// waiting for its answer.
const Job = struct {
    id: i32,
    op: JobOp,
    owner_ep: i32,
    owner_ctx: i32,
    /// The buffer sysfs owns and lent the owner; released when the job ends
    /// unless it becomes a snapshot.
    bid: i32,
    borrow: i32,
    deadline: u32,
    /// Where the owner's answer starts in `bid`: after the request record and,
    /// for a LOOKUP, the name it carries.
    out_offset: u32,
    /// ENTROPY: the bytes asked for, the most the provider may answer. A
    /// stream READ or WRITE: the most bytes the owner may move.
    want: u32 = 0,
    /// A stream job: sysfs's id for the descriptor and the node's token, and for a READ or WRITE
    /// sysfs's reborrow of the reader's buffer to the owner, unborrowed when
    /// the job ends (-1 otherwise).
    stream: u32 = 0,
    token: u64 = 0,
    data_borrow: i32 = -1,
    /// A stream READ or WRITE from a channel: the data buffer sysfs owns and
    /// lent the owner in place of the reader's, released when the job ends
    /// (-1 otherwise).
    stage: i32 = -1,
    /// A stream READ waits for its owner's answer with no deadline
    /// (docs/architecture/40-sysfs.md, "Owner Streams"); every other job has
    /// one.
    timed: bool = true,
    /// A CLOSE sent to the owner: nobody waits for its answer, so it ends
    /// answering nobody.
    silent: bool = false,
    fs: FsCtx,

    /// Give back what the job holds: the reborrow of the reader's buffer, and
    /// the request buffer, whose release revokes the owner's grant on it.
    fn release(self: *Job) void {
        if (self.data_borrow >= 0) driver.bufferUnborrow(self.data_borrow);
        self.data_borrow = -1;
        if (self.stage >= 0) driver.bufferRelease(self.stage);
        self.stage = -1;
        driver.bufferRelease(self.bid);
    }
};

var g_jobs: std.ArrayListUnmanaged(Job) = .empty;

/// Renders for `opener` waiting on an owner: each becomes a snapshot of that
/// context when it is answered, so they count against its snapshot bound.
fn rendersInFlight(opener: u32) u32 {
    var n: u32 = 0;
    for (g_jobs.items) |job| {
        if (job.op == .render and job.fs.opener == opener) n += 1;
    }
    return n;
}

fn updatePollTimeout() void {
    var timed = false;
    for (g_jobs.items) |job| {
        if (job.timed) timed = true;
    }
    loop().poll_timeout_ms = if (timed or lookupsInFlight()) DEADLINE_POLL_MS else 0;
}

/// End job `i` with `code` to its FS requester, releasing everything it held.
/// The failure is logged with the owner's context: a reader that sees only
/// "fs failed" learns from the kernel log which owner did not answer and why.
/// A LOOKUP's NOT_FOUND is the one answer not logged.
fn failJob(i: usize, code: i32) void {
    // A LOOKUP answered NOT_FOUND names a path that does not exist, which a
    // reader browsing a listed directory meets at every typo: an answer, not
    // an owner failure, so it is not logged.
    if (g_jobs.items[i].op != .lookup or code != status.WASMOS_ERR_FS_NOT_FOUND) {
        var line = driver.Line{};
        _ = line.str("[fs-sysfs] ").str(@tagName(g_jobs.items[i].op)).str(" for context ");
        _ = line.dec(@intCast(g_jobs.items[i].owner_ctx)).str(" failed: ").str(status.errorCodeName(code));
        line.end();
    }
    var job = g_jobs.orderedRemove(i);
    job.release();
    if (!job.silent) job.fs.to.fail(code);
    job.fs.free();
    // An OPEN the owner may still accept: tell it the descriptor will never be
    // used, unless the owner is what ended.
    if (job.op == .stream_open and code != goneCode(job.op)) closeStream(job.owner_ep, job.owner_ctx, job.stream, job.token);
    updatePollTimeout();
}

/// Lend a fresh buffer holding `req` (and `name` after it, for a LOOKUP) to the
/// owner in `ref` and send it `msg_type`; the answer completes a job. Fails the
/// FS request at once when the owner cannot be asked.
fn startJob(fs_in: FsCtx, ref: Ref, job_op: JobOp, msg_type: i32, cursor: u32, name: []const u8) void {
    var fs = fs_in;
    const bid = driver.bufferAcquire(OWNER_BUFFER) orelse {
        fs.to.fail(status.WASMOS_ERR_FS_BUFFER);
        return fs.free();
    };
    const out_offset: u32 = OUT_OFFSET + @as(u32, @intCast(name.len));
    const req = store.Request{
        .version = store.REQUEST_VERSION,
        .cursor = cursor,
        .token = ref.token,
        .out_offset = out_offset,
        .out_cap = OWNER_BUFFER - out_offset,
        .name_len = @intCast(name.len),
    };
    const written = driver.bufferWrite(bid, std.mem.asBytes(&req), 0) and driver.bufferWrite(bid, name, OUT_OFFSET);
    const borrow = if (written)
        driver.bufferBorrow(ref.owner_ep, bid, driver.BUFFER_GRANT_READ | driver.BUFFER_GRANT_WRITE)
    else
        null;
    if (borrow == null) {
        driver.bufferRelease(bid);
        // A borrow to an endpoint with no owner is an owner that has gone.
        fs.to.fail(if (written) status.WASMOS_ERR_SYSFS_NODE_GONE else status.WASMOS_ERR_FS_BUFFER);
        return fs.free();
    }
    const id = nextId();
    if (driver.send(ref.owner_ep, g_owner_ep, msg_type, id, bid, 0, @intCast(OWNER_BUFFER), 0) != 0) {
        driver.bufferRelease(bid);
        fs.to.fail(status.WASMOS_ERR_SYSFS_NODE_GONE);
        return fs.free();
    }
    g_jobs.append(alloc, .{
        .id = id,
        .op = job_op,
        .owner_ep = ref.owner_ep,
        .owner_ctx = ref.owner_ctx,
        .bid = bid,
        .borrow = borrow.?,
        .deadline = ticks() +% OWNER_TIMEOUT_TICKS,
        .out_offset = out_offset,
        .fs = fs,
    }) catch {
        driver.bufferRelease(bid);
        fs.to.fail(status.WASMOS_ERR_FS_NO_SPACE);
        return fs.free();
    };
    updatePollTimeout();
}

/// What a job ends with when its peer misses the deadline, and when its peer
/// goes: an owner's in the sysfs domain, the entropy provider's in hrng's.
fn timeoutCode(job_op: JobOp) i32 {
    return if (job_op == .entropy) status.WASMOS_ERR_HRNG_TIMEOUT else status.WASMOS_ERR_SYSFS_OWNER_TIMEOUT;
}

fn goneCode(job_op: JobOp) i32 {
    return if (job_op == .entropy) status.WASMOS_ERR_HRNG_NOT_READY else status.WASMOS_ERR_SYSFS_NODE_GONE;
}

/// Fail every job whose deadline has passed. A late answer then matches no job
/// and is dropped.
fn expireJobs() void {
    const now = ticks();
    var i: usize = 0;
    while (i < g_jobs.items.len) {
        const left: i32 = @bitCast(g_jobs.items[i].deadline -% now);
        if (g_jobs.items[i].timed and left <= 0) {
            failJob(i, timeoutCode(g_jobs.items[i].op));
        } else {
            i += 1;
        }
    }
}

fn onTimeout(user: ?*anyopaque) callconv(.c) void {
    _ = user;
    expireJobs();
    expireLookups();
}

fn findJob(source: i32, request_id: i32) ?usize {
    for (g_jobs.items, 0..) |job, i| {
        if (job.id == request_id and job.owner_ep == source) return i;
    }
    return null;
}

/// An owner's answer to a job: SYSFS_IPC_RESP or SYSFS_IPC_ERROR.
fn handleJobAnswer(msg: *const co.IpcMessage) void {
    const i = findJob(msg.source, msg.request_id) orelse return;
    if (msg.type == op.SYSFS_IPC_ERROR) {
        // An owner's refusal is a packed code; anything else it sends is not
        // one, and reads as the node being gone.
        return failJob(i, if (msg.arg0 < 0) msg.arg0 else status.WASMOS_ERR_SYSFS_NODE_GONE);
    }
    if (isStreamOp(g_jobs.items[i].op)) return finishStream(i, msg.arg1);
    var job = g_jobs.orderedRemove(i);
    updatePollTimeout();
    // The owner is done writing: drop its grant so the text cannot change.
    driver.bufferUnborrow(job.borrow);
    const out_cap = OWNER_BUFFER - job.out_offset;
    if (msg.arg1 < 0 or @as(u32, @intCast(msg.arg1)) > out_cap) {
        driver.bufferRelease(job.bid);
        job.fs.to.fail(status.WASMOS_ERR_SYSFS_BAD_REQUEST);
        return job.fs.free();
    }
    const bytes: u32 = @intCast(msg.arg1);
    switch (job.op) {
        .render => finishRender(&job, bytes),
        .list => finishList(&job, bytes, msg.arg2, msg.arg3),
        .lookup => finishLookup(&job, bytes),
        // Entropy answers are HRNG_IPC_*, matched in handleEntropyAnswer.
        // Stream answers never get here: handleJobAnswer sends them to
        // finishStream first.
        .entropy, .stream_open, .stream_read, .stream_write, .stream_close => {
            driver.bufferRelease(job.bid);
            job.fs.to.fail(status.WASMOS_ERR_HRNG_PROTOCOL);
            job.fs.free();
        },
    }
}

fn finishRender(job: *Job, bytes: u32) void {
    defer job.fs.free();
    const fd = g_store.openFd(.{ .buffer = job.bid, .len = bytes, .offset = 0, .builtin = .none, .opener = job.fs.opener }) catch {
        driver.bufferRelease(job.bid);
        return job.fs.to.fail(status.WASMOS_ERR_FS_NO_FD);
    };
    job.fs.to.reply(fd, 0);
}

fn finishList(job: *Job, bytes: u32, entries: i32, next: i32) void {
    defer job.fs.free();
    defer driver.bufferRelease(job.bid);
    const to = &job.fs.to;
    var listing = job.fs.listing;
    // A next cursor that does not pass the entries just given would make the
    // reader's READDIR loop ask for the same page forever.
    const moves_on = next <= 0 or (entries > 0 and @as(u64, @intCast(next)) >= @as(u64, listing.cursor) + @as(u64, @intCast(entries)));
    if (entries < 0 or !moves_on or !driver.bufferReadBytes(job.bid, g_stage[0..bytes], @intCast(job.out_offset))) {
        return to.fail(status.WASMOS_ERR_SYSFS_BAD_REQUEST);
    }
    // The owner began at the cursor, so nothing before it is offered here.
    listing.index = listing.cursor;
    var reader = store.EntryReader{ .bytes = g_stage[0..bytes], .at = 0, .left = @intCast(entries) };
    var taken: u32 = 0;
    while (reader.next() catch return to.fail(status.WASMOS_ERR_SYSFS_BAD_REQUEST)) |entry| {
        if (!listing.add(entry.name, listingKind(entry.kind))) break;
        taken += 1;
    }
    if (listing.failure() != 0) return to.fail(listing.failure());
    var words = listing.reply();
    // Every entry of the page fit: continue where the owner said to.
    if (taken == @as(u32, @intCast(entries)) and !listing.full) words[2] = if (next > 0) next else 0;
    const result: ?[]const u8 = if (listing.sink) |sink| sink[0..@intCast(words[0])] else null;
    to.answer(0, .{ 0, words[0], words[1], words[2] }, result);
}

fn finishLookup(job: *Job, bytes: u32) void {
    var fs = job.fs;
    defer driver.bufferRelease(job.bid);
    if (!driver.bufferReadBytes(job.bid, g_stage[0..bytes], @intCast(job.out_offset))) {
        fs.to.fail(status.WASMOS_ERR_SYSFS_BAD_REQUEST);
        return fs.free();
    }
    var reader = store.EntryReader{ .bytes = g_stage[0..bytes], .at = 0, .left = 1 };
    const entry = (reader.next() catch null) orelse {
        fs.to.fail(status.WASMOS_ERR_SYSFS_BAD_REQUEST);
        return fs.free();
    };
    const ref = Ref{
        .kind = entry.kind,
        .owner_ep = job.owner_ep,
        .owner_ctx = job.owner_ctx,
        .token = entry.token,
        .target_len = entry.target.len,
    };
    var probe = fs.pos;
    const last = store.nextComponent(fs.path, &probe) == null;
    switch (entry.kind) {
        .link => {
            // As in beginWalk: fs-manager resolves a listing's directory
            // before forwarding it, so a link on the way means one replaced a
            // directory since, and READDIR's buffer has no room for a target.
            if (fs.to.opcode == op.FS_IPC_READDIR_REQ) {
                fs.to.fail(status.WASMOS_ERR_FS_NOT_FOUND);
                return fs.free();
            }
            if (!last or fs.follow_final) {
                fs.to.redirect(entry.target, fs.pos);
                return fs.free();
            }
            return finish(&fs, ref);
        },
        .dir, .listed_dir => {
            if (last) return finish(&fs, ref);
            return lookupNext(fs, ref);
        },
        .leaf, .stream => {
            if (last) return finish(&fs, ref);
            fs.to.fail(status.WASMOS_ERR_FS_NOT_DIR);
            return fs.free();
        },
        _ => {
            fs.to.fail(status.WASMOS_ERR_SYSFS_BAD_REQUEST);
            return fs.free();
        },
    }
}

/// Ask the owner of the LISTED_DIR `ref` for the next component of the path.
fn lookupNext(fs_in: FsCtx, ref: Ref) void {
    var fs = fs_in;
    var at = fs.pos;
    const comp = store.nextComponent(fs.path, &at) orelse return finish(&fs, ref);
    // fs-manager canonicalizes every path it forwards; a dot component in what
    // an owner is asked to resolve names nothing.
    if (std.mem.eql(u8, comp, ".") or std.mem.eql(u8, comp, "..") or comp.len > store.NAME_MAX) {
        fs.to.fail(status.WASMOS_ERR_FS_NOT_FOUND);
        return fs.free();
    }
    fs.pos = at;
    startJob(fs, ref, .lookup, op.SYSFS_LOOKUP_REQ, 0, comp);
}

/// Complete an OPEN, STAT or READDIR at the node it has reached.
fn finish(fs_in: *FsCtx, ref: Ref) void {
    var fs = fs_in.*;
    const to = &fs.to;
    switch (to.opcode) {
        op.FS_IPC_STAT_REQ => {
            defer fs.free();
            return switch (ref.kind) {
                .dir, .listed_dir => to.reply(0, S_IFDIR | 0o555),
                .link => to.reply(@intCast(ref.target_len), S_IFLNK | 0o777),
                // A stream has no size. null and an owner's streams take
                // writes; zero and urandom do not.
                .stream => to.reply(0, S_IFCHR | @as(i32, if (ref.builtin == .dev_null or ref.builtin == .none) 0o666 else 0o444)),
                else => to.reply(0, S_IFREG | 0o444),
            };
        },
        op.FS_IPC_OPEN_REQ => if (fs.writing and ref.builtin != .dev_null and !(ref.kind == .stream and ref.builtin == .none)) {
            // Refused before an owner renders for nothing.
            to.fail(if (ref.kind == .dir or ref.kind == .listed_dir) status.WASMOS_ERR_FS_IS_DIR else status.WASMOS_ERR_FS_READ_ONLY);
            return fs.free();
        } else switch (ref.kind) {
            .dir, .listed_dir => {
                to.fail(status.WASMOS_ERR_FS_IS_DIR);
                return fs.free();
            },
            .link => {
                to.fail(status.WASMOS_ERR_FS_IS_SYMLINK);
                return fs.free();
            },
            .leaf => {
                if (ref.builtin != .none) {
                    defer fs.free();
                    const fd = g_store.openFd(.{ .buffer = -1, .len = VERSION_TEXT.len, .offset = 0, .builtin = ref.builtin }) catch
                        return to.fail(status.WASMOS_ERR_FS_NO_FD);
                    return to.reply(fd, 0);
                }
                if (!g_store.snapshotRoom(fs.opener, rendersInFlight(fs.opener))) {
                    to.fail(status.WASMOS_ERR_SYSFS_SNAPSHOT_LIMIT);
                    return fs.free();
                }
                return startJob(fs, ref, .render, op.SYSFS_RENDER_REQ, 0, &.{});
            },
            .stream => {
                // An owner's stream: the owner accepts or refuses the open.
                if (ref.builtin == .none) return startStreamOpen(fs, ref);
                defer fs.free();
                const fd = g_store.openFd(.{ .buffer = -1, .len = 0, .offset = 0, .builtin = ref.builtin, .writable = fs.writing, .readable = !fs.write_only }) catch
                    return to.fail(status.WASMOS_ERR_FS_NO_FD);
                return to.reply(fd, 0);
            },
            else => {
                to.fail(status.WASMOS_ERR_FS_UNSUPPORTED);
                return fs.free();
            },
        },
        op.FS_IPC_READDIR_REQ => {
            if (ref.node) |node| {
                if (node.kind == .dir) {
                    defer fs.free();
                    for (node.children.items) |c| {
                        if (!fs.listing.add(c.name, listingKind(c.kind))) break;
                    }
                    if (fs.listing.failure() != 0) return to.fail(fs.listing.failure());
                    return to.answerListing(&fs.listing);
                }
            }
            if (ref.kind == .listed_dir or ref.kind == .dir) {
                return startJob(fs, ref, .list, op.SYSFS_LIST_REQ, fs.listing.cursor, &.{});
            }
            to.fail(status.WASMOS_ERR_FS_NOT_DIR);
            return fs.free();
        },
        else => {
            to.fail(status.WASMOS_ERR_FS_UNSUPPORTED);
            return fs.free();
        },
    }
}

/// Walk `path` for an OPEN, STAT or READDIR and carry on from where it ends.
fn beginWalk(fs_in: FsCtx, path: []const u8, creating: bool) void {
    var fs = fs_in;
    switch (g_store.walk(path, fs.follow_final)) {
        .node => |n| finish(&fs, refOf(n)),
        .link => |l| {
            // fs-manager resolves a listing's directory before forwarding it,
            // so a link on the way means one replaced a directory since.
            if (fs.to.opcode == op.FS_IPC_READDIR_REQ) return fs.to.fail(status.WASMOS_ERR_FS_NOT_FOUND);
            fs.to.redirect(l.node.target, l.consumed);
        },
        .listed => |l| {
            // Nothing an owner lists takes a write: refuse before asking it.
            if (fs.writing) return fs.to.fail(status.WASMOS_ERR_FS_READ_ONLY);
            fs.path = alloc.dupe(u8, path) catch return fs.to.fail(status.WASMOS_ERR_FS_NO_SPACE);
            fs.pos = l.consumed;
            lookupNext(fs, refOf(l.node));
        },
        // Nothing can be created here.
        .missing => fs.to.fail(if (creating) status.WASMOS_ERR_FS_READ_ONLY else status.WASMOS_ERR_FS_NOT_FOUND),
        .not_dir => fs.to.fail(status.WASMOS_ERR_FS_NOT_DIR),
    }
}

// --- owner streams ---------------------------------------------------------------

/// sysfs's next id for a descriptor of an owner's stream. Counted, not the fd
/// number, so an answer for a closed descriptor never names a later one.
var g_next_stream: u32 = 1;

/// The data buffer of one stream READ or WRITE, lent to the owner for that
/// request alone with `rights` (WRITE for a READ, READ for a WRITE): an IPC
/// request's reader buffer, by reborrowing fs-manager's grant on it, or a
/// channel request's stage, a buffer sysfs owns
/// (docs/architecture/33-completion-ports.md, "The backend protocol").
const StreamData = union(enum) {
    none,
    reborrow: struct { grant: i32, rights: i32 },
    stage: struct { buffer: i32, rights: i32 },
};

/// The request for one stream job, in a fresh buffer sysfs owns and lends the
/// owner READ, sent from the owner endpoint
/// (docs/architecture/40-sysfs.md, "Owner Streams"); a READ or WRITE lends
/// `data` with it, which the job holds from here on whatever happens. Fails
/// the FS request in `fs` (unless `silent`) when the owner cannot be asked.
fn startStreamJob(fs_in: FsCtx, job_op: JobOp, owner_ep: i32, owner_ctx: i32, req_in: store.StreamRequest, data: StreamData, silent: bool) void {
    var fs = fs_in;
    var req = req_in;
    req.version = store.STREAM_REQUEST_VERSION;
    const size: u32 = @sizeOf(store.StreamRequest);
    var data_borrow: i32 = -1;
    var stage: i32 = -1;
    switch (data) {
        .none => {},
        .reborrow => |r| {
            data_borrow = driver.bufferReborrow(owner_ep, r.grant, r.rights) orelse {
                if (!silent) fs.to.fail(status.WASMOS_ERR_FS_REBORROW);
                return fs.free();
            };
            req.data_borrow = data_borrow;
        },
        .stage => |st| {
            stage = st.buffer;
            // An endpoint that takes no grant is an owner that has gone.
            req.data_borrow = driver.bufferBorrow(owner_ep, st.buffer, st.rights) orelse {
                driver.bufferRelease(stage);
                if (!silent) fs.to.fail(status.WASMOS_ERR_SYSFS_NODE_GONE);
                return fs.free();
            };
            req.data_buffer = st.buffer;
        },
    }
    const bid = driver.bufferAcquire(size) orelse {
        if (data_borrow >= 0) driver.bufferUnborrow(data_borrow);
        if (stage >= 0) driver.bufferRelease(stage);
        if (!silent) fs.to.fail(status.WASMOS_ERR_FS_BUFFER);
        return fs.free();
    };
    var job = Job{
        .id = nextId(),
        .op = job_op,
        .owner_ep = owner_ep,
        .owner_ctx = owner_ctx,
        .bid = bid,
        .borrow = -1,
        .deadline = ticks() +% OWNER_TIMEOUT_TICKS,
        .out_offset = 0,
        .want = req.len,
        .stream = req.stream,
        .token = req.token,
        .data_borrow = data_borrow,
        .stage = stage,
        .timed = job_op != .stream_read,
        .silent = silent,
        .fs = fs,
    };
    const borrow = if (driver.bufferWrite(bid, std.mem.asBytes(&req), 0))
        driver.bufferBorrow(owner_ep, bid, driver.BUFFER_GRANT_READ)
    else
        null;
    if (borrow == null or driver.send(owner_ep, g_owner_ep, streamOpcode(job_op), job.id, bid, 0, @intCast(size), 0) != 0) {
        job.release();
        // An endpoint that takes no grant or no message is an owner that has
        // gone.
        if (!silent) job.fs.to.fail(status.WASMOS_ERR_SYSFS_NODE_GONE);
        return job.fs.free();
    }
    job.borrow = borrow.?;
    g_jobs.append(alloc, job) catch {
        job.release();
        if (!silent) job.fs.to.fail(status.WASMOS_ERR_FS_NO_SPACE);
        job.fs.free();
        // The owner has the OPEN and may accept it; nothing here would match
        // its answer.
        if (job_op == .stream_open) closeStream(owner_ep, owner_ctx, req.stream, req.token);
        return;
    };
    updatePollTimeout();
}

/// Tell an owner that descriptor `stream` of its stream `token` is closed,
/// answering nobody.
fn closeStream(owner_ep: i32, owner_ctx: i32, stream: u32, token: u64) void {
    startStreamJob(.{ .to = .{} }, .stream_close, owner_ep, owner_ctx, .{
        .version = 0,
        .stream = stream,
        .token = token,
    }, .none, true);
}

fn streamOpcode(job_op: JobOp) i32 {
    return switch (job_op) {
        .stream_open => op.SYSFS_STREAM_OPEN_REQ,
        .stream_read => op.SYSFS_STREAM_READ_REQ,
        .stream_write => op.SYSFS_STREAM_WRITE_REQ,
        else => op.SYSFS_STREAM_CLOSE_REQ,
    };
}

/// OPEN of an owner's stream: the owner accepts or refuses it, and only then
/// does the descriptor exist.
fn startStreamOpen(fs: FsCtx, ref: Ref) void {
    const stream = g_next_stream;
    g_next_stream +%= 1;
    if (g_next_stream == 0) g_next_stream = 1;
    startStreamJob(fs, .stream_open, ref.owner_ep, ref.owner_ctx, .{
        .version = 0,
        .stream = stream,
        .token = ref.token,
        .opener_context = fs.opener,
        .flags = fs.flags,
    }, .none, false);
}

/// Where a stream READ's bytes go or a stream WRITE's come from, as its
/// request names them.
const Data = union(enum) {
    /// IPC: the reader's buffer (arg2) and fs-manager's grant on it to sysfs
    /// (arg3). The bytes move between the owner and that buffer; sysfs only
    /// reborrows.
    grant: struct { buffer: i32, borrow: i32 },
    /// A channel READ: the request's result target, written from the stage.
    target,
    /// A channel WRITE: the bytes after the record, valid for the on_request
    /// call.
    bytes: []const u8,
    /// A channel WRITE: a buffer the channel's client lent sysfs READ, from
    /// `offset`.
    lent: struct { buffer: i32, offset: u32 },
};

/// READ or WRITE of `count` bytes on a descriptor of an owner's stream. A
/// channel request moves at most STREAM_STAGE bytes through a stage sysfs
/// owns: a WRITE's bytes are copied into it before the owner is asked, a
/// READ's are written from it into the request's target when the owner
/// answers.
fn startStreamIo(to: To, fd: *store.Fd, job_op: JobOp, count: u32, data: Data) void {
    if (fd.orphaned) return to.fail(status.WASMOS_ERR_SYSFS_NODE_GONE);
    // A stream holds one READ at a time: a second, which libc never sends
    // (it waits for each READ's answer), is refused, final. A WRITE passes a
    // READ that waits (docs/architecture/33-completion-ports.md, "Order on
    // one descriptor").
    if (job_op == .stream_read) {
        for (g_jobs.items) |job| {
            if (job.op == .stream_read and job.stream == fd.stream) return to.fail(status.WASMOS_ERR_FS_BUSY);
        }
    }
    var want: u32 = count;
    const room: u32 = @intCast(driver.xferBufferSize());
    if (want > room) want = room;
    const rights: i32 = if (job_op == .stream_read) driver.BUFFER_GRANT_WRITE else driver.BUFFER_GRANT_READ;
    const req = store.StreamRequest{ .version = 0, .stream = fd.stream, .token = fd.token, .len = 0 };
    if (data == .grant) {
        if (want == 0) return to.reply(0, 0);
        var r = req;
        r.data_buffer = data.grant.buffer;
        r.len = want;
        return startStreamJob(.{ .to = to }, job_op, fd.endpoint, fd.owner, r, .{ .reborrow = .{ .grant = data.grant.borrow, .rights = rights } }, false);
    }
    if (want > STREAM_STAGE) want = STREAM_STAGE;
    if (want == 0) return to.reply(0, 0);
    const stage = driver.bufferAcquire(STREAM_STAGE) orelse return to.fail(status.WASMOS_ERR_FS_BUFFER);
    const filled: i32 = switch (data) {
        .grant, .target => 0,
        .bytes => |b| if (b.len < want)
            status.WASMOS_ERR_FS_BAD_ARGS
        else if (driver.bufferWrite(stage, b[0..want], 0)) 0 else status.WASMOS_ERR_FS_BUFFER,
        .lent => |l| if (!driver.bufferLentByContext(l.buffer, @bitCast(to.context), driver.BUFFER_GRANT_READ))
            status.WASMOS_ERR_FS_NOT_LENT
        else if (@as(u64, l.offset) + want > std.math.maxInt(i32))
            status.WASMOS_ERR_FS_BAD_ARGS
        else if (driver.bufferReadBytes(l.buffer, g_stage[0..want], @intCast(l.offset)) and driver.bufferWrite(stage, g_stage[0..want], 0))
            0
        else
            status.WASMOS_ERR_FS_BUFFER,
    };
    if (filled != 0) {
        driver.bufferRelease(stage);
        return to.fail(filled);
    }
    var r = req;
    r.len = want;
    startStreamJob(.{ .to = to }, job_op, fd.endpoint, fd.owner, r, .{ .stage = .{ .buffer = stage, .rights = rights } }, false);
}

/// A descriptor of an owner's stream has closed: fail the READ waiting on it
/// (`answer` false when its reader, fs-manager, is gone too) and tell an owner
/// that is still there.
fn endStream(fd: store.Fd, answer: bool) void {
    var i: usize = 0;
    while (i < g_jobs.items.len) {
        const job = &g_jobs.items[i];
        if (job.stream == fd.stream and isStreamOp(job.op) and job.op != .stream_close) {
            var gone = g_jobs.orderedRemove(i);
            gone.release();
            if (answer) gone.fs.to.fail(status.WASMOS_ERR_FS_BAD_FD);
            gone.fs.free();
        } else {
            i += 1;
        }
    }
    updatePollTimeout();
    if (!fd.orphaned) closeStream(fd.endpoint, fd.owner, fd.stream, fd.token);
}

/// An owner's SYSFS_IPC_RESP to stream job `i`: arg1 = bytes for a READ or
/// WRITE.
fn finishStream(i: usize, bytes: i32) void {
    var job = g_jobs.orderedRemove(i);
    updatePollTimeout();
    defer job.fs.free();
    defer job.release();
    if (job.silent) return;
    const to = &job.fs.to;
    switch (job.op) {
        .stream_open => {
            const fd = g_store.openFd(.{
                .buffer = -1,
                .len = 0,
                .offset = 0,
                .builtin = .none,
                .writable = job.fs.writing,
                .readable = !job.fs.write_only,
                .owner = job.owner_ctx,
                .endpoint = job.owner_ep,
                .token = job.token,
                .stream = job.stream,
            }) catch {
                to.fail(status.WASMOS_ERR_FS_NO_FD);
                // The owner accepted a descriptor that will never be used.
                return closeStream(job.owner_ep, job.owner_ctx, job.stream, job.token);
            };
            to.reply(fd, 0);
        },
        .stream_read, .stream_write => {
            if (bytes < 0 or @as(u32, @intCast(bytes)) > job.want) return to.fail(status.WASMOS_ERR_SYSFS_BAD_REQUEST);
            // A staged READ: the owner wrote at offset 0 of the stage, and
            // the bytes go on into the request's target.
            if (job.op == .stream_read and job.stage >= 0 and bytes > 0) {
                const n: usize = @intCast(bytes);
                if (!driver.bufferReadBytes(job.stage, g_stage[0..n], 0)) return to.fail(status.WASMOS_ERR_FS_BUFFER);
                const placed = to.putResult(0, g_stage[0..n]);
                if (placed != 0) return to.fail(placed);
            }
            to.reply(bytes, 0);
        },
        else => {},
    }
}

// --- the entropy provider ------------------------------------------------------

/// A READ of urandom: ask the hrng provider for up to `want_in` bytes in a
/// buffer sysfs owns and lends WRITE -- sysfs is the client of this exchange
/// (docs/architecture/12-dma-transfers.md) -- and answer the READ when the
/// provider does. Without a provider the READ fails with HRNG_NOT_READY; a
/// stream never reads as end of file.
fn startEntropy(to: To, want_in: usize) void {
    var want = want_in;
    if (want > HRNG_MAX_BYTES_PER_REQ) want = HRNG_MAX_BYTES_PER_REQ;
    if (want == 0) return to.reply(0, 0);
    if (g_hrng_ep < 0) {
        // Ask again: an earlier request may have failed, or a provider may
        // have registered before the subscription stood. Driven by readers,
        // so nothing polls while nobody reads.
        hrngQuery(if (g_hrng_subscribed) .lookup else .subscribe);
        return to.fail(status.WASMOS_ERR_HRNG_NOT_READY);
    }
    const bid = driver.bufferAcquire(want) orelse return to.fail(status.WASMOS_ERR_FS_BUFFER);
    const borrow = driver.bufferBorrow(g_hrng_ep, bid, driver.BUFFER_GRANT_WRITE) orelse {
        driver.bufferRelease(bid);
        return to.fail(status.WASMOS_ERR_HRNG_NOT_READY);
    };
    const id = nextId();
    if (driver.send(g_hrng_ep, g_owner_ep, op.HRNG_IPC_GET_BYTES_REQ, id, bid, @intCast(want), 0, 0) != 0) {
        driver.bufferRelease(bid);
        return to.fail(status.WASMOS_ERR_HRNG_NOT_READY);
    }
    g_jobs.append(alloc, .{
        .id = id,
        .op = .entropy,
        .owner_ep = g_hrng_ep,
        .owner_ctx = g_hrng_ctx,
        .bid = bid,
        .borrow = borrow,
        .deadline = ticks() +% OWNER_TIMEOUT_TICKS,
        .out_offset = 0,
        .want = @intCast(want),
        .fs = .{ .to = to },
    }) catch {
        driver.bufferRelease(bid);
        return to.fail(status.WASMOS_ERR_FS_NO_SPACE);
    };
    updatePollTimeout();
}

/// The provider's answer to an ENTROPY job: HRNG_IPC_RESP with the bytes
/// written in arg0, or HRNG_IPC_ERROR with a packed hrng code.
fn handleEntropyAnswer(msg: *const co.IpcMessage) void {
    const i = findJob(msg.source, msg.request_id) orelse return;
    if (g_jobs.items[i].op != .entropy) return failJob(i, status.WASMOS_ERR_SYSFS_BAD_REQUEST);
    if (msg.type == op.HRNG_IPC_ERROR) {
        return failJob(i, if (msg.arg0 < 0) msg.arg0 else status.WASMOS_ERR_HRNG_PROTOCOL);
    }
    var job = g_jobs.orderedRemove(i);
    updatePollTimeout();
    defer job.fs.free();
    defer driver.bufferRelease(job.bid);
    driver.bufferUnborrow(job.borrow);
    const reader = &job.fs.to;
    // No bytes would read as end of file, which a stream never is.
    if (msg.arg0 == 0) return reader.fail(status.WASMOS_ERR_HRNG_NOT_READY);
    if (msg.arg0 < 0 or @as(u32, @intCast(msg.arg0)) > job.want) return reader.fail(status.WASMOS_ERR_HRNG_PROTOCOL);
    const n: usize = @intCast(msg.arg0);
    if (!driver.bufferReadBytes(job.bid, g_stage[0..n], 0)) return reader.fail(status.WASMOS_ERR_FS_BUFFER);
    const placed = reader.putResult(0, g_stage[0..n]);
    if (placed != 0) return reader.fail(placed);
    reader.reply(@intCast(n), 0);
}

/// Send the process manager the next class request for `hrng`: the
/// subscription first, then the enumeration, so a provider that registers in
/// between is reported by an event rather than missed. One request at a time.
fn hrngQuery(kind: HrngQuery) void {
    if (kind == .none or g_hrng_query != .none) return;
    if (g_hrng_bid < 0) {
        g_hrng_bid = driver.bufferAcquire(SVC_CLASS_MAX + HRNG_LOOKUP_ENTRIES * @sizeOf(driver.ClassEntry)) orelse {
            driver.log("[fs-sysfs] no buffer for the hrng lookup; urandom has no provider yet");
            return;
        };
    }
    var name: [SVC_CLASS_MAX]u8 = @splat(0);
    @memcpy(name[0..HRNG_CLASS.len], HRNG_CLASS);
    if (!driver.bufferWrite(g_hrng_bid, &name, 0)) return;
    const id = nextId();
    const rc = if (kind == .subscribe)
        driver.send(g_proc_endpoint, g_owner_ep, op.SVC_IPC_SUBSCRIBE_CLASS_REQ, id, g_owner_ep, g_hrng_bid, 0, 0)
    else
        driver.send(g_proc_endpoint, g_owner_ep, op.SVC_IPC_LOOKUP_CLASS_REQ, id, g_hrng_bid, @intCast(HRNG_LOOKUP_ENTRIES), 0, 0);
    if (rc != 0) {
        driver.log("[fs-sysfs] hrng class request could not be sent; urandom has no provider yet");
        return;
    }
    g_hrng_query = kind;
    g_hrng_query_id = id;
}

fn adoptHrng(ep: i32) void {
    g_hrng_ep = ep;
    g_hrng_ctx = driver.endpointOwner(ep);
}

/// The process manager's answer to the class request in flight; false when
/// `msg` answers something else.
fn handleHrngAnswer(msg: *const co.IpcMessage) bool {
    if (g_hrng_query == .none or msg.request_id != g_hrng_query_id) return false;
    const was = g_hrng_query;
    g_hrng_query = .none;
    g_hrng_query_id = 0;
    if (was == .subscribe) {
        if (msg.type != op.SVC_IPC_SUBSCRIBE_CLASS_RESP) {
            var line = driver.Line{};
            _ = line.str("[fs-sysfs] hrng subscription refused: ").str(status.errorCodeName(msg.arg0));
            line.end();
            return true;
        }
        g_hrng_subscribed = true;
        hrngQuery(.lookup);
        return true;
    }
    if (msg.type != op.SVC_IPC_LOOKUP_CLASS_RESP or msg.arg0 < 1 or g_hrng_ep >= 0) return true;
    var entries: [HRNG_LOOKUP_ENTRIES]driver.ClassEntry = undefined;
    if (driver.bufferRead(g_hrng_bid, &entries, 0)) adoptHrng(@bitCast(entries[0].endpoint));
    return true;
}

/// An existence event of the one class sysfs subscribes to, hrng: adopt a
/// provider when there is none, and when the one in use goes, fail what waits
/// on it and enumerate again for another.
fn handleClassEvent(msg: *const co.IpcMessage) void {
    if (msg.arg0 == abi.SVC_CLASS_EVENT_ADD) {
        if (g_hrng_ep < 0) adoptHrng(msg.arg2);
        return;
    }
    if (msg.arg0 != abi.SVC_CLASS_EVENT_REMOVE or msg.arg2 != g_hrng_ep) return;
    dropHrng();
}

/// Forget the provider in use -- its REMOVE arrived, or its context ended --
/// fail what waits on it and enumerate again for another. Either signal
/// suffices: the process manager does not guarantee delivery of an event, and
/// an endpoint number kept after its owner ended could name another process.
fn dropHrng() void {
    g_hrng_ep = -1;
    g_hrng_ctx = -1;
    var i: usize = 0;
    while (i < g_jobs.items.len) {
        if (g_jobs.items[i].op == .entropy) {
            failJob(i, status.WASMOS_ERR_HRNG_NOT_READY);
        } else {
            i += 1;
        }
    }
    hrngQuery(if (g_hrng_subscribed) .lookup else .subscribe);
}

// --- FS operations -------------------------------------------------------------

/// Answer a BACKEND_INFO, IPC or channel, once the trust rule has judged it
/// (driver.trust): `kind` PSEUDO and `fs_type` SYSFS, the mount path as the
/// name and no device id. On IPC the name goes into the buffer fs-manager
/// supplied (arg0), a grant this writes into and does not own; on a channel
/// it is the result (docs/architecture/33-completion-ports.md, "The backend
/// protocol"). `from_holder` changes nothing in the answer: the trust rule
/// keeps the mount owner it implies.
fn answerInfo(user: ?*anyopaque, info: *const driver.trust.Info, from_holder: c_int) callconv(.c) void {
    _ = user;
    _ = from_holder;
    if (info.kind == driver.trust.INFO_IPC) {
        const msg = &info.msg;
        var name_len: i32 = 0;
        if (msg.arg0 > 0 and g_mount_len > 0 and driver.bufferWrite(msg.arg0, mountPath(), 0)) {
            name_len = @intCast(g_mount_len);
        }
        _ = driver.send(msg.source, endpoint(), op.FSMGR_IPC_BACKEND_INFO_RESP, msg.request_id, BACKEND_PSEUDO, abi.FS_TYPE_SYSFS, name_len, NO_DEVICE_ID);
        return;
    }
    const words: [4]u32 = .{ @intCast(BACKEND_PSEUDO), @intCast(abi.FS_TYPE_SYSFS), @intCast(g_mount_len), @intCast(NO_DEVICE_ID) };
    _ = g_svc.complete(.{ .index = info.ref.index, .generation = info.ref.generation }, 0, &words, mountPath());
}

/// OPEN of `path` with `flags` for the context `opener` (openerOf). A writing
/// open is admitted by the built-in null and an owner's stream and refused as
/// read-only everywhere else, a creating one of a missing name included
/// (docs/architecture/40-sysfs.md, "Writes").
fn handleOpen(to: To, path: []const u8, flags: i32, opener: u32) void {
    if ((flags & ~O_KNOWN_MASK) != 0 or (flags & O_ACCESS_MASK) == O_ACCESS_MASK) {
        return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    }
    const writing = (flags & O_WRITING) != 0;
    beginWalk(.{
        .to = to,
        .follow_final = (flags & abi.FS_PATH_NOFOLLOW) == 0,
        .writing = writing,
        .write_only = (flags & O_ACCESS_MASK) == O_WRONLY,
        .opener = opener,
        // FS_PATH_NOFOLLOW is a walk flag between fs-manager and its
        // backends, not an open flag an owner is told.
        .flags = @bitCast(flags & ~@as(i32, abi.FS_PATH_NOFOLLOW)),
    }, path, writing);
}

/// The context an OPEN is for: `claimed`, the opener fs-manager named
/// (wasmos_fs_open_desc_t after an IPC OPEN's path, the path record's
/// opener_context on a channel), believed only from the context of the
/// `fs.vfs` holder (driver.trust): any process that finds this endpoint can
/// send an OPEN, and an opener it names would let it read another process's
/// terminal through tty. From anyone else, and until the holder is resolved,
/// the opener is 0.
fn openerOf(context: u32, claimed: u32) u32 {
    const t = g_trust orelse return 0;
    return driver.trust.openerOf(t, context, claimed);
}

/// The opener an IPC OPEN's buffer names after its path, 0 when it holds
/// none of this version.
fn claimedOpener(msg: *const co.IpcMessage) u32 {
    var desc: store.OpenDesc = undefined;
    const at = store.openDescOffset(@intCast(msg.arg0));
    if (!driver.bufferReadBytes(msg.arg2, std.mem.asBytes(&desc), @intCast(at))) return 0;
    return if (desc.version == store.OPEN_DESC_VERSION) desc.opener_context else 0;
}

/// STAT of `path`, `flags` FS_PATH_NOFOLLOW or 0. A LEAF reports size 0: its
/// value exists only once it is rendered, and readers read to end of file.
fn handleStat(to: To, path: []const u8, flags: i32) void {
    beginWalk(.{ .to = to, .follow_final = (flags & abi.FS_PATH_NOFOLLOW) == 0 }, path, false);
}

/// READDIR of `path` into `fs.listing`: a registered directory lists its
/// children in registration order; a LISTED_DIR is listed by its owner one
/// page per request.
fn handleReaddir(fs: FsCtx, path: []const u8) void {
    var ctx = fs;
    if (path.len == 0) {
        ctx.to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
        return ctx.free();
    }
    beginWalk(ctx, path, false);
}

fn fdLookup(fd: i32) ?*store.Fd {
    return g_store.getFd(fd);
}

/// READ of at most `count` bytes into the request's result (To.putResult; a
/// stream's go through startStreamIo with `data`). A stream is served as it
/// comes: null is at end of file, zero fills the read, and urandom asks the
/// entropy provider for the bytes.
fn handleRead(to: To, fd_id: i32, count: i64, data: Data) void {
    const fd = fdLookup(fd_id) orelse return to.fail(status.WASMOS_ERR_FS_BAD_FD);
    if (count < 0) return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    // An access-mode violation on the descriptor: it was opened write-only.
    if (!fd.readable) return to.fail(status.WASMOS_ERR_FS_ACCESS);
    const clamped: u32 = if (count > std.math.maxInt(i32)) std.math.maxInt(i32) else @intCast(count);
    if (fd.owner >= 0) return startStreamIo(to, fd, .stream_read, clamped, data);
    var want: usize = clamped;
    const room = driver.xferBufferSize();
    if (want > room) want = room;
    if (want > g_stage.len) want = g_stage.len;
    switch (fd.builtin) {
        .dev_null => return to.reply(0, 0),
        .dev_zero => {
            @memset(g_stage[0..want], 0);
            if (want > 0) {
                const placed = to.putResult(0, g_stage[0..want]);
                if (placed != 0) return to.fail(placed);
            }
            return to.reply(@intCast(want), 0);
        },
        .dev_urandom => return startEntropy(to, want),
        .none, .version => {},
    }
    const left: usize = fd.len - fd.offset;
    if (want > left) want = left;
    if (want > 0) {
        const bytes = g_stage[0..want];
        if (fd.buffer >= 0) {
            if (!driver.bufferReadBytes(fd.buffer, bytes, @intCast(OUT_OFFSET + fd.offset))) {
                return to.fail(status.WASMOS_ERR_FS_BUFFER);
            }
        } else {
            @memcpy(bytes, VERSION_TEXT[fd.offset..][0..want]);
        }
        const placed = to.putResult(0, bytes);
        if (placed != 0) return to.fail(placed);
    }
    fd.offset += @intCast(want);
    to.reply(@intCast(want), 0);
}

/// WRITE of `count` bytes from `data`. A descriptor opened for writing takes
/// one: null discards the bytes unread, so a write of what one transfer
/// carries is answered whole, and an owner's stream is written by its owner.
/// Any other node is read-only (docs/architecture/40-sysfs.md, "Writes"); a
/// descriptor of either opened for reading is an access-mode violation, as
/// tmpfs reports one.
fn handleWrite(to: To, fd_id: i32, count: i64, data: Data) void {
    const fd = fdLookup(fd_id) orelse return to.fail(status.WASMOS_ERR_FS_BAD_FD);
    if (count < 0) return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
    if (!fd.writable) {
        return to.fail(if (fd.builtin == .dev_null or fd.owner >= 0) status.WASMOS_ERR_FS_ACCESS else status.WASMOS_ERR_FS_READ_ONLY);
    }
    const clamped: u32 = if (count > std.math.maxInt(i32)) std.math.maxInt(i32) else @intCast(count);
    if (fd.owner >= 0) return startStreamIo(to, fd, .stream_write, clamped, data);
    var want: usize = clamped;
    const room = driver.xferBufferSize();
    if (want > room) want = room;
    to.reply(@intCast(want), 0);
}

/// SEEK by `delta` from `whence`; an offset outside [0, size] is refused. A
/// stream has no position: every seek succeeds and moves nothing.
fn handleSeek(to: To, fd_id: i32, delta: i32, whence: i32) void {
    const fd = fdLookup(fd_id) orelse return to.fail(status.WASMOS_ERR_FS_BAD_FD);
    switch (whence) {
        SEEK_SET, SEEK_CUR, SEEK_END => {},
        else => return to.fail(status.WASMOS_ERR_FS_BAD_ARGS),
    }
    switch (fd.builtin) {
        .dev_null, .dev_zero, .dev_urandom => return to.reply(0, 0),
        .none, .version => {},
    }
    if (fd.owner >= 0) return to.reply(0, 0);
    const size: i64 = fd.len;
    const base: i64 = switch (whence) {
        SEEK_SET => 0,
        SEEK_CUR => @intCast(fd.offset),
        SEEK_END => size,
        else => return to.fail(status.WASMOS_ERR_FS_BAD_ARGS),
    };
    const target = base + @as(i64, delta);
    if (target < 0 or target > size) return to.fail(status.WASMOS_ERR_FS_RANGE);
    fd.offset = @intCast(target);
    to.reply(@intCast(target), 0);
}

/// CLOSE. Releasing a snapshot's buffer is what frees it, and gives its
/// opener's place back. A descriptor of an owner's stream ends at once: a
/// READ still waiting on it fails, and the owner is told without being waited
/// for.
fn handleClose(to: To, fd_id: i32) void {
    const fd = g_store.closeFd(fd_id) orelse return to.fail(status.WASMOS_ERR_FS_BAD_FD);
    if (fd.buffer >= 0) driver.bufferRelease(fd.buffer);
    if (fd.owner >= 0) endStream(fd, true);
    to.reply(0, 0);
}

/// Serve one FS_IPC_* request that came by IPC: its arguments from the
/// message's words and the buffer fs-manager lent (arg2).
fn serveMessage(msg: *const co.IpcMessage) void {
    const to = To.ofMessage(msg);
    switch (msg.type) {
        op.FS_IPC_READY_REQ => to.reply(0, 0),
        op.FS_IPC_OPEN_REQ, op.FS_IPC_STAT_REQ => {
            const path = switch (takePath(msg.arg2, msg.arg0, &g_path)) {
                .err => |code| return to.fail(code),
                .ok => |p| p,
            };
            if (msg.type == op.FS_IPC_STAT_REQ) return handleStat(to, path, msg.arg1);
            handleOpen(to, path, msg.arg1, openerOf(to.context, claimedOpener(msg)));
        },
        op.FS_IPC_READDIR_REQ => {
            var listing: driver.FsListing = .{};
            const path = switch (listing.begin(msg.arg2, msg.arg0, driver.endpointOwner(msg.source), &g_path)) {
                .err => |code| return to.fail(code),
                .ok => |p| p,
            };
            handleReaddir(.{ .to = to, .listing = listing }, path);
        },
        op.FS_IPC_READ_REQ => handleRead(to, msg.arg0, msg.arg1, .{ .grant = .{ .buffer = msg.arg2, .borrow = msg.arg3 } }),
        op.FS_IPC_WRITE_REQ => handleWrite(to, msg.arg0, msg.arg1, .{ .grant = .{ .buffer = msg.arg2, .borrow = msg.arg3 } }),
        op.FS_IPC_SEEK_REQ => handleSeek(to, msg.arg0, msg.arg1, msg.arg2),
        op.FS_IPC_CLOSE_REQ => handleClose(to, msg.arg0),
        // Nothing in sysfs is created, removed or renamed by a reader.
        op.FS_IPC_MKDIR_REQ,
        op.FS_IPC_UNLINK_REQ,
        op.FS_IPC_RMDIR_REQ,
        op.FS_IPC_RENAME_REQ,
        op.FS_IPC_SYMLINK_REQ,
        => to.fail(status.WASMOS_ERR_FS_READ_ONLY),
        else => to.fail(status.WASMOS_ERR_FS_UNSUPPORTED),
    }
}

/// The channel payload's leading record of type `T` (driver.FsPathReq,
/// FsFdReq, FsWriteReq, FsReaddirReq: wasmos_driver_abi.h,
/// "Completion-channel fs requests"), null for a payload too short.
fn record(req: *const chan.Req, comptime T: type) ?T {
    const b = req.bytes();
    if (b.len < @sizeOf(T)) return null;
    return std.mem.bytesToValue(T, b[0..@sizeOf(T)]);
}

/// The `len` bytes of a channel payload after its `head`-byte record, copied
/// into g_path. An empty path is bad-args.
fn chanPath(req: *const chan.Req, head: usize, len: usize) Path {
    const b = req.bytes();
    if (len == 0 or len > b.len - head) return .{ .err = status.WASMOS_ERR_FS_BAD_ARGS };
    if (len >= g_path.len) return .{ .err = status.WASMOS_ERR_FS_PATH_TOO_LONG };
    @memcpy(g_path[0..len], b[head..][0..len]);
    return .{ .ok = g_path[0..len] };
}

/// Serve one FS_IPC_* request that came on a channel: its arguments from the
/// payload's record (docs/architecture/33-completion-ports.md, "Request
/// payloads"), its result into the request's target.
fn serveRequest(req: *const chan.Req) void {
    const to = To.ofRequest(req);
    switch (to.opcode) {
        op.FS_IPC_READY_REQ => to.reply(0, 0),
        op.FS_IPC_OPEN_REQ, op.FS_IPC_STAT_REQ => {
            const rec = record(req, driver.FsPathReq) orelse return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
            const path = switch (chanPath(req, @sizeOf(driver.FsPathReq), rec.path_len)) {
                .err => |code| return to.fail(code),
                .ok => |p| p,
            };
            if (to.opcode == op.FS_IPC_STAT_REQ) return handleStat(to, path, @bitCast(rec.flags));
            handleOpen(to, path, @bitCast(rec.flags), openerOf(to.context, rec.opener_context));
        },
        op.FS_IPC_READDIR_REQ => {
            const rec = record(req, driver.FsReaddirReq) orelse return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
            const path = switch (chanPath(req, @sizeOf(driver.FsReaddirReq), rec.path_len)) {
                .err => |code| return to.fail(code),
                .ok => |p| p,
            };
            var target: chan.ResultTarget = .{};
            const got = g_svc.resultTarget(req.ref, &target);
            if (got != 0) return to.fail(got);
            var fs: FsCtx = .{ .to = to };
            if (target.kind == chan.RESULT_INLINE) {
                fs.sink = alloc.alloc(u8, target.capacity) catch return to.fail(status.WASMOS_ERR_FS_NO_SPACE);
                fs.listing.initInline(fs.sink, rec.cursor);
            } else {
                fs.listing.initBuffer(@bitCast(target.buffer_id), target.offset, target.capacity, rec.cursor);
            }
            handleReaddir(fs, path);
        },
        op.FS_IPC_READ_REQ => {
            const rec = record(req, driver.FsFdReq) orelse return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
            handleRead(to, @bitCast(rec.fd), req.result_max, .target);
        },
        op.FS_IPC_WRITE_REQ => {
            const rec = record(req, driver.FsWriteReq) orelse return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
            const data: Data = if (rec.data_buffer_id == 0)
                .{ .bytes = req.bytes()[@sizeOf(driver.FsWriteReq)..] }
            else
                .{ .lent = .{ .buffer = @bitCast(rec.data_buffer_id), .offset = rec.data_offset } };
            handleWrite(to, @bitCast(rec.fd), rec.length, data);
        },
        op.FS_IPC_SEEK_REQ => {
            const rec = record(req, driver.FsFdReq) orelse return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
            handleSeek(to, @bitCast(rec.fd), @bitCast(rec.arg1), @bitCast(rec.arg2));
        },
        op.FS_IPC_CLOSE_REQ => {
            const rec = record(req, driver.FsFdReq) orelse return to.fail(status.WASMOS_ERR_FS_BAD_ARGS);
            handleClose(to, @bitCast(rec.fd));
        },
        op.FS_IPC_MKDIR_REQ,
        op.FS_IPC_UNLINK_REQ,
        op.FS_IPC_RMDIR_REQ,
        op.FS_IPC_RENAME_REQ,
        op.FS_IPC_SYMLINK_REQ,
        => to.fail(status.WASMOS_ERR_FS_READ_ONLY),
        else => to.fail(status.WASMOS_ERR_FS_UNSUPPORTED),
    }
}

// --- the owner protocol ----------------------------------------------------------

/// The context of each service name the entitlement table names, as the
/// process manager last answered it. One slot per row: the table is fixed, so
/// this is too.
const NameSlot = struct {
    /// The context holding the name, or -1 when none is known.
    ctx: i32 = -1,
    /// g_stamp when the lookup behind `ctx` was SENT: the answer describes the
    /// registry no earlier than that.
    stamp: u64 = 0,
    /// The id of the lookup in flight, or 0.
    lookup_id: i32 = 0,
    /// g_stamp when the lookup in flight was sent.
    asked: u64 = 0,
    /// The tick by which the lookup in flight must be answered.
    deadline: u32 = 0,
};
var g_names: [store.entitlement.len]NameSlot = @splat(.{});

fn nameSlot(service: []const u8) ?*NameSlot {
    for (store.entitlement, 0..) |row, i| {
        switch (row.holder) {
            .service => |name| if (std.mem.eql(u8, name, service)) return &g_names[i],
            .process_manager => {},
        }
    }
    return null;
}

/// A registration waiting for the process manager to name a service's context.
const Parked = struct {
    source: i32,
    ctx: i32,
    request_id: i32,
    stamp: u64,
    bytes: []u8,
    /// The g_names slot whose lookup it waits on.
    slot: usize = 0,
};
var g_parked: std.ArrayListUnmanaged(Parked) = .empty;

/// The entitlement check for one registration from `ctx`, which arrived at
/// `stamp`.
const Entitle = struct {
    ctx: i32,
    stamp: u64,

    fn check(raw: *anyopaque, path: []const u8) store.Verdict {
        const self: *Entitle = @ptrCast(@alignCast(raw));
        const holder = store.entitledHolder(path) orelse return .refused;
        switch (holder) {
            // The process manager is a kernel process with a context of its
            // own, which owns its endpoint; no guest can send as it.
            .process_manager => return if (g_pm_ctx > 0 and self.ctx == g_pm_ctx) .allowed else .refused,
            .service => |name| {
                const slot = nameSlot(name) orelse return .refused;
                if (slot.ctx > 0 and slot.ctx == self.ctx) return .allowed;
                // A name may have moved to a new context since it was last
                // asked about: only an answer to a lookup sent while or after
                // this request was handled refuses it. An older answer can
                // predate the requester's own name registration.
                if (slot.stamp >= self.stamp) return .refused;
                return .{ .unresolved = name };
            },
        }
    }
};

fn sysfsCode(why: store.Fail) i32 {
    return switch (why) {
        .bad_request => status.WASMOS_ERR_SYSFS_BAD_REQUEST,
        .name_taken => status.WASMOS_ERR_SYSFS_NAME_TAKEN,
        .parent_unknown => status.WASMOS_ERR_SYSFS_PARENT_UNKNOWN,
        .not_entitled => status.WASMOS_ERR_SYSFS_NOT_ENTITLED,
        .no_memory => status.WASMOS_ERR_FS_NO_SPACE,
        .unsupported => status.WASMOS_ERR_FS_UNSUPPORTED,
    };
}

fn ownerReply(dest: i32, request_id: i32, code: i32, a1: i32) void {
    const kind: i32 = if (code >= 0) op.SYSFS_IPC_RESP else op.SYSFS_IPC_ERROR;
    _ = driver.send(dest, g_owner_ep, kind, request_id, code, a1, 0, 0);
}

/// Ask the process manager which endpoint holds `service`, unless a lookup for
/// it is already in flight.
fn lookupService(slot: *NameSlot, service: []const u8) bool {
    if (slot.lookup_id != 0) return true;
    const args = driver.packName16(service);
    const id = nextId();
    if (driver.send(g_proc_endpoint, g_owner_ep, op.SVC_IPC_LOOKUP_REQ, id, args[0], args[1], args[2], args[3]) != 0) {
        return false;
    }
    slot.lookup_id = id;
    slot.asked = g_stamp;
    slot.deadline = ticks() +% OWNER_TIMEOUT_TICKS;
    updatePollTimeout();
    return true;
}

/// Try registration `p` against the tree. Answers the owner unless the check
/// needs a name resolved, in which case it returns the g_names slot whose
/// lookup `p` now waits on, and `p` stays parked.
fn tryRegister(p: *const Parked) ?usize {
    var entitle = Entitle{ .ctx = p.ctx, .stamp = p.stamp };
    const reader = store.readDescriptor(p.bytes) catch {
        ownerReply(p.source, p.request_id, status.WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
        return null;
    };
    switch (g_store.register(p.ctx, p.source, reader, .{ .ctx = &entitle, .check = Entitle.check })) {
        .applied => |n| ownerReply(p.source, p.request_id, 0, @intCast(n)),
        .refused => |r| ownerReply(p.source, p.request_id, sysfsCode(r.why), @intCast(r.index)),
        .unresolved => |u| {
            const slot = nameSlot(u.service).?;
            if (lookupService(slot, u.service)) return slotIndex(slot);
            ownerReply(p.source, p.request_id, status.WASMOS_ERR_SYSFS_NOT_ENTITLED, @intCast(u.index));
        },
    }
    return null;
}

fn slotIndex(slot: *const NameSlot) usize {
    return (@intFromPtr(slot) - @intFromPtr(&g_names[0])) / @sizeOf(NameSlot);
}

/// Refuse with WASMOS_TIMEOUT every registration parked on a lookup the
/// process manager did not answer in time, and forget that lookup so the next
/// registration asks again. A late answer then matches no slot.
fn expireLookups() void {
    const now = ticks();
    for (&g_names, 0..) |*slot, si| {
        if (slot.lookup_id == 0) continue;
        const left: i32 = @bitCast(slot.deadline -% now);
        if (left > 0) continue;
        slot.lookup_id = 0;
        var i: usize = 0;
        while (i < g_parked.items.len) {
            const p = g_parked.items[i];
            if (p.slot == si) {
                ownerReply(p.source, p.request_id, status.WASMOS_TIMEOUT, 0);
                alloc.free(p.bytes);
                _ = g_parked.orderedRemove(i);
            } else {
                i += 1;
            }
        }
    }
    updatePollTimeout();
}

fn lookupsInFlight() bool {
    for (g_names) |slot| {
        if (slot.lookup_id != 0) return true;
    }
    return false;
}

/// SYSFS_REGISTER_REQ: arg0 = buffer_id, arg1 = offset, arg2 = size of the
/// descriptor in a buffer the sender owns and lent READ.
fn handleRegister(msg: *const co.IpcMessage) void {
    const ctx = driver.endpointOwner(msg.source);
    if (ctx <= 0 or host.ipc_endpoint_has_cap(msg.source, abi.WASMOS_CAP_SYSFS_REGISTER) != 1) {
        return ownerReply(msg.source, msg.request_id, status.WASMOS_ERR_SYSFS_NOT_ENTITLED, 0);
    }
    if (msg.arg1 < 0 or msg.arg2 <= 0 or @as(usize, @intCast(msg.arg2)) > driver.xferBufferSize() or
        !driver.bufferLentBy(msg.arg0, msg.source, driver.BUFFER_GRANT_READ))
    {
        return ownerReply(msg.source, msg.request_id, status.WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
    }
    const bytes = alloc.alloc(u8, @intCast(msg.arg2)) catch
        return ownerReply(msg.source, msg.request_id, status.WASMOS_ERR_FS_NO_SPACE, 0);
    if (!driver.bufferReadBytes(msg.arg0, bytes, msg.arg1)) {
        alloc.free(bytes);
        return ownerReply(msg.source, msg.request_id, status.WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
    }
    var p = Parked{ .source = msg.source, .ctx = ctx, .request_id = msg.request_id, .stamp = g_stamp, .bytes = bytes };
    if (tryRegister(&p)) |si| {
        p.slot = si;
        g_parked.append(alloc, p) catch {
            alloc.free(bytes);
            return ownerReply(msg.source, msg.request_id, status.WASMOS_ERR_FS_NO_SPACE, 0);
        };
        return;
    }
    alloc.free(bytes);
}

/// SYSFS_UNREGISTER_REQ: arg0/arg1 = the token's low and high words.
fn handleUnregister(msg: *const co.IpcMessage) void {
    const ctx = driver.endpointOwner(msg.source);
    const token = @as(u64, @as(u32, @bitCast(msg.arg0))) | (@as(u64, @as(u32, @bitCast(msg.arg1))) << 32);
    if (ctx <= 0 or !g_store.unregister(ctx, token)) {
        return ownerReply(msg.source, msg.request_id, status.WASMOS_ERR_SYSFS_NODE_GONE, 0);
    }
    ownerReply(msg.source, msg.request_id, 0, 0);
}

/// The process manager's answer to a service lookup: record the context and
/// retry every registration that was waiting on it.
fn handleLookupAnswer(msg: *const co.IpcMessage) void {
    const slot = for (&g_names) |*s| {
        if (s.lookup_id != 0 and s.lookup_id == msg.request_id) break s;
    } else return;
    slot.lookup_id = 0;
    slot.stamp = slot.asked;
    slot.ctx = -1;
    if (msg.type == op.SVC_IPC_LOOKUP_RESP and @as(u32, @bitCast(msg.arg0)) != 0xFFFF_FFFF) {
        const owner = driver.endpointOwner(msg.arg0);
        if (owner > 0) slot.ctx = owner;
    }
    var i: usize = 0;
    while (i < g_parked.items.len) {
        const p = g_parked.items[i];
        if (tryRegister(&p)) |si| {
            g_parked.items[i].slot = si;
            i += 1;
        } else {
            alloc.free(p.bytes);
            _ = g_parked.orderedRemove(i);
        }
    }
}

/// The mount owner's context `ctx` ended (onFsHangup). Only fs-manager holds
/// descriptors, so its end closes all of them and releases their snapshots;
/// a restarted fs-manager opens afresh.
fn handleFsHangup(ctx: u32) void {
    // Tell each stream's owner its descriptor is gone; nobody is answered,
    // since the reader that would be is fs-manager.
    var it = g_store.fds.valueIterator();
    while (it.next()) |fd| {
        if (fd.owner >= 0) endStream(fd.*, false);
    }
    // Requests still waiting on an owner answer fs-manager, which is gone: end
    // them answering nobody. An OPEN among them is closed at its owner.
    var i: usize = 0;
    while (i < g_jobs.items.len) {
        const job = &g_jobs.items[i];
        if (!job.silent and job.fs.to.context == ctx) {
            job.silent = true;
            failJob(i, status.WASMOS_ERR_FS_BACKEND_IPC);
        } else {
            i += 1;
        }
    }
    const closed = g_store.closeAllFds(driver.bufferRelease);
    if (closed != 0) {
        var line = driver.Line{};
        _ = line.str("[fs-sysfs] fs-manager ended; closed ").dec(closed).str(" descriptors");
        line.end();
    }
}

/// An owner's context ended: remove what it registered, fail what waits on it,
/// forget the names it held and drop its parked registrations.
fn handleHangup(msg: *const co.IpcMessage) void {
    const ctx = msg.arg1;
    if (ctx <= 0) return;
    if (ctx == g_hrng_ctx) dropHrng();
    _ = g_store.orphanStreams(ctx);
    const swept = g_store.sweep(ctx);
    if (swept != 0) {
        var line = driver.Line{};
        _ = line.str("[fs-sysfs] swept ").dec(swept).str(" nodes of context ").dec(@intCast(ctx));
        line.end();
    }
    var i: usize = 0;
    while (i < g_jobs.items.len) {
        if (g_jobs.items[i].owner_ctx == ctx) {
            failJob(i, goneCode(g_jobs.items[i].op));
        } else {
            i += 1;
        }
    }
    for (&g_names) |*s| {
        if (s.ctx == ctx) s.ctx = -1;
    }
    i = 0;
    while (i < g_parked.items.len) {
        if (g_parked.items[i].ctx == ctx) {
            alloc.free(g_parked.items[i].bytes);
            _ = g_parked.orderedRemove(i);
        } else {
            i += 1;
        }
    }
}

/// The process manager's answer to one of the two class registrations.
fn handleRegisterAnswer(msg: *const co.IpcMessage) bool {
    const which: *driver.ClassRegister = if (msg.request_id == g_backend_register_id and g_backend_register.pending())
        &g_backend_register
    else if (msg.request_id == g_sysfs_register_id and g_sysfs_register.pending())
        &g_sysfs_register
    else
        return false;
    which.release();
    if (msg.type != op.SVC_IPC_REGISTER_RESP) {
        var line = driver.Line{};
        _ = line.str("[fs-sysfs] class registration refused: ").str(status.errorCodeName(msg.arg0));
        line.end();
    }
    return true;
}

/// True for a registry answer that really is the process manager's: the kernel
/// refuses a guest send naming an endpoint its context does not own as the
/// source, and the process manager's endpoint is the kernel's. A registry
/// answer from anywhere else is forged and dropped, or any peer could name
/// itself the holder of an entitled service.
fn fromProcessManager(msg: *const co.IpcMessage) bool {
    return g_proc_endpoint >= 0 and msg.source == g_proc_endpoint;
}

fn onOwnerMessage(msg: *const co.IpcMessage) void {
    switch (msg.type) {
        op.SVC_IPC_LOOKUP_RESP,
        op.SVC_IPC_REGISTER_RESP,
        op.SVC_IPC_ERROR,
        op.SVC_IPC_SUBSCRIBE_CLASS_RESP,
        op.SVC_IPC_LOOKUP_CLASS_RESP,
        op.SVC_IPC_CLASS_EVENT,
        => if (!fromProcessManager(msg)) return,
        else => {},
    }
    switch (msg.type) {
        op.SYSFS_REGISTER_REQ => handleRegister(msg),
        op.SYSFS_UNREGISTER_REQ => handleUnregister(msg),
        op.SYSFS_IPC_RESP, op.SYSFS_IPC_ERROR => handleJobAnswer(msg),
        op.SVC_IPC_LOOKUP_RESP => handleLookupAnswer(msg),
        op.SVC_IPC_REGISTER_RESP => _ = handleRegisterAnswer(msg),
        op.SVC_IPC_ERROR => if (!handleRegisterAnswer(msg) and !handleHrngAnswer(msg)) handleLookupAnswer(msg),
        op.SVC_IPC_SUBSCRIBE_CLASS_RESP, op.SVC_IPC_LOOKUP_CLASS_RESP => _ = handleHrngAnswer(msg),
        op.SVC_IPC_CLASS_EVENT => handleClassEvent(msg),
        op.HRNG_IPC_RESP, op.HRNG_IPC_ERROR => handleEntropyAnswer(msg),
        op.WASMOS_IPC_HANGUP => handleHangup(msg),
        // A request this endpoint does not serve is answered, so the sender is
        // not left waiting for an answer that never comes.
        op.SYSFS_RENDER_REQ,
        op.SYSFS_LIST_REQ,
        op.SYSFS_LOOKUP_REQ,
        op.SYSFS_WRITE_REQ,
        op.SYSFS_STREAM_OPEN_REQ,
        op.SYSFS_STREAM_READ_REQ,
        op.SYSFS_STREAM_WRITE_REQ,
        op.SYSFS_STREAM_CLOSE_REQ,
        => ownerReply(msg.source, msg.request_id, status.WASMOS_ERR_FS_UNSUPPORTED, 0),
        else => {},
    }
}

// --- dispatch ----------------------------------------------------------------------

fn onMessage(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    g_stamp += 1;
    // A hangup or an offer is the kernel's (abi/opcodes.yaml `sender:
    // kernel`) and no request: the hangup hook and the channel service take
    // the FS endpoint's, and an owner's hangup is the owner protocol's.
    if (msg.type == op.WASMOS_IPC_BORROW_OFFER) return;
    if (msg.type == op.WASMOS_IPC_HANGUP and msg.destination != g_owner_ep) return;
    if (!g_store_ready) {
        // Bring-up failed and said so; a request still gets an answer.
        if (msg.type != op.WASMOS_IPC_HANGUP) failMsg(msg, status.WASMOS_ERR_FS_NOT_READY);
        return;
    }
    expireJobs();
    expireLookups();
    if (msg.destination == g_owner_ep) return onOwnerMessage(msg);

    if (msg.type == op.FSMGR_IPC_BACKEND_INFO_REQ) {
        // Judged by the trust rule: held until `fs.vfs` binds, then answered,
        // naming the mount owner when it came from the holder.
        var info: driver.trust.Info = std.mem.zeroes(driver.trust.Info);
        info.kind = driver.trust.INFO_IPC;
        info.context = To.ofMessage(msg).context;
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
    if ((msg.type == op.SVC_IPC_REGISTER_RESP or msg.type == op.SVC_IPC_ERROR) and fromProcessManager(msg)) {
        _ = handleRegisterAnswer(msg);
        return;
    }
    // Nothing to flush: sysfs holds no data. DONE is owed all the same, and an
    // UNMOUNT from the mount's owner ends this process (as for tmpfs), which
    // releases the class instance and the name derived from the mount path.
    if (msg.type == op.WASMOS_IPC_SHUTDOWN_REQ) {
        _ = driver.send(msg.source, endpoint(), op.WASMOS_IPC_SHUTDOWN_DONE, msg.request_id, 0, 0, 0, 0);
        if (msg.arg0 == SHUTDOWN_REASON_UNMOUNT) _ = unmountFrom(To.ofMessage(msg).context);
        return;
    }
    serveMessage(msg);
}

/// An UNMOUNT quiesce from `context`, honoured only from the mount owner
/// (driver.trust: the context of the `fs.vfs` holder's BACKEND_INFO): it
/// resolves the root task's park, and the process ends. Returns whether it
/// was honoured.
fn unmountFrom(context: u32) bool {
    const t = g_trust orelse return false;
    if (!driver.trust.mayUnmount(t, context)) {
        driver.log("[fs-sysfs] ignoring an unmount from something that does not own this mount");
        return false;
    }
    g_unmounted = true;
    _ = g_park_promise.resolve(0);
    return true;
}

// --- the channel -------------------------------------------------------------------

/// The channel service: fs-manager's control, ipc, data and stream channels
/// and the shared pool, admitted by the trust rule with the sysfs reserve
/// (docs/architecture/33-completion-ports.md, "What a backend believes, and
/// from whom").
var g_svc: chan.Service = .{};
var g_trust: ?*driver.trust.Trust = null;
var g_hangup_hook: co.HangupHook = .{};

/// The service's on_request. A request served at once completes inside it;
/// one an owner must answer completes from its job's end. The UNMOUNT
/// `WASMOS_IPC_SHUTDOWN_REQ` ({u32 reason}) is honoured only on the mount
/// owner's channels and completes WASMOS_ERR_FS_NOT_AUTHORIZED on any other;
/// an opcode outside the backend protocol completes
/// WASMOS_ERR_CHAN_BAD_REQUEST.
fn onRequest(svc: *chan.Service, req: *const chan.Req, user: ?*anyopaque) callconv(.c) i32 {
    _ = user;
    g_stamp += 1;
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
    if (!g_store_ready) {
        _ = svc.complete(req.ref, status.WASMOS_ERR_FS_NOT_READY, null, null);
        return 0;
    }
    expireJobs();
    expireLookups();
    serveRequest(req);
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

/// Every hangup the loop delivers: the mount owner's end closes its
/// descriptors (handleFsHangup), judged before the trust rule hears the
/// hangup and forgets the owner; the holder's end unbinds `fs.vfs`.
fn onFsHangup(user: ?*anyopaque, msg: *const co.IpcMessage) callconv(.c) void {
    _ = user;
    const t = g_trust orelse return;
    const ctx: u32 = @bitCast(msg.arg1);
    const owner_ended = msg.arg1 > 0 and driver.trust.mayUnmount(t, ctx);
    driver.trust.onHangup(t, @bitCast(msg.arg0), ctx);
    if (owner_ended and g_store_ready) handleFsHangup(ctx);
}

/// The trust rule's ready: nothing. sysfs signals ready at bring-up, before
/// fs-manager can know it: the root's services register their sysfs tables
/// without waiting for a mount.
fn trustReady(user: ?*anyopaque) callconv(.c) void {
    _ = user;
}

const g_trust_ops: driver.trust.Ops = .{ .answer_info = answerInfo, .ready = trustReady };

/// Serve the backend protocol on channels beside IPC: the channel service on
/// the runner's loop and the trust rule following `fs.vfs` through the libsys
/// service watch on the same loop. A failure leaves the IPC path serving and
/// is logged.
fn serveChannels() void {
    var limits: chan.Limits = .{};
    driver.trust.limits(&limits, driver.trust.RESERVE_SYSFS);
    g_trust = driver.trust.create(&g_trust_ops, null, &g_svc, driver.trust.RESERVE_SYSFS);
    const t = g_trust orelse return driver.log("[fs-sysfs] channel trust: out of memory");
    if (g_svc.serve(loop(), &limits, &g_chan_ops, null) != 0) {
        return driver.log("[fs-sysfs] channel service did not start");
    }
    g_hangup_hook.on_hangup = onFsHangup;
    _ = loop().addHangupHook(&g_hangup_hook);
    if (driver.trust.watchStart(t, loop(), g_proc_endpoint) != 0) {
        driver.log("[fs-sysfs] fs.vfs watch did not start");
    }
}

// --- bring-up --------------------------------------------------------------------

/// Settle the mount path from `mount=`, falling back to /sys.
fn resolveMount() bool {
    const requested = driver.findArg(driver.startupArgs(), "mount=") orelse DEFAULT_MOUNT;
    if (requested.len == 0 or requested[0] != '/' or requested.len > MOUNT_MAX) {
        var line = driver.Line{};
        _ = line.str("[fs-sysfs] unusable mount=").str(requested).str("; not registering");
        line.end();
        return false;
    }
    @memcpy(g_mount[0..requested.len], requested);
    g_mount_len = requested.len;
    g_service_name_len = driver.serviceNameFromMount(&g_service_name, "sysfs", requested);
    return g_service_name_len != 0;
}

fn prepare(user: ?*anyopaque, arg0: i32, arg1: i32, arg2: i32, arg3: i32) callconv(.c) void {
    _ = user;
    _ = arg0;
    _ = arg1;
    _ = arg2;
    _ = arg3;

    loop().default_on_message = @ptrCast(&onMessage);
    loop().on_timeout = @ptrCast(&onTimeout);
    g_proc_endpoint = driver.procEndpoint();
    g_pm_ctx = driver.endpointOwner(g_proc_endpoint);

    g_store = Store.init(alloc, SNAPSHOT_LIMIT) catch {
        driver.log("[fs-sysfs] no memory for the tree; not registering");
        return;
    };
    g_store_ready = true;
    // The built-in nodes are in place before the first registration is taken.
    g_store.addBuiltins() catch {
        driver.log("[fs-sysfs] no memory for the built-in nodes; not registering");
        return;
    };

    if (!resolveMount()) return;

    // The channel side starts before the class registration, so the `fs.vfs`
    // holder is being resolved by the time fs-manager can know this backend.
    serveChannels();

    g_owner_ep = host.ipc_create_endpoint();
    if (g_owner_ep < 0 or loop().addEndpoint(g_owner_ep) != 0) {
        driver.log("[fs-sysfs] owner endpoint could not be created; not registering");
        return;
    }

    // urandom's provider, found by class; until one is known its reads fail
    // with HRNG_NOT_READY.
    hrngQuery(.subscribe);

    // Both registrations are asynchronous: their answers arrive on the
    // endpoint each is sent from and are matched in the dispatcher.
    g_sysfs_register_id = nextId();
    if (!g_sysfs_register.start(g_proc_endpoint, g_owner_ep, g_owner_ep, SYSFS_SERVICE, SYSFS_CLASS, 0, g_sysfs_register_id)) {
        driver.log("[fs-sysfs] sysfs class registration could not be sent");
        return;
    }
    g_backend_register_id = nextId();
    if (!g_backend_register.start(
        g_proc_endpoint,
        endpoint(),
        endpoint(),
        g_service_name[0..g_service_name_len],
        BACKEND_CLASS,
        driver.fingerprint(mountPath()),
        g_backend_register_id,
    )) {
        driver.log("[fs-sysfs] fs.backend registration could not be sent");
        return;
    }

    var line = driver.Line{};
    _ = line.str("[fs-sysfs] ready mount=").str(mountPath());
    line.end();
    _ = driver.notifyReadyNowait(g_proc_endpoint);
}

/// The root task parks and stays parked: every request is served from the
/// loop's dispatch, so the runner sleeps in the loop's poll. An UNMOUNT
/// resolves the park and the task completes, which ends the process.
fn rootTask(user: ?*anyopaque, out_value: *usize) callconv(.c) i32 {
    _ = user;
    _ = out_value;
    if (g_unmounted) return co.TaskResult.complete;
    g_park_future.init(&g_park_promise);
    return switch (g_park_future.awaitValue()) {
        .pending => co.TaskResult.yielded,
        else => co.TaskResult.yielded,
    };
}

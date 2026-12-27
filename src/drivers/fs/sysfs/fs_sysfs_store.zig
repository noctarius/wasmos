//! fs_sysfs_store.zig — sysfs's tree of names and its bookkeeping.
//!
//! What it is
//! ----------
//! The part of sysfs that depends on nothing but an allocator: the tree of
//! registered names, the registration rules, the entitlement table, the sweep
//! of a dead owner's nodes, the walk of a path through the tree, and the open
//! descriptor table. It is a module of its own so the host exercises it
//! (tests/unit/test_fs_sysfs_store.zig); IPC, transfer buffers and the owners
//! are fs_sysfs.zig's (docs/architecture/40-sysfs.md).
//!
//! The tree holds NAMES. A node records who registered it (the owner's context
//! and the endpoint it is asked on) and the owner's token for it, never a value:
//! a LEAF's text is rendered by its owner when it is opened. A LINK's target is
//! the one string held, because it is structure rather than state.
//!
//! Nothing here has a fixed capacity. Nodes, names and the token index are
//! allocated from the allocator `init` is given, so the tree grows with what is
//! registered and an allocation failure is a refusal of that registration.
//!
//! Identities
//! ----------
//! An owner is a CONTEXT, the one the kernel tracks and names in a hangup, not
//! an endpoint: a process holding several endpoints is one owner. Its tokens
//! are unique among its own nodes and mean nothing across owners, so the token
//! index is keyed on (owner, token). sysfs's own nodes belong to `SELF`, which
//! no context id equals, and are not in the index: no request can name them.
const std = @import("std");

/// The owner of the nodes sysfs registers for itself. Context ids are never
/// negative.
pub const SELF: i32 = -1;

/// Longest name of one node, in bytes; the FS listing's own limit
/// (driver.FsListing.NAME_MAX).
pub const NAME_MAX: usize = 255;

/// Longest path from /sys this store builds for an entitlement check, and the
/// longest LINK target it holds.
pub const PATH_MAX: usize = 1024;

/// SYSFS_NODE_* (abi/constants.yaml), as the registration entry spells them.
pub const Kind = enum(u8) {
    dir = 1,
    leaf = 2,
    link = 3,
    listed_dir = 4,
    stream = 5,
    _,
};

/// The nodes sysfs serves itself, by what serves them
/// (docs/architecture/40-sysfs.md, "Node Kinds"): `version` is a leaf, the
/// device nodes are streams.
pub const Builtin = enum(u8) { none, version, dev_null, dev_zero, dev_urandom };

pub const Node = struct {
    /// Null only for the root, which is its own parent for `..`.
    parent: ?*Node,
    name: []u8,
    kind: Kind,
    owner: i32,
    /// The owner's endpoint: where a render, list or lookup for this node goes.
    endpoint: i32,
    token: u64,
    /// LINK: the target, verbatim. Empty for every other kind.
    target: []u8,
    builtin: Builtin,
    /// In registration order, which is the order READDIR lists them in.
    children: std.ArrayListUnmanaged(*Node) = .empty,
};

/// Why a registration, or one of its entries, was refused. fs_sysfs.zig maps
/// each to its packed code (abi/errors.yaml, domain `sysfs`).
pub const Fail = enum {
    bad_request,
    name_taken,
    parent_unknown,
    not_entitled,
    no_memory,
    /// A flag the first version does not serve (WRITABLE).
    unsupported,
};

// --- the registration descriptor --------------------------------------------

/// wasmos_sysfs_register_header_t (src/drivers/include/wasmos_driver_abi.h).
pub const RegisterHeader = extern struct {
    version: u32,
    count: u32,
};
/// wasmos_sysfs_entry_t. Entries are packed with no padding after their name
/// and target, so one is copied out of the bytes rather than addressed in place.
pub const EntryHeader = extern struct {
    parent_token: u64,
    token: u64,
    kind: u8,
    flags: u8,
    name_len: u16,
    target_len: u16,
    reserved: u16,
};
/// wasmos_sysfs_request_t: the record at the start of a buffer sysfs lends an
/// owner for SYSFS_RENDER_REQ, SYSFS_LIST_REQ and SYSFS_LOOKUP_REQ.
pub const Request = extern struct {
    version: u32,
    cursor: u32,
    token: u64,
    out_offset: u32,
    out_cap: u32,
    name_len: u16,
    reserved0: u16 = 0,
    reserved1: u32 = 0,
};
/// wasmos_sysfs_stream_request_t: the record at the start of a buffer sysfs
/// lends the owner of a STREAM for SYSFS_STREAM_OPEN_REQ, _READ_REQ, _WRITE_REQ
/// and _CLOSE_REQ (docs/architecture/40-sysfs.md, "Owner Streams").
pub const StreamRequest = extern struct {
    version: u32,
    stream: u32,
    token: u64,
    opener_context: u32 = 0,
    flags: u32 = 0,
    data_buffer: i32 = -1,
    data_borrow: i32 = -1,
    len: u32 = 0,
    reserved: u32 = 0,
};
/// wasmos_fs_open_desc_t: the record fs-manager puts after the path of an
/// OPEN it forwards, naming the context the open is for.
pub const OpenDesc = extern struct {
    version: u32,
    opener_context: u32,
};
comptime {
    if (@sizeOf(RegisterHeader) != 8) @compileError("RegisterHeader is part of the SYSFS_REGISTER_REQ ABI");
    if (@sizeOf(EntryHeader) != 24) @compileError("EntryHeader is part of the SYSFS_REGISTER_REQ ABI");
    if (@sizeOf(Request) != 32) @compileError("Request is part of the SYSFS_RENDER_REQ ABI");
    if (@sizeOf(StreamRequest) != 40) @compileError("StreamRequest is part of the SYSFS_STREAM_*_REQ ABI");
    if (@sizeOf(OpenDesc) != 8) @compileError("OpenDesc is part of the FS_IPC_OPEN_REQ ABI");
}
pub const REGISTER_VERSION: u32 = 1;
pub const REQUEST_VERSION: u32 = 1;
pub const STREAM_REQUEST_VERSION: u32 = 1;
pub const OPEN_DESC_VERSION: u32 = 1;

/// Where an OPEN's OpenDesc starts after a `path_len`-byte path: past the
/// path's NUL, at the next multiple of 4 (FS_OPEN_DESC_OFFSET).
pub fn openDescOffset(path_len: u32) u32 {
    return (path_len + 1 + 3) & ~@as(u32, 3);
}

/// One entry, its strings borrowed from the descriptor bytes.
pub const Entry = struct {
    parent_token: u64,
    token: u64,
    kind: Kind,
    flags: u8,
    name: []const u8,
    target: []const u8,
};

/// Walks the entries of a descriptor already copied out of the owner's buffer.
/// `next` yields each entry, null at the end, or `error.BadRequest` for one
/// that does not fit the bytes or whose reserved field is set.
pub const EntryReader = struct {
    bytes: []const u8,
    at: usize,
    left: u32,

    pub fn next(self: *EntryReader) error{BadRequest}!?Entry {
        if (self.left == 0) return null;
        const head_size = @sizeOf(EntryHeader);
        if (self.bytes.len - self.at < head_size) return error.BadRequest;
        var head: EntryHeader = undefined;
        @memcpy(std.mem.asBytes(&head), self.bytes[self.at..][0..head_size]);
        const body = self.at + head_size;
        const need = @as(usize, head.name_len) + head.target_len;
        if (head.reserved != 0 or self.bytes.len - body < need) return error.BadRequest;
        self.at = body + need;
        self.left -= 1;
        return .{
            .parent_token = head.parent_token,
            .token = head.token,
            .kind = @fromBackingInt(@intCast(head.kind)),
            .flags = head.flags,
            .name = self.bytes[body..][0..head.name_len],
            .target = self.bytes[body + head.name_len ..][0..head.target_len],
        };
    }
};

/// Read the header of a registration descriptor. `error.BadRequest` for bytes
/// too short to hold one or a version this store does not read.
pub fn readDescriptor(bytes: []const u8) error{BadRequest}!EntryReader {
    if (bytes.len < @sizeOf(RegisterHeader)) return error.BadRequest;
    var head: RegisterHeader = undefined;
    @memcpy(std.mem.asBytes(&head), bytes[0..@sizeOf(RegisterHeader)]);
    if (head.version != REGISTER_VERSION or head.count == 0) return error.BadRequest;
    return .{ .bytes = bytes, .at = @sizeOf(RegisterHeader), .left = head.count };
}

// --- entitlement -------------------------------------------------------------

/// Who may register at a path: the context holding a service name in the
/// process manager's registry, or the process manager itself.
pub const Holder = union(enum) {
    service: []const u8,
    process_manager,
};

pub const Row = struct { path: []const u8, holder: Holder };

/// The entitlement table (docs/architecture/40-sysfs.md, "Entitlement"). The
/// longest row prefixing a path on a whole-component boundary decides, so `vt`
/// holds devices/char/tty and nothing else under devices/. `gfx` is the
/// compositor's (its pointer). `test` is the subtree of the test-only owner
/// (examples/c/sysfs_probe).
pub const entitlement = [_]Row{
    .{ .path = "devices", .holder = .{ .service = "devmgr.inv" } },
    .{ .path = "devices/char/tty", .holder = .{ .service = "vt" } },
    .{ .path = "units", .holder = .{ .service = "supervisor" } },
    .{ .path = "mounts", .holder = .{ .service = "fs.vfs" } },
    .{ .path = "services", .holder = .process_manager },
    .{ .path = "class", .holder = .process_manager },
    .{ .path = "proc", .holder = .process_manager },
    .{ .path = "gfx", .holder = .{ .service = "gfx" } },
    .{ .path = "test", .holder = .{ .service = "sysfs.test" } },
};

/// Whether `prefix` names `path` or a directory above it.
fn coversPath(prefix: []const u8, path: []const u8) bool {
    if (!std.mem.startsWith(u8, path, prefix)) return false;
    return path.len == prefix.len or path[prefix.len] == '/';
}

/// The holder entitled to register at `path` (from /sys, no leading slash), or
/// null when no row covers it and nobody may.
pub fn entitledHolder(path: []const u8) ?Holder {
    var best: ?Row = null;
    for (entitlement) |row| {
        if (!coversPath(row.path, path)) continue;
        if (best == null or row.path.len > best.?.path.len) best = row;
    }
    return if (best) |row| row.holder else null;
}

/// The answer a registration's entitlement check gives for one path. `unresolved`
/// names the service whose context is not yet known; the registration is
/// refused whole and retried once fs_sysfs.zig has looked it up.
pub const Verdict = union(enum) {
    allowed,
    refused,
    unresolved: []const u8,
};

pub const Checker = struct {
    ctx: *anyopaque,
    check: *const fn (ctx: *anyopaque, path: []const u8) Verdict,
};

// --- walking -----------------------------------------------------------------

/// Where a walk of a mount-relative path ended.
pub const Walk = union(enum) {
    node: *Node,
    /// A link was met: a non-final component, or the final one when the walk
    /// follows it. `consumed` counts the path's bytes up to and including the
    /// link's name, as FS_IPC_SYMLINK_REDIRECT reports them.
    link: struct { node: *Node, consumed: usize },
    /// A LISTED_DIR was met with components left after it. They are the
    /// owner's to resolve: `consumed` counts the bytes up to and including the
    /// listed directory's name, and the rest begins after it.
    listed: struct { node: *Node, consumed: usize },
    missing,
    not_dir,
};

/// The next component of `path` from byte `at`: its bounds, or null at the end.
pub fn nextComponent(path: []const u8, at: *usize) ?[]const u8 {
    var i = at.*;
    while (i < path.len and path[i] == '/') i += 1;
    if (i == path.len) {
        at.* = i;
        return null;
    }
    const start = i;
    while (i < path.len and path[i] != '/') i += 1;
    at.* = i;
    return path[start..i];
}

fn validName(name: []const u8) bool {
    if (name.len == 0 or name.len > NAME_MAX) return false;
    if (std.mem.eql(u8, name, ".") or std.mem.eql(u8, name, "..")) return false;
    return std.mem.indexOfAny(u8, name, "/\x00") == null;
}

// --- descriptors -------------------------------------------------------------

/// What an open descriptor reads from: an owner's rendered snapshot, held in
/// the transfer buffer the render was written into, or a built-in node served
/// from sysfs's own memory.
pub const Fd = struct {
    /// The snapshot's transfer buffer, or -1 for a built-in node or a stream.
    buffer: i32,
    len: u32,
    offset: u32,
    builtin: Builtin,
    /// Opened for writing: the built-in `null`, or an owner's stream.
    writable: bool = false,
    /// Not opened write-only: READ is served.
    readable: bool = true,
    /// An owner's STREAM: the owner's context and endpoint, which serve every
    /// READ and WRITE, the node's token, and sysfs's id for this open
    /// (docs/architecture/40-sysfs.md, "Owner Streams"). owner is -1 otherwise.
    owner: i32 = -1,
    endpoint: i32 = -1,
    token: u64 = 0,
    stream: u32 = 0,
    /// The owner has ended: every READ and WRITE fails until the descriptor is
    /// closed.
    orphaned: bool = false,
    /// The context a snapshot is charged to: the OPEN's opener (0 when none
    /// was named), whose snapshots are bounded together.
    opener: u32 = 0,
};

/// The first descriptor number. Above zero so that no descriptor reads as a
/// status, as for tmpfs.
pub const FD_BASE: i32 = 3;

// --- the store ---------------------------------------------------------------

const TokenKey = struct { owner: i32, token: u64 };

pub const Store = struct {
    alloc: std.mem.Allocator,
    root: *Node,
    tokens: std.AutoHashMapUnmanaged(TokenKey, *Node) = .empty,
    fds: std.AutoHashMapUnmanaged(i32, Fd) = .empty,
    next_fd: i32 = FD_BASE,
    /// Open descriptors holding a snapshot buffer, in all and per opener
    /// context, and the most one context may hold
    /// (docs/architecture/40-sysfs.md, "Rendering": snapshots are bounded per
    /// opener). A context with none has no entry.
    snapshots: u32 = 0,
    per_opener: std.AutoHashMapUnmanaged(u32, u32) = .empty,
    snapshot_limit: u32,

    pub fn init(alloc: std.mem.Allocator, snapshot_limit: u32) error{OutOfMemory}!Store {
        const root = try alloc.create(Node);
        root.* = .{
            .parent = null,
            .name = &.{},
            .kind = .dir,
            .owner = SELF,
            .endpoint = -1,
            .token = 0,
            .target = &.{},
            .builtin = .none,
        };
        return .{ .alloc = alloc, .root = root, .snapshot_limit = snapshot_limit };
    }

    pub fn deinit(self: *Store) void {
        self.freeTree(self.root);
        self.tokens.deinit(self.alloc);
        self.fds.deinit(self.alloc);
        self.per_opener.deinit(self.alloc);
        self.* = undefined;
    }

    fn freeTree(self: *Store, node: *Node) void {
        for (node.children.items) |child| self.freeTree(child);
        node.children.deinit(self.alloc);
        self.alloc.free(node.name);
        self.alloc.free(node.target);
        self.alloc.destroy(node);
    }

    /// The child of `dir` named `name`, or null.
    pub fn childNamed(dir: *const Node, name: []const u8) ?*Node {
        for (dir.children.items) |c| {
            if (std.mem.eql(u8, c.name, name)) return c;
        }
        return null;
    }

    /// The node `owner` registered as `token`, or null.
    pub fn byToken(self: *const Store, owner: i32, token: u64) ?*Node {
        return self.tokens.get(.{ .owner = owner, .token = token });
    }

    fn makeNode(self: *Store, parent: *Node, name: []const u8, kind: Kind, owner: i32, endpoint: i32, token: u64, target: []const u8, builtin: Builtin) error{OutOfMemory}!*Node {
        const node = try self.alloc.create(Node);
        errdefer self.alloc.destroy(node);
        const name_copy = try self.alloc.dupe(u8, name);
        errdefer self.alloc.free(name_copy);
        const target_copy = try self.alloc.dupe(u8, target);
        errdefer self.alloc.free(target_copy);
        try parent.children.append(self.alloc, node);
        node.* = .{
            .parent = parent,
            .name = name_copy,
            .kind = kind,
            .owner = owner,
            .endpoint = endpoint,
            .token = token,
            .target = target_copy,
            .builtin = builtin,
        };
        return node;
    }

    /// Add one of sysfs's own nodes under `parent` (the root when null).
    pub fn addBuiltin(self: *Store, parent: ?*Node, name: []const u8, kind: Kind, builtin: Builtin) error{OutOfMemory}!*Node {
        return self.makeNode(parent orelse self.root, name, kind, SELF, -1, 0, &.{}, builtin);
    }

    /// Add every node sysfs serves itself: /sys/version, and the device
    /// streams null, zero and urandom in devices/char. The two directories on
    /// the way are sysfs's too, so the owners of devices/ (device-manager) and
    /// devices/char/tty (vt) attach below them and can neither claim nor
    /// remove them, and a sweep of either leaves them in place.
    pub fn addBuiltins(self: *Store) error{OutOfMemory}!void {
        _ = try self.addBuiltin(null, "version", .leaf, .version);
        const devices = try self.addBuiltin(null, "devices", .dir, .none);
        const char = try self.addBuiltin(devices, "char", .dir, .none);
        _ = try self.addBuiltin(char, "null", .stream, .dev_null);
        _ = try self.addBuiltin(char, "zero", .stream, .dev_zero);
        _ = try self.addBuiltin(char, "urandom", .stream, .dev_urandom);
    }

    /// Detach `node` from its parent and free it with everything below it,
    /// dropping each freed node's token. Nodes another owner registered below it
    /// go with it: removing a directory removes what is in it. Returns how many
    /// nodes were freed, `node` included.
    pub fn remove(self: *Store, node: *Node) usize {
        if (node.parent) |parent| {
            for (parent.children.items, 0..) |c, i| {
                if (c == node) {
                    _ = parent.children.orderedRemove(i);
                    break;
                }
            }
        }
        const freed = self.dropTokens(node);
        self.freeTree(node);
        return freed;
    }

    /// Drop the tokens of `node` and everything below it; returns how many
    /// nodes that is.
    fn dropTokens(self: *Store, node: *Node) usize {
        var count: usize = 1;
        for (node.children.items) |c| count += self.dropTokens(c);
        if (node.owner != SELF) _ = self.tokens.remove(.{ .owner = node.owner, .token = node.token });
        return count;
    }

    /// Remove the node `owner` registered as `token` and everything below it.
    /// False when `owner` holds no such node.
    pub fn unregister(self: *Store, owner: i32, token: u64) bool {
        const node = self.byToken(owner, token) orelse return false;
        _ = self.remove(node);
        return true;
    }

    /// Remove every node `owner` registered, with what lies below each: the
    /// sweep when an owner's context ends. Returns how many nodes went, other
    /// owners' nodes below the owner's directories included.
    pub fn sweep(self: *Store, owner: i32) usize {
        var removed: usize = 0;
        while (true) {
            var it = self.tokens.iterator();
            const found: ?*Node = while (it.next()) |kv| {
                if (kv.key_ptr.owner == owner) break kv.value_ptr.*;
            } else null;
            const node = found orelse return removed;
            removed += self.remove(node);
        }
    }

    /// The path of `node` from /sys without a leading slash, written into
    /// `out`; null when it does not fit.
    pub fn pathOf(node: *const Node, out: []u8) ?[]const u8 {
        var end: usize = out.len;
        var cur: ?*const Node = node;
        var first = true;
        while (cur) |n| : (cur = n.parent) {
            if (n.parent == null) break;
            const need = n.name.len + @intFromBool(!first);
            if (need > end) return null;
            if (!first) {
                end -= 1;
                out[end] = '/';
            }
            end -= n.name.len;
            @memcpy(out[end..][0..n.name.len], n.name);
            first = false;
        }
        const len = out.len - end;
        std.mem.copyForwards(u8, out[0..len], out[end..]);
        return out[0..len];
    }

    /// Walk the directory part of an attach path (every component but the
    /// last) through registered directories only. Returns the directory and the
    /// last component, or null when a component is missing or is not a DIR.
    fn attachPoint(self: *Store, path: []const u8) ?struct { dir: *Node, name: []const u8 } {
        var at: usize = 0;
        var dir = self.root;
        var pending: ?[]const u8 = null;
        while (nextComponent(path, &at)) |comp| {
            if (pending) |prev| {
                const next = childNamed(dir, prev) orelse return null;
                if (next.kind != .dir) return null;
                dir = next;
            }
            if (!validName(comp)) return null;
            pending = comp;
        }
        return .{ .dir = dir, .name = pending orelse return null };
    }

    /// The outcome of `register`: success, or the entry refused and why. An
    /// `unresolved` refusal names the service whose context the entitlement
    /// check needs; nothing was applied and the same request may be retried.
    pub const Outcome = union(enum) {
        applied: u32,
        refused: struct { index: u32, why: Fail },
        unresolved: struct { index: u32, service: []const u8 },
    };

    /// Apply the entries `reader` yields for `owner`, asked on `endpoint`, in
    /// order and whole or not at all (docs/architecture/40-sysfs.md,
    /// "Registration"): on any refusal every node this call created is removed
    /// again before it returns.
    ///
    /// An entry naming a node `owner` already holds at the same place, under
    /// the same token and kind, is accepted and changes nothing, which is what
    /// makes a replay after a sysfs restart, or one that overlaps an update,
    /// harmless.
    pub fn register(self: *Store, owner: i32, endpoint: i32, reader_in: EntryReader, checker: Checker) Outcome {
        var reader = reader_in;
        var created: std.ArrayListUnmanaged(*Node) = .empty;
        defer created.deinit(self.alloc);
        var index: u32 = 0;
        var path_buf: [PATH_MAX]u8 = undefined;
        const outcome: Outcome = while (true) : (index += 1) {
            const entry = (reader.next() catch break .{ .refused = .{ .index = index, .why = .bad_request } }) orelse
                break .{ .applied = index };
            if (self.applyOne(owner, endpoint, entry, checker, &path_buf, &created)) |why| switch (why) {
                .fail => |f| break .{ .refused = .{ .index = index, .why = f } },
                .unresolved => |service| break .{ .unresolved = .{ .index = index, .service = service } },
            };
        };
        if (outcome != .applied) {
            var i = created.items.len;
            while (i > 0) {
                i -= 1;
                _ = self.remove(created.items[i]);
            }
        }
        return outcome;
    }

    const Stop = union(enum) { fail: Fail, unresolved: []const u8 };

    fn applyOne(self: *Store, owner: i32, endpoint: i32, e: Entry, checker: Checker, path_buf: *[PATH_MAX]u8, created: *std.ArrayListUnmanaged(*Node)) ?Stop {
        // TODO(#639): the WRITABLE flag is refused until a first setting
        // needs a writable leaf (architecture/40-sysfs.md, "Writes").
        switch (e.kind) {
            .dir, .leaf, .link, .listed_dir, .stream => {},
            _ => return .{ .fail = .bad_request },
        }
        if (e.flags != 0) return .{ .fail = .unsupported };
        if (e.token == 0) return .{ .fail = .bad_request };
        if ((e.kind == .link) != (e.target.len != 0) or e.target.len > PATH_MAX) {
            return .{ .fail = .bad_request };
        }

        var parent: *Node = undefined;
        var name: []const u8 = undefined;
        if (e.parent_token == 0) {
            const point = self.attachPoint(e.name) orelse {
                // A malformed component is the request's fault; a missing
                // directory is the tree's state.
                var at: usize = 0;
                var any = false;
                while (nextComponent(e.name, &at)) |comp| {
                    if (!validName(comp)) return .{ .fail = .bad_request };
                    any = true;
                }
                return .{ .fail = if (any) .parent_unknown else .bad_request };
            };
            parent = point.dir;
            name = point.name;
        } else {
            if (!validName(e.name)) return .{ .fail = .bad_request };
            parent = self.byToken(owner, e.parent_token) orelse return .{ .fail = .parent_unknown };
            if (parent.kind != .dir) return .{ .fail = .parent_unknown };
            name = e.name;
        }

        const dir_path = pathOf(parent, path_buf) orelse return .{ .fail = .bad_request };
        const sep: usize = @intFromBool(dir_path.len != 0);
        if (dir_path.len + sep + name.len > path_buf.len) return .{ .fail = .bad_request };
        if (sep != 0) path_buf[dir_path.len] = '/';
        @memcpy(path_buf[dir_path.len + sep ..][0..name.len], name);
        const path = path_buf[0 .. dir_path.len + sep + name.len];
        switch (checker.check(checker.ctx, path)) {
            .allowed => {},
            .refused => return .{ .fail = .not_entitled },
            .unresolved => |service| return .{ .unresolved = service },
        }

        if (childNamed(parent, name)) |existing| {
            if (existing.owner == owner and existing.token == e.token and existing.kind == e.kind and
                std.mem.eql(u8, existing.target, e.target))
            {
                return null;
            }
            return .{ .fail = .name_taken };
        }
        // A token names one node of its owner: reusing a live one for another
        // name would leave the first unreachable by unregister.
        if (self.byToken(owner, e.token) != null) return .{ .fail = .bad_request };

        const node = self.makeNode(parent, name, e.kind, owner, endpoint, e.token, e.target, .none) catch
            return .{ .fail = .no_memory };
        self.tokens.put(self.alloc, .{ .owner = owner, .token = e.token }, node) catch {
            _ = self.remove(node);
            return .{ .fail = .no_memory };
        };
        created.append(self.alloc, node) catch {
            _ = self.remove(node);
            return .{ .fail = .no_memory };
        };
        return null;
    }

    /// Walk the mount-relative `path` from the root. A final link is followed
    /// when `follow_final` is set and returned as `.node` otherwise; every
    /// other link, and every LISTED_DIR with components after it, ends the walk
    /// for fs_sysfs.zig to continue.
    pub fn walk(self: *Store, path: []const u8, follow_final: bool) Walk {
        var at: usize = 0;
        var cur = self.root;
        while (nextComponent(path, &at)) |comp| {
            if (std.mem.eql(u8, comp, ".")) continue;
            if (std.mem.eql(u8, comp, "..")) {
                cur = cur.parent orelse cur;
                continue;
            }
            switch (cur.kind) {
                .dir => {},
                .listed_dir => return .{ .listed = .{ .node = cur, .consumed = at - comp.len - 1 } },
                else => return .not_dir,
            }
            const next = childNamed(cur, comp) orelse return .missing;
            var probe = at;
            const last = nextComponent(path, &probe) == null;
            if (next.kind == .link and (!last or follow_final)) {
                return .{ .link = .{ .node = next, .consumed = at } };
            }
            cur = next;
        }
        return .{ .node = cur };
    }

    // --- descriptors ---------------------------------------------------------

    /// The snapshots context `opener` holds open.
    pub fn snapshotsOf(self: *const Store, opener: u32) u32 {
        return self.per_opener.get(opener) orelse 0;
    }

    /// Whether `opener` may start another snapshot while `pending` of its
    /// renders, each of which becomes a snapshot when answered, are in flight.
    /// A refusal is final for that context (WASMOS_ERR_SYSFS_SNAPSHOT_LIMIT,
    /// like EMFILE) and clears as its own descriptors close; another context
    /// is not affected.
    pub fn snapshotRoom(self: *const Store, opener: u32, pending: u32) bool {
        return @as(u64, self.snapshotsOf(opener)) + pending < self.snapshot_limit;
    }

    /// Open a descriptor on `fd` and return its number. A snapshot descriptor
    /// (one holding a buffer) is charged to `fd.opener`; the caller checked
    /// `snapshotRoom`, counting that opener's renders in flight, before
    /// rendering. Numbers increase and skip live ones, so a closed number is
    /// not handed out again while any other is open under it.
    pub fn openFd(self: *Store, fd: Fd) error{OutOfMemory}!i32 {
        if (fd.buffer >= 0) try self.per_opener.ensureUnusedCapacity(self.alloc, 1);
        while (self.fds.contains(self.next_fd)) self.advanceFd();
        const id = self.next_fd;
        try self.fds.put(self.alloc, id, fd);
        self.advanceFd();
        if (fd.buffer >= 0) {
            self.snapshots += 1;
            const held = self.per_opener.getOrPutAssumeCapacity(fd.opener);
            held.value_ptr.* = if (held.found_existing) held.value_ptr.* + 1 else 1;
        }
        return id;
    }

    /// Give back the place a snapshot descriptor of `opener` held.
    fn uncharge(self: *Store, opener: u32) void {
        self.snapshots -= 1;
        const held = self.per_opener.getPtr(opener) orelse return;
        held.* -= 1;
        if (held.* == 0) _ = self.per_opener.remove(opener);
    }

    fn advanceFd(self: *Store) void {
        self.next_fd = if (self.next_fd == std.math.maxInt(i32)) FD_BASE else self.next_fd + 1;
    }

    pub fn getFd(self: *Store, id: i32) ?*Fd {
        return self.fds.getPtr(id);
    }

    /// Close descriptor `id` and return what it held, for the caller to release
    /// its buffer; null for a number not open.
    pub fn closeFd(self: *Store, id: i32) ?Fd {
        const kv = self.fds.fetchRemove(id) orelse return null;
        if (kv.value.buffer >= 0) self.uncharge(kv.value.opener);
        return kv.value;
    }

    /// Mark every descriptor open on a stream of `owner` orphaned, as its
    /// owner has ended. Returns how many were.
    pub fn orphanStreams(self: *Store, owner: i32) usize {
        var n: usize = 0;
        var it = self.fds.valueIterator();
        while (it.next()) |fd| {
            if (fd.owner == owner and !fd.orphaned) {
                fd.orphaned = true;
                n += 1;
            }
        }
        return n;
    }

    /// Close every descriptor, handing each snapshot's buffer to `release`.
    /// Returns how many were closed.
    pub fn closeAllFds(self: *Store, release: *const fn (i32) void) usize {
        var it = self.fds.valueIterator();
        while (it.next()) |fd| {
            if (fd.buffer >= 0) release(fd.buffer);
        }
        const n = self.fds.count();
        self.fds.clearRetainingCapacity();
        self.per_opener.clearRetainingCapacity();
        self.snapshots = 0;
        return n;
    }
};

//! Host unit tests for sysfs's tree and bookkeeping
//! (src/drivers/fs/sysfs/fs_sysfs_store.zig).
//!
//! The store depends on nothing but an allocator, so these run it whole on the
//! host with std.testing.allocator, which also fails a case that leaks a node,
//! a name or a token entry. The entitlement check is the one seam: a test
//! checker decides each path, which is what fs_sysfs.zig does with the process
//! manager's answers.
const std = @import("std");
const store = @import("fs_sysfs_store");

const Store = store.Store;
const OWNER_A: i32 = 41;
const OWNER_B: i32 = 42;
const EP_A: i32 = 141;
const EP_B: i32 = 142;

/// A checker that allows every path under `allow` and refuses the rest, or
/// answers `unresolved` naming `pending` when that is set.
const TestChecker = struct {
    allow: []const u8 = "",
    pending: ?[]const u8 = null,
    seen: u32 = 0,

    fn check(ctx: *anyopaque, path: []const u8) store.Verdict {
        const self: *TestChecker = @ptrCast(@alignCast(ctx));
        self.seen += 1;
        if (self.pending) |name| return .{ .unresolved = name };
        if (std.mem.startsWith(u8, path, self.allow)) return .allowed;
        return .refused;
    }

    fn checker(self: *TestChecker) store.Checker {
        return .{ .ctx = self, .check = check };
    }
};

/// Builds a registration descriptor in memory, as an owner writes one into its
/// transfer buffer.
const Desc = struct {
    buf: [4096]u8 = undefined,
    len: usize = @sizeOf(store.RegisterHeader),
    count: u32 = 0,
    version: u32 = store.REGISTER_VERSION,

    fn add(self: *Desc, parent: u64, token: u64, kind: u8, name: []const u8, target: []const u8) *Desc {
        return self.addFull(parent, token, kind, 0, name, target);
    }

    fn addFull(self: *Desc, parent: u64, token: u64, kind: u8, flags: u8, name: []const u8, target: []const u8) *Desc {
        const head = store.EntryHeader{
            .parent_token = parent,
            .token = token,
            .kind = kind,
            .flags = flags,
            .name_len = @intCast(name.len),
            .target_len = @intCast(target.len),
            .reserved = 0,
        };
        @memcpy(self.buf[self.len..][0..@sizeOf(store.EntryHeader)], std.mem.asBytes(&head));
        self.len += @sizeOf(store.EntryHeader);
        @memcpy(self.buf[self.len..][0..name.len], name);
        self.len += name.len;
        @memcpy(self.buf[self.len..][0..target.len], target);
        self.len += target.len;
        self.count += 1;
        return self;
    }

    fn bytes(self: *Desc) []const u8 {
        const head = store.RegisterHeader{ .version = self.version, .count = self.count };
        @memcpy(self.buf[0..@sizeOf(store.RegisterHeader)], std.mem.asBytes(&head));
        return self.buf[0..self.len];
    }
};

const DIR: u8 = 1;
const LEAF: u8 = 2;
const LINK: u8 = 3;
const LISTED: u8 = 4;
const STREAM: u8 = 5;

fn register(s: *Store, owner: i32, ep: i32, d: *Desc, c: *TestChecker) Store.Outcome {
    const reader = store.readDescriptor(d.bytes()) catch unreachable;
    return s.register(owner, ep, reader, c.checker());
}

fn newStore() !Store {
    return Store.init(std.testing.allocator, 4);
}

fn expectApplied(outcome: Store.Outcome, count: u32) !void {
    switch (outcome) {
        .applied => |n| try std.testing.expectEqual(count, n),
        else => {
            std.debug.print("outcome: {any}\n", .{outcome});
            return error.TestUnexpectedResult;
        },
    }
}

fn expectRefused(outcome: Store.Outcome, index: u32, why: store.Fail) !void {
    switch (outcome) {
        .refused => |r| {
            try std.testing.expectEqual(index, r.index);
            try std.testing.expectEqual(why, r.why);
        },
        else => {
            std.debug.print("outcome: {any}\n", .{outcome});
            return error.TestUnexpectedResult;
        },
    }
}

// --- the descriptor ----------------------------------------------------------

test "a descriptor of another version, or with no entries, is refused" {
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "");
    d.version = 2;
    try std.testing.expectError(error.BadRequest, store.readDescriptor(d.bytes()));
    var empty = Desc{};
    try std.testing.expectError(error.BadRequest, store.readDescriptor(empty.bytes()));
    try std.testing.expectError(error.BadRequest, store.readDescriptor(&[_]u8{ 1, 0, 0 }));
}

test "an entry that runs past the descriptor is a bad request" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "");
    // Claim a second entry the bytes do not hold.
    d.count += 1;
    try expectRefused(register(&s, OWNER_A, EP_A, &d, &c), 1, .bad_request);
    try std.testing.expect(Store.childNamed(s.root, "test") == null);
}

// --- registration ------------------------------------------------------------

test "a directory and its leaves register in one request, by path and by parent token" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "").add(1, 2, LEAF, "hello", "").add(0, 3, LEAF, "test/world", "");
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 3);

    const dir = Store.childNamed(s.root, "test").?;
    try std.testing.expectEqual(store.Kind.dir, dir.kind);
    try std.testing.expectEqual(@as(usize, 2), dir.children.items.len);
    const hello = s.byToken(OWNER_A, 2).?;
    try std.testing.expectEqualStrings("hello", hello.name);
    try std.testing.expectEqual(EP_A, hello.endpoint);
    try std.testing.expectEqual(dir, s.byToken(OWNER_A, 3).?.parent.?);
    // Tokens are per owner: another owner's token 2 names nothing.
    try std.testing.expect(s.byToken(OWNER_B, 2) == null);
}

test "a request is applied whole or not at all" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    // The third entry names a parent token nobody registered.
    _ = d.add(0, 1, DIR, "test", "").add(1, 2, LEAF, "a", "").add(9, 3, LEAF, "b", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &d, &c), 2, .parent_unknown);
    try std.testing.expect(Store.childNamed(s.root, "test") == null);
    try std.testing.expect(s.byToken(OWNER_A, 1) == null);
    try std.testing.expect(s.byToken(OWNER_A, 2) == null);
}

test "an attach path whose directory does not exist is an unknown parent" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, LEAF, "test/missing/leaf", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &d, &c), 0, .parent_unknown);
}

test "a parent token naming a leaf, or another owner's node, is an unknown parent" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "").add(1, 2, LEAF, "leaf", "");
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 2);

    var under_leaf = Desc{};
    _ = under_leaf.add(2, 3, LEAF, "x", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &under_leaf, &c), 0, .parent_unknown);
    var foreign = Desc{};
    _ = foreign.add(1, 3, LEAF, "x", "");
    try expectRefused(register(&s, OWNER_B, EP_B, &foreign, &c), 0, .parent_unknown);
}

test "a name another node holds at that place is taken" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "").add(1, 2, LEAF, "a", "");
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 2);

    // Another owner, the same path.
    var other = Desc{};
    _ = other.add(0, 7, LEAF, "test/a", "");
    try expectRefused(register(&s, OWNER_B, EP_B, &other, &c), 0, .name_taken);
    // The same owner, the same name under a different token.
    var retoken = Desc{};
    _ = retoken.add(1, 5, LEAF, "a", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &retoken, &c), 0, .name_taken);
}

test "a replay of what the owner already holds is accepted and changes nothing" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "").add(1, 2, LEAF, "a", "").add(1, 3, LINK, "l", "/sys/test/a");
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 3);
    const before = s.byToken(OWNER_A, 2).?;
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 3);
    try std.testing.expectEqual(before, s.byToken(OWNER_A, 2).?);
    try std.testing.expectEqual(@as(usize, 2), Store.childNamed(s.root, "test").?.children.items.len);
}

test "a token already naming another of the owner's nodes is a bad request" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "").add(1, 2, LEAF, "a", "").add(1, 2, LEAF, "b", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &d, &c), 2, .bad_request);
}

test "malformed entries are refused" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    const cases = [_]struct { parent: u64, token: u64, kind: u8, flags: u8, name: []const u8, target: []const u8, why: store.Fail }{
        .{ .parent = 0, .token = 0, .kind = DIR, .flags = 0, .name = "test", .target = "", .why = .bad_request },
        .{ .parent = 0, .token = 1, .kind = 0, .flags = 0, .name = "test", .target = "", .why = .bad_request },
        .{ .parent = 0, .token = 1, .kind = 9, .flags = 0, .name = "test", .target = "", .why = .bad_request },
        .{ .parent = 0, .token = 1, .kind = DIR, .flags = 0, .name = "", .target = "", .why = .bad_request },
        .{ .parent = 0, .token = 1, .kind = DIR, .flags = 0, .name = "test/..", .target = "", .why = .bad_request },
        .{ .parent = 0, .token = 1, .kind = LEAF, .flags = 0, .name = "test", .target = "/x", .why = .bad_request },
        .{ .parent = 0, .token = 1, .kind = LINK, .flags = 0, .name = "test", .target = "", .why = .bad_request },
        // The first version takes no writable node from an owner.
        .{ .parent = 0, .token = 1, .kind = LEAF, .flags = 1, .name = "test", .target = "", .why = .unsupported },
    };
    for (cases) |case| {
        var d = Desc{};
        _ = d.addFull(case.parent, case.token, case.kind, case.flags, case.name, case.target);
        try expectRefused(register(&s, OWNER_A, EP_A, &d, &c), 0, case.why);
    }
    var slash = Desc{};
    _ = slash.add(0, 1, DIR, "test", "").add(1, 2, LEAF, "a/b", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &slash, &c), 1, .bad_request);
    try std.testing.expectEqual(@as(usize, 0), s.root.children.items.len);
}

// --- entitlement -------------------------------------------------------------

test "the longest row covering a path decides who may register there" {
    try std.testing.expectEqualStrings("devmgr.inv", store.entitledHolder("devices/pci/0000:00:03.0").?.service);
    try std.testing.expectEqualStrings("devmgr.inv", store.entitledHolder("devices").?.service);
    try std.testing.expectEqualStrings("vt", store.entitledHolder("devices/char/tty").?.service);
    try std.testing.expectEqualStrings("devmgr.inv", store.entitledHolder("devices/char/ttyS0").?.service);
    try std.testing.expectEqualStrings("supervisor", store.entitledHolder("units/vt").?.service);
    try std.testing.expectEqualStrings("fs.vfs", store.entitledHolder("mounts/0/path").?.service);
    try std.testing.expect(store.entitledHolder("proc/12").? == .process_manager);
    try std.testing.expect(store.entitledHolder("class").? == .process_manager);
    try std.testing.expectEqualStrings("gfx", store.entitledHolder("gfx/pointer").?.service);
    try std.testing.expect(store.entitledHolder("gfxx") == null);
    try std.testing.expectEqualStrings("vt", store.entitledHolder("tty").?.service);
    try std.testing.expectEqualStrings("vt", store.entitledHolder("tty/5/owner").?.service);
    try std.testing.expect(store.entitledHolder("ttyS0") == null);
    // A row covers whole components only, and an uncovered path has no holder.
    try std.testing.expect(store.entitledHolder("unitsx") == null);
    try std.testing.expect(store.entitledHolder("version") == null);
    try std.testing.expect(store.entitledHolder("") == null);
}

test "the checker sees each entry's full path and its refusal undoes the request" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "").add(0, 2, DIR, "units", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &d, &c), 1, .not_entitled);
    try std.testing.expectEqual(@as(u32, 2), c.seen);
    try std.testing.expectEqual(@as(usize, 0), s.root.children.items.len);
}

test "an unresolved entitlement names the service and applies nothing" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .pending = "sysfs.test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "");
    switch (register(&s, OWNER_A, EP_A, &d, &c)) {
        .unresolved => |u| {
            try std.testing.expectEqual(@as(u32, 0), u.index);
            try std.testing.expectEqualStrings("sysfs.test", u.service);
        },
        else => return error.TestUnexpectedResult,
    }
    try std.testing.expectEqual(@as(usize, 0), s.root.children.items.len);
}

// --- removal -----------------------------------------------------------------

test "unregister removes the node and everything below it, another owner's included" {
    var s = try newStore();
    defer s.deinit();
    var c = TestChecker{ .allow = "test" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "").add(1, 2, DIR, "sub", "").add(2, 3, LEAF, "leaf", "");
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 3);
    var other = Desc{};
    _ = other.add(0, 8, LEAF, "test/sub/theirs", "");
    try expectApplied(register(&s, OWNER_B, EP_B, &other, &c), 1);

    try std.testing.expect(s.unregister(OWNER_A, 2));
    try std.testing.expect(s.byToken(OWNER_A, 3) == null);
    try std.testing.expect(s.byToken(OWNER_B, 8) == null);
    try std.testing.expect(s.byToken(OWNER_A, 1) != null);
    try std.testing.expectEqual(@as(usize, 0), Store.childNamed(s.root, "test").?.children.items.len);
    // A token that is gone, or another owner's, unregisters nothing.
    try std.testing.expect(!s.unregister(OWNER_A, 2));
    try std.testing.expect(!s.unregister(OWNER_B, 1));
}

test "a sweep removes every node of the owner and leaves the rest" {
    var s = try newStore();
    defer s.deinit();
    const version = try s.addBuiltin(null, "version", .leaf, .version);
    var c = TestChecker{ .allow = "" };
    var a = Desc{};
    _ = a.add(0, 1, DIR, "test", "").add(1, 2, LEAF, "x", "").add(0, 3, DIR, "units", "");
    try expectApplied(register(&s, OWNER_A, EP_A, &a, &c), 3);
    var b = Desc{};
    _ = b.add(0, 1, DIR, "mounts", "").add(0, 2, LEAF, "test/y", "");
    try expectApplied(register(&s, OWNER_B, EP_B, &b, &c), 2);

    // Every node that went counts once, whichever the sweep met first: A's
    // three and B's test/y below A's directory.
    try std.testing.expectEqual(@as(usize, 4), s.sweep(OWNER_A));
    try std.testing.expect(s.byToken(OWNER_A, 1) == null);
    try std.testing.expect(s.byToken(OWNER_A, 3) == null);
    // B's node under A's directory went with the directory; B's own top-level
    // directory and the built-in node stayed.
    try std.testing.expect(s.byToken(OWNER_B, 2) == null);
    try std.testing.expect(s.byToken(OWNER_B, 1) != null);
    try std.testing.expectEqual(version, Store.childNamed(s.root, "version").?);
    try std.testing.expectEqual(@as(usize, 0), s.sweep(OWNER_A));
}

test "a node built into sysfs cannot be claimed or unregistered" {
    var s = try newStore();
    defer s.deinit();
    _ = try s.addBuiltin(null, "version", .leaf, .version);
    var c = TestChecker{ .allow = "" };
    var d = Desc{};
    _ = d.add(0, 1, LEAF, "version", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &d, &c), 0, .name_taken);
    try std.testing.expect(!s.unregister(store.SELF, 0));
}

fn expectBuiltin(s: *Store, path: []const u8, kind: store.Kind, builtin: store.Builtin) !void {
    switch (s.walk(path, true)) {
        .node => |n| {
            try std.testing.expectEqual(kind, n.kind);
            try std.testing.expectEqual(builtin, n.builtin);
            try std.testing.expectEqual(store.SELF, n.owner);
        },
        else => return error.TestUnexpectedResult,
    }
}

test "the built-in tree holds version and the device streams under devices/char" {
    var s = try newStore();
    defer s.deinit();
    try s.addBuiltins();
    try expectBuiltin(&s, "version", .leaf, .version);
    try expectBuiltin(&s, "devices", .dir, .none);
    try expectBuiltin(&s, "devices/char", .dir, .none);
    try expectBuiltin(&s, "devices/char/null", .stream, .dev_null);
    try expectBuiltin(&s, "devices/char/zero", .stream, .dev_zero);
    try expectBuiltin(&s, "devices/char/urandom", .stream, .dev_urandom);
}

test "an owner attaches below the built-in directories, cannot claim them, and its sweep leaves them" {
    var s = try newStore();
    defer s.deinit();
    try s.addBuiltins();
    var c = TestChecker{ .allow = "devices" };
    var claim = Desc{};
    _ = claim.add(0, 1, DIR, "devices", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &claim, &c), 0, .name_taken);
    var dev = Desc{};
    _ = dev.add(0, 2, LEAF, "devices/char/null", "");
    try expectRefused(register(&s, OWNER_A, EP_A, &dev, &c), 0, .name_taken);
    var d = Desc{};
    _ = d.add(0, 3, DIR, "devices/pci", "")
        .add(3, 4, LEAF, "vendor", "");
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 2);
    try std.testing.expect(s.walk("devices/pci/vendor", true) == .node);
    try std.testing.expectEqual(@as(usize, 2), s.sweep(OWNER_A));
    try expectBuiltin(&s, "devices", .dir, .none);
    try expectBuiltin(&s, "devices/char/urandom", .stream, .dev_urandom);
    try std.testing.expect(s.walk("devices/pci", true) == .missing);
}

test "an owner registers a stream, as vt registers devices/char/tty" {
    var s = try newStore();
    defer s.deinit();
    try s.addBuiltins();
    var c = TestChecker{ .allow = "devices/char/tty" };
    var d = Desc{};
    _ = d.add(0, 7, STREAM, "devices/char/tty", "");
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 1);
    switch (s.walk("devices/char/tty", true)) {
        .node => |n| {
            try std.testing.expectEqual(store.Kind.stream, n.kind);
            try std.testing.expectEqual(store.Builtin.none, n.builtin);
            try std.testing.expectEqual(EP_A, n.endpoint);
            try std.testing.expectEqual(@as(u64, 7), n.token);
        },
        else => return error.TestExpectedEqual,
    }
}

test "an owner's end orphans the descriptors open on its streams and no others" {
    var s = try newStore();
    defer s.deinit();
    const a = try s.openFd(.{ .buffer = -1, .len = 0, .offset = 0, .builtin = .none, .owner = OWNER_A, .endpoint = EP_A, .token = 7, .stream = 1 });
    const b = try s.openFd(.{ .buffer = -1, .len = 0, .offset = 0, .builtin = .none, .owner = OWNER_B, .endpoint = EP_B, .token = 7, .stream = 2 });
    const z = try s.openFd(.{ .buffer = -1, .len = 0, .offset = 0, .builtin = .dev_zero });
    try std.testing.expectEqual(@as(usize, 1), s.orphanStreams(OWNER_A));
    try std.testing.expect(s.getFd(a).?.orphaned);
    try std.testing.expect(!s.getFd(b).?.orphaned);
    try std.testing.expect(!s.getFd(z).?.orphaned);
    // Already orphaned descriptors are not counted again.
    try std.testing.expectEqual(@as(usize, 0), s.orphanStreams(OWNER_A));
    try std.testing.expectEqual(@as(u32, 0), s.snapshots);
}

test "a writable descriptor is recorded as one" {
    var s = try newStore();
    defer s.deinit();
    const fd = try s.openFd(.{ .buffer = -1, .len = 0, .offset = 0, .builtin = .dev_null, .writable = true });
    try std.testing.expect(s.getFd(fd).?.writable);
    try std.testing.expect(s.getFd(fd).?.readable);
    try std.testing.expectEqual(@as(u32, 0), s.snapshots);
    _ = s.closeFd(fd);
}

// --- walking -----------------------------------------------------------------

fn populated() !Store {
    var s = try newStore();
    errdefer s.deinit();
    _ = try s.addBuiltin(null, "version", .leaf, .version);
    var c = TestChecker{ .allow = "" };
    var d = Desc{};
    _ = d.add(0, 1, DIR, "test", "")
        .add(1, 2, LEAF, "hello", "")
        .add(1, 3, LINK, "link", "/sys/version")
        .add(1, 4, LISTED, "listed", "");
    try expectApplied(register(&s, OWNER_A, EP_A, &d, &c), 4);
    return s;
}

test "a walk finds the root, a directory and a leaf" {
    var s = try populated();
    defer s.deinit();
    try std.testing.expectEqual(s.root, s.walk("/", true).node);
    try std.testing.expectEqual(s.byToken(OWNER_A, 1).?, s.walk("/test", true).node);
    try std.testing.expectEqual(s.byToken(OWNER_A, 2).?, s.walk("/test//hello", true).node);
    try std.testing.expectEqual(s.byToken(OWNER_A, 2).?, s.walk("/test/./hello", true).node);
    try std.testing.expectEqual(s.root, s.walk("/test/../..", true).node);
    try std.testing.expect(s.walk("/test/nope", true) == .missing);
    try std.testing.expect(s.walk("/test/hello/x", true) == .not_dir);
}

test "a link is followed as a redirect, or returned itself when final and not followed" {
    var s = try populated();
    defer s.deinit();
    const link = s.byToken(OWNER_A, 3).?;
    const final = s.walk("/test/link", true).link;
    try std.testing.expectEqual(link, final.node);
    try std.testing.expectEqual(@as(usize, "/test/link".len), final.consumed);
    try std.testing.expectEqual(link, s.walk("/test/link", false).node);
    // An intermediate link is a redirect whichever way the final is treated.
    const mid = s.walk("/test/link/more", false).link;
    try std.testing.expectEqual(@as(usize, "/test/link".len), mid.consumed);
}

test "components after a listed directory are left to its owner" {
    var s = try populated();
    defer s.deinit();
    const listed = s.byToken(OWNER_A, 4).?;
    try std.testing.expectEqual(listed, s.walk("/test/listed", true).node);
    const w = s.walk("/test/listed/12/name", true).listed;
    try std.testing.expectEqual(listed, w.node);
    try std.testing.expectEqual(@as(usize, "/test/listed".len), w.consumed);
}

test "pathOf spells a node's path from /sys" {
    var s = try populated();
    defer s.deinit();
    var buf: [store.PATH_MAX]u8 = undefined;
    try std.testing.expectEqualStrings("test/hello", Store.pathOf(s.byToken(OWNER_A, 2).?, &buf).?);
    try std.testing.expectEqualStrings("", Store.pathOf(s.root, &buf).?);
    var tiny: [4]u8 = undefined;
    try std.testing.expect(Store.pathOf(s.byToken(OWNER_A, 2).?, &tiny) == null);
}

// --- descriptors -------------------------------------------------------------

test "snapshot descriptors are bounded per opener, and closing one makes room" {
    var s = try newStore();
    defer s.deinit();
    var ids: [4]i32 = undefined;
    for (&ids, 0..) |*id, i| {
        try std.testing.expect(s.snapshotRoom(0, 0));
        id.* = try s.openFd(.{ .buffer = @intCast(100 + i), .len = 1, .offset = 0, .builtin = .none });
    }
    try std.testing.expect(!s.snapshotRoom(0, 0));
    // A built-in descriptor holds no snapshot and is not bounded by them.
    const builtin_fd = try s.openFd(.{ .buffer = -1, .len = 2, .offset = 0, .builtin = .version });
    try std.testing.expect(!s.snapshotRoom(0, 0));
    try std.testing.expectEqual(@as(i32, 101), s.closeFd(ids[1]).?.buffer);
    try std.testing.expect(s.snapshotRoom(0, 0));
    try std.testing.expect(s.closeFd(ids[1]) == null);
    try std.testing.expectEqual(store.Builtin.version, s.getFd(builtin_fd).?.builtin);
}

test "renders still in flight count against the snapshot bound" {
    var s = try newStore();
    defer s.deinit();
    // Each pending render becomes a snapshot when answered: four in flight
    // fill a bound of four before any descriptor is open.
    try std.testing.expect(s.snapshotRoom(0, 3));
    try std.testing.expect(!s.snapshotRoom(0, 4));
    _ = try s.openFd(.{ .buffer = 100, .len = 1, .offset = 0, .builtin = .none });
    try std.testing.expect(s.snapshotRoom(0, 2));
    try std.testing.expect(!s.snapshotRoom(0, 3));
}

// The per-opener bound (docs/architecture/33-completion-ports.md, the
// "real, per opener" sysfs snapshot row): one context at its limit is refused
// while another still opens, each CLOSE gives its own context's place back,
// and closing every descriptor resets every context.
const CTX_A: u32 = 40;
const CTX_B: u32 = 41;

test "one opener at its snapshot limit does not stop another" {
    var s = try newStore();
    defer s.deinit();
    var a: [4]i32 = undefined;
    for (&a, 0..) |*id, i| {
        try std.testing.expect(s.snapshotRoom(CTX_A, 0));
        id.* = try s.openFd(.{ .buffer = @intCast(100 + i), .len = 1, .offset = 0, .builtin = .none, .opener = CTX_A });
    }
    try std.testing.expect(!s.snapshotRoom(CTX_A, 0));
    try std.testing.expectEqual(@as(u32, 4), s.snapshotsOf(CTX_A));
    // B is not charged for A's snapshots.
    try std.testing.expect(s.snapshotRoom(CTX_B, 0));
    const b = try s.openFd(.{ .buffer = 200, .len = 1, .offset = 0, .builtin = .none, .opener = CTX_B });
    try std.testing.expectEqual(@as(u32, 1), s.snapshotsOf(CTX_B));
    try std.testing.expect(!s.snapshotRoom(CTX_A, 0));
    // B's CLOSE gives back B's place, not A's.
    _ = s.closeFd(b).?;
    try std.testing.expectEqual(@as(u32, 0), s.snapshotsOf(CTX_B));
    try std.testing.expect(!s.snapshotRoom(CTX_A, 0));
    // A's CLOSE gives back A's.
    _ = s.closeFd(a[2]).?;
    try std.testing.expect(s.snapshotRoom(CTX_A, 0));
    try std.testing.expectEqual(@as(u32, 3), s.snapshotsOf(CTX_A));
}

test "renders in flight are charged to their own opener" {
    var s = try newStore();
    defer s.deinit();
    _ = try s.openFd(.{ .buffer = 100, .len = 1, .offset = 0, .builtin = .none, .opener = CTX_A });
    try std.testing.expect(s.snapshotRoom(CTX_A, 2));
    try std.testing.expect(!s.snapshotRoom(CTX_A, 3));
    try std.testing.expect(s.snapshotRoom(CTX_B, 3));
}

test "closing every descriptor resets every opener's count" {
    var s = try newStore();
    defer s.deinit();
    g_released_count = 0;
    for (0..4) |i| {
        _ = try s.openFd(.{ .buffer = @intCast(100 + i), .len = 1, .offset = 0, .builtin = .none, .opener = CTX_A });
    }
    _ = try s.openFd(.{ .buffer = 200, .len = 1, .offset = 0, .builtin = .none, .opener = CTX_B });
    try std.testing.expectEqual(@as(usize, 5), s.closeAllFds(recordRelease));
    try std.testing.expectEqual(@as(u32, 0), s.snapshotsOf(CTX_A));
    try std.testing.expectEqual(@as(u32, 0), s.snapshotsOf(CTX_B));
    try std.testing.expect(s.snapshotRoom(CTX_A, 3));
    try std.testing.expectEqual(@as(u32, 0), s.snapshots);
}

var g_released: [8]i32 = undefined;
var g_released_count: usize = 0;
fn recordRelease(buffer: i32) void {
    g_released[g_released_count] = buffer;
    g_released_count += 1;
}

test "closing every descriptor releases each snapshot once and restores the bound" {
    var s = try newStore();
    defer s.deinit();
    g_released_count = 0;
    _ = try s.openFd(.{ .buffer = 100, .len = 1, .offset = 0, .builtin = .none });
    _ = try s.openFd(.{ .buffer = 101, .len = 1, .offset = 0, .builtin = .none });
    const builtin_fd = try s.openFd(.{ .buffer = -1, .len = 2, .offset = 0, .builtin = .version });
    try std.testing.expectEqual(@as(usize, 3), s.closeAllFds(recordRelease));
    // Only the two snapshots had buffers; the built-in held none.
    try std.testing.expectEqual(@as(usize, 2), g_released_count);
    try std.testing.expectEqual(@as(i32, 201), g_released[0] + g_released[1]);
    try std.testing.expect(s.getFd(builtin_fd) == null);
    try std.testing.expect(s.snapshotRoom(0, 3));
    try std.testing.expectEqual(@as(usize, 0), s.closeAllFds(recordRelease));
}

test "descriptor numbers start above zero and are not reused while open" {
    var s = try newStore();
    defer s.deinit();
    const a = try s.openFd(.{ .buffer = -1, .len = 0, .offset = 0, .builtin = .version });
    try std.testing.expect(a >= store.FD_BASE);
    const b = try s.openFd(.{ .buffer = -1, .len = 0, .offset = 0, .builtin = .version });
    try std.testing.expect(b != a);
    _ = s.closeFd(a);
    const c = try s.openFd(.{ .buffer = -1, .len = 0, .offset = 0, .builtin = .version });
    try std.testing.expect(c != b);
}

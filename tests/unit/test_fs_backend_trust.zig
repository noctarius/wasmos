//! The Zig binding of the fs backend trust unit (src/libc/zig/driver.zig,
//! `trust`) over the C unit itself (src/drivers/fs/common/fs_backend_trust.c),
//! run on the build host. Info's layout is checked against the C record
//! first, since the callbacks read through it; then the rule through the
//! binding: offers deferred while unbound, a BACKEND_INFO held until the bind
//! and judged there, the holder's reserve and the shared pool, the opener,
//! the mount owner, which requests are served, and the holder's hangup. The kernel and the process
//! manager are tests/unit/stubs_fs_backend_trust_zig.c: endpoint 10 is
//! context 5's, 11 context 6's, every other endpoint dead.
const std = @import("std");
const driver = @import("driver");
const trust = driver.trust;

extern fn fsbt_zig_layout(out: *[5]u32) void;
extern fn fsbt_zig_resumes() c_int;
extern fn fsbt_zig_loop() *anyopaque;
extern fn fsbt_zig_not_authorized() i32;

const DEFER: i32 = 1; // WASMOS_SYS_CHAN_DEFER
const NOMEM: i32 = -6; // WASMOS_NOMEM
const NO_ENDPOINT: u32 = 0xFFFFFFFF; // WASMOS_SYS_CHAN_NO_ENDPOINT

const Backend = struct {
    answers: u32 = 0,
    from_holder: u32 = 0,
    contexts: [8]u32 = @splat(0),
    readies: u32 = 0,

    fn answer(user: ?*anyopaque, info: *const trust.Info, from_holder: c_int) callconv(.c) void {
        const self: *Backend = @ptrCast(@alignCast(user.?));
        if (self.answers < self.contexts.len) self.contexts[self.answers] = info.context;
        self.answers += 1;
        if (from_holder != 0) self.from_holder += 1;
    }

    fn ready(user: ?*anyopaque) callconv(.c) void {
        const self: *Backend = @ptrCast(@alignCast(user.?));
        self.readies += 1;
    }
};

const ops = trust.Ops{ .answer_info = Backend.answer, .ready = Backend.ready };

fn ipcInfo(context: u32) trust.Info {
    return .{ .kind = trust.INFO_IPC, .context = context, .msg = .{}, .ref = .{ .index = 0, .generation = 0 } };
}

test "Info is fsbt_info_t" {
    var c: [5]u32 = undefined;
    fsbt_zig_layout(&c);
    try std.testing.expectEqual(@as(usize, c[0]), @sizeOf(trust.Info));
    try std.testing.expectEqual(@as(usize, c[1]), @offsetOf(trust.Info, "kind"));
    try std.testing.expectEqual(@as(usize, c[2]), @offsetOf(trust.Info, "context"));
    try std.testing.expectEqual(@as(usize, c[3]), @offsetOf(trust.Info, "msg"));
    try std.testing.expectEqual(@as(usize, c[4]), @offsetOf(trust.Info, "ref"));
}

test "unbound: offers deferred, BACKEND_INFO held and judged at the bind" {
    var b = Backend{};
    var svc: u8 = 0; // the backend's channel service; the stub only counts resumes
    const t = trust.create(&ops, &b, &svc, 0).?;
    var chans: [8]u8 = undefined;
    try std.testing.expect(!trust.bound(t));
    try std.testing.expectEqual(DEFER, trust.onOpen(t, &chans[0], 5));
    try std.testing.expectEqual(@as(u32, 0), trust.openerOf(t, 5, 77));
    try std.testing.expectEqual(@as(i32, 0), trust.backendInfo(t, &ipcInfo(5)));
    try std.testing.expectEqual(@as(i32, 0), trust.backendInfo(t, &ipcInfo(6)));
    try std.testing.expectEqual(@as(u32, 0), b.answers);

    // A dead endpoint binds nothing.
    trust.bind(t, 55);
    try std.testing.expect(!trust.bound(t));

    const resumes = fsbt_zig_resumes();
    trust.bind(t, 10);
    try std.testing.expect(trust.bound(t));
    try std.testing.expectEqual(@as(u32, 2), b.answers);
    try std.testing.expectEqual(@as(u32, 5), b.contexts[0]);
    try std.testing.expectEqual(@as(u32, 6), b.contexts[1]);
    try std.testing.expectEqual(@as(u32, 1), b.from_holder);
    try std.testing.expectEqual(@as(u32, 1), b.readies);
    try std.testing.expect(trust.ready(t));
    try std.testing.expect(fsbt_zig_resumes() > resumes); // deferred offers re-run
    try std.testing.expect(trust.mayUnmount(t, 5));
    try std.testing.expect(!trust.mayUnmount(t, 6));
    try std.testing.expectEqual(@as(u32, 77), trust.openerOf(t, 5, 77));
    try std.testing.expectEqual(@as(u32, 0), trust.openerOf(t, 6, 77));
}

test "the holder's reserve, the shared pool, and the holder's hangup" {
    var b = Backend{};
    const t = trust.create(&ops, &b, null, trust.RESERVE_DEFAULT).?;
    trust.bind(t, 10);
    var chans: [16]u8 = undefined;
    // The reserve: control, data and one spare.
    try std.testing.expectEqual(@as(u32, 3), trust.RESERVE_DEFAULT);
    for (0..3) |i| try std.testing.expectEqual(@as(i32, 0), trust.onOpen(t, &chans[i], 5));
    try std.testing.expectEqual(NOMEM, trust.onOpen(t, &chans[4], 5));
    try std.testing.expectEqual(@as(i32, 0), trust.onOpen(t, &chans[5], 6));
    try std.testing.expectEqual(@as(i32, 0), trust.onOpen(t, &chans[6], 7));
    try std.testing.expectEqual(NOMEM, trust.onOpen(t, &chans[7], 6));
    trust.onDrop(t, &chans[5]);
    try std.testing.expectEqual(@as(i32, 0), trust.onOpen(t, &chans[7], 6));

    // A new holder (context 6, endpoint 11) waits for the old holder's channels.
    trust.bind(t, 11);
    try std.testing.expectEqual(DEFER, trust.onOpen(t, &chans[8], 6));
    for (0..3) |i| trust.onDrop(t, &chans[i]);
    try std.testing.expectEqual(@as(i32, 0), trust.onOpen(t, &chans[8], 6));

    // A former holder's late hangup changes nothing; the holder's unbinds.
    trust.onHangup(t, NO_ENDPOINT, 5);
    try std.testing.expect(trust.bound(t));
    trust.onHangup(t, NO_ENDPOINT, 6);
    try std.testing.expect(!trust.bound(t));
    try std.testing.expect(!trust.mayUnmount(t, 6));
}

// Part of #690: a backend serves FS requests only to fs-manager. Every request
// but BACKEND_INFO waits while `fs.vfs` is unbound, is served from the
// holder's context and refused from every other.
test "requests are served only from the holder" {
    var b = Backend{};
    const t = trust.create(&ops, &b, null, trust.RESERVE_DEFAULT).?;
    try std.testing.expectEqual(DEFER, trust.mayServe(t, 5));
    try std.testing.expectEqual(DEFER, trust.mayServe(t, 6));
    const NOT_AUTHORIZED = fsbt_zig_not_authorized();
    trust.bind(t, 10);
    try std.testing.expectEqual(@as(i32, 0), trust.mayServe(t, 5));
    try std.testing.expectEqual(NOT_AUTHORIZED, trust.mayServe(t, 6));
    trust.bind(t, 11);
    try std.testing.expectEqual(NOT_AUTHORIZED, trust.mayServe(t, 5));
    try std.testing.expectEqual(@as(i32, 0), trust.mayServe(t, 6));
    trust.onHangup(t, NO_ENDPOINT, 6);
    try std.testing.expectEqual(DEFER, trust.mayServe(t, 6));
}

test "the watch form starts on the loop" {
    var b = Backend{};
    const t = trust.create(&ops, &b, null, 0).?;
    try std.testing.expectEqual(@as(i32, 0), trust.watchStart(t, fsbt_zig_loop(), 3));
}

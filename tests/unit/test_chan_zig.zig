//! The service side of the Zig channel binding (src/libc/zig/chan.zig),
//! run on the build host: the C library (src/libsys/common/chan.c) serves a
//! channel through the binding's records and callbacks, over the simulated
//! kernel of tests/unit/chan_sim.c, to a C client in tests/unit/stubs_chan_zig.c.
//! The records' layouts are checked against the C ones first, since every
//! other case reads through them.
const std = @import("std");
const chan = @import("chan");

extern fn chan_zig_setup() i32;
extern fn chan_zig_kops() *const chan.Kops;
extern fn chan_zig_service_k() ?*anyopaque;
extern fn chan_zig_open(protocol: u32) i32;
extern fn chan_zig_open_status() i32;
extern fn chan_zig_submit(opcode: u32, payload: [*]const u8, length: u32, result_max: u32) i32;
extern fn chan_zig_result(status: *i32, reply0: *u32, out: [*]u8, cap: u32, len: *u32) c_int;
extern fn chan_zig_client_turn() void;
extern fn chan_zig_service_msg(out: *chan.Msg) c_int;
extern fn chan_zig_layout(out: *[12]u32) void;

const PROTO: u32 = 0x5A16;
const OP_UPPER: u32 = 7;

/// The service under test: it answers OP_UPPER with its payload upper-cased,
/// written through resultWrite, and reply[0] = the payload's length; while
/// `defer_next` is set it answers DEFER instead, once.
const TestService = struct {
    svc: chan.Service = .{},
    opened: u32 = 0,
    taken: u32 = 0,
    deferred: u32 = 0,
    defer_next: bool = false,
    tag: u8 = 0,

    fn onOpen(svc: *chan.Service, ch: *chan.SvcChan, context: u32, user: ?*anyopaque) callconv(.c) i32 {
        _ = svc;
        _ = context;
        const self: *TestService = @ptrCast(@alignCast(user.?));
        self.opened += 1;
        ch.user = &self.tag;
        return 0;
    }

    fn onRequest(svc: *chan.Service, req: *const chan.Req, user: ?*anyopaque) callconv(.c) i32 {
        const self: *TestService = @ptrCast(@alignCast(user.?));
        if (self.defer_next) {
            self.defer_next = false;
            self.deferred += 1;
            return chan.DEFER;
        }
        self.taken += 1;
        if (req.chan.user != @as(?*anyopaque, &self.tag)) return -1;
        var upper: [64]u8 = undefined;
        const src = req.bytes();
        for (src, 0..) |c, i| upper[i] = std.ascii.toUpper(c);
        _ = svc.resultWrite(req.ref, 0, upper[0..src.len]);
        const reply = [4]u32{ @intCast(src.len), 0, 0, 0 };
        _ = svc.complete(req.ref, 0, &reply, null);
        return 0;
    }

    const ops = chan.ServiceOps{ .on_open = onOpen, .on_request = onRequest };

    fn turn(self: *TestService) void {
        var m: chan.Msg = undefined;
        while (chan_zig_service_msg(&m) != 0) _ = self.svc.onMessage(&m);
        self.svc.poll();
    }
};

fn pump(t: *TestService) void {
    var i: usize = 0;
    while (i < 8) : (i += 1) {
        t.turn();
        chan_zig_client_turn();
    }
}

fn start(t: *TestService) !void {
    try std.testing.expectEqual(@as(i32, 0), chan_zig_setup());
    const limits = chan.Limits{ .protocol = PROTO };
    try std.testing.expectEqual(@as(i32, 0), t.svc.initOps(chan_zig_kops(), chan_zig_service_k(), &limits, &TestService.ops, t));
    try std.testing.expectEqual(@as(i32, 0), chan_zig_open(PROTO));
    pump(t);
    try std.testing.expectEqual(@as(i32, 0), chan_zig_open_status());
    try std.testing.expectEqual(@as(u32, 1), t.opened);
}

const Result = struct { calls: c_int, status: i32, reply0: u32, data: [64]u8, len: u32 };

fn result() Result {
    var r: Result = undefined;
    r.calls = chan_zig_result(&r.status, &r.reply0, &r.data, r.data.len, &r.len);
    return r;
}

test "the binding's records have the C layout" {
    var c: [12]u32 = undefined;
    chan_zig_layout(&c);
    try std.testing.expectEqual(c[0], @sizeOf(chan.Service));
    try std.testing.expectEqual(c[1], @offsetOf(chan.Service, "user"));
    try std.testing.expectEqual(c[2], @offsetOf(chan.Service, "resume_owed"));
    try std.testing.expectEqual(c[3], @sizeOf(chan.SvcChan));
    try std.testing.expectEqual(c[4], @offsetOf(chan.SvcChan, "user"));
    try std.testing.expectEqual(c[5], @offsetOf(chan.SvcChan, "cq"));
    try std.testing.expectEqual(c[6], @sizeOf(chan.Req));
    try std.testing.expectEqual(c[7], @offsetOf(chan.Req, "chan"));
    try std.testing.expectEqual(c[8], @sizeOf(chan.Limits));
    try std.testing.expectEqual(c[9], @sizeOf(chan.ServiceOps));
    try std.testing.expectEqual(c[10], @sizeOf(chan.ResultTarget));
    try std.testing.expectEqual(c[11], @sizeOf(chan.Msg));
}

test "a request round-trips through a Zig service" {
    var t = TestService{};
    try start(&t);
    const payload = "hello";
    try std.testing.expectEqual(@as(i32, 0), chan_zig_submit(OP_UPPER, payload, payload.len, 16));
    pump(&t);
    const r = result();
    try std.testing.expectEqual(@as(c_int, 1), r.calls);
    try std.testing.expectEqual(@as(i32, 0), r.status);
    try std.testing.expectEqual(@as(u32, payload.len), r.reply0);
    try std.testing.expectEqualStrings("HELLO", r.data[0..r.len]);
    try std.testing.expectEqual(@as(u32, 1), t.taken);
}

test "a DEFER leaves the request in the SQ for the scan after the resume" {
    var t = TestService{};
    try start(&t);
    t.defer_next = true;
    const payload = "later";
    try std.testing.expectEqual(@as(i32, 0), chan_zig_submit(OP_UPPER, payload, payload.len, 16));
    t.turn(); // the scan the client's ring starts
    chan_zig_client_turn();
    try std.testing.expectEqual(@as(u32, 1), t.deferred);
    try std.testing.expectEqual(@as(u32, 0), t.taken);
    try std.testing.expectEqual(@as(c_int, 0), result().calls);
    t.svc.resumeServe(); // rings the service's doorbell: the next scan takes it afresh
    pump(&t);
    const r = result();
    try std.testing.expectEqual(@as(c_int, 1), r.calls);
    try std.testing.expectEqualStrings("LATER", r.data[0..r.len]);
    try std.testing.expectEqual(@as(u32, 1), t.taken);
}

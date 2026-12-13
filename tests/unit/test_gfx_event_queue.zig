//! Host unit suite for the compositor's outbound event queue
//! (src/services/gfx_compositor/event_queue.zig).
const std = @import("std");
const eq = @import("event_queue");

const KEY: u32 = 7;
const RESIZE: u32 = 3;

/// A set of client mailboxes: records what each endpoint was sent, and
/// answers `.full` for the endpoints in `full` and `.failed` for those in
/// `gone`.
const Mailboxes = struct {
    full: []const u32 = &.{},
    gone: []const u32 = &.{},
    sent: [64]eq.Event = undefined,
    n: usize = 0,
    attempts: usize = 0,

    fn send(self: *Mailboxes, ev: eq.Event) eq.SendResult {
        self.attempts += 1;
        for (self.full) |e| if (e == ev.endpoint) return .full;
        for (self.gone) |e| if (e == ev.endpoint) return .failed;
        self.sent[self.n] = ev;
        self.n += 1;
        return .sent;
    }

    fn sentTo(self: *const Mailboxes, endpoint: u32, out: []eq.Event) usize {
        var k: usize = 0;
        for (self.sent[0..self.n]) |ev| {
            if (ev.endpoint != endpoint) continue;
            out[k] = ev;
            k += 1;
        }
        return k;
    }
};

fn event(endpoint: u32, event_type: u32, arg1: u32) eq.Event {
    return .{ .endpoint = endpoint, .event_type = event_type, .arg1 = arg1, .window_id = endpoint };
}

test "events are delivered oldest first and the queue is left empty" {
    var q: eq.Queue(8) = .{};
    q.push(event(10, KEY, 1));
    q.push(event(11, KEY, 2));
    q.push(event(10, KEY, 3));
    var mb: Mailboxes = .{};
    _ = q.flush(&mb, Mailboxes.send);
    try std.testing.expectEqual(@as(usize, 3), mb.n);
    try std.testing.expectEqual(@as(u32, 1), mb.sent[0].arg1);
    try std.testing.expectEqual(@as(u32, 2), mb.sent[1].arg1);
    try std.testing.expectEqual(@as(u32, 3), mb.sent[2].arg1);
    try std.testing.expect(q.isEmpty());
}

test "a client whose mailbox is full does not hold up another client's events" {
    // Regression: #596 -- the compositor's flush stopped at the first event
    // whose mailbox was full and kept every event behind it queued, so a
    // client that was not draining its mailbox (a window owner busy
    // elsewhere) held every other client's events: the workbench's
    // system-modal question never heard the Enter or Esc that answers it.
    var q: eq.Queue(16) = .{};
    const stuck: u32 = 20;
    const workbench: u32 = 30;
    q.push(event(stuck, RESIZE, 1));
    q.push(event(stuck, RESIZE, 2));
    q.push(event(workbench, KEY, 0x01)); // Esc
    var mb: Mailboxes = .{ .full = &.{stuck} };
    const flushed = q.flush(&mb, Mailboxes.send);

    var got: [4]eq.Event = undefined;
    try std.testing.expectEqual(@as(usize, 1), mb.sentTo(workbench, &got));
    try std.testing.expectEqual(@as(u32, 0x01), got[0].arg1);
    try std.testing.expectEqual(@as(usize, 2), flushed.held);
    try std.testing.expectEqual(stuck, flushed.first_held_endpoint);
}

test "a held client's events stay queued and arrive in order once it drains" {
    var q: eq.Queue(16) = .{};
    q.push(event(20, RESIZE, 1));
    q.push(event(30, KEY, 9));
    q.push(event(20, RESIZE, 2));
    q.push(event(20, RESIZE, 3));
    var busy: Mailboxes = .{ .full = &.{20} };
    _ = q.flush(&busy, Mailboxes.send);
    // One attempt for the full endpoint, then its later events are held
    // without being tried again in the same flush.
    try std.testing.expectEqual(@as(usize, 2), busy.attempts);

    // The client pushed later, while held, still comes after its earlier ones.
    q.push(event(20, RESIZE, 4));
    var drained: Mailboxes = .{};
    _ = q.flush(&drained, Mailboxes.send);
    var got: [8]eq.Event = undefined;
    try std.testing.expectEqual(@as(usize, 4), drained.sentTo(20, &got));
    for (got[0..4], 1..) |e, i| try std.testing.expectEqual(@as(u32, @intCast(i)), e.arg1);
    try std.testing.expectEqual(@as(usize, 0), drained.sentTo(30, &got));
    try std.testing.expect(q.isEmpty());
}

test "an event for a gone endpoint is dropped and the rest are delivered" {
    var q: eq.Queue(8) = .{};
    q.push(event(40, KEY, 1));
    q.push(event(41, KEY, 2));
    var mb: Mailboxes = .{ .gone = &.{40} };
    _ = q.flush(&mb, Mailboxes.send);
    try std.testing.expectEqual(@as(usize, 1), mb.n);
    try std.testing.expectEqual(@as(u32, 41), mb.sent[0].endpoint);
    try std.testing.expect(q.isEmpty());
}

test "held events give their room back: the ring keeps taking new events" {
    // A held client's events stay, but the slots of the events delivered
    // around them are reused, so a ring the size of the held events plus one
    // more client's traffic does not overwrite anything.
    var q: eq.Queue(8) = .{};
    var busy: Mailboxes = .{ .full = &.{20} };
    q.push(event(20, RESIZE, 1));
    q.push(event(20, RESIZE, 2));
    var round: u32 = 0;
    while (round < 10) : (round += 1) {
        q.push(event(30, KEY, round));
        q.push(event(30, KEY, round + 100));
        _ = q.flush(&busy, Mailboxes.send);
    }
    var drained: Mailboxes = .{};
    _ = q.flush(&drained, Mailboxes.send);
    var got: [8]eq.Event = undefined;
    try std.testing.expectEqual(@as(usize, 2), drained.sentTo(20, &got));
    try std.testing.expectEqual(@as(u32, 1), got[0].arg1);
    try std.testing.expectEqual(@as(u32, 2), got[1].arg1);
}

test "held events are packed correctly when the ring has wrapped" {
    // Queue(4) keeps 3 events; the fourth push overwrites the oldest and
    // moves the head off slot 0, so the flush packs across the wrap.
    var q: eq.Queue(4) = .{};
    q.push(event(30, KEY, 0));
    q.push(event(20, RESIZE, 1));
    q.push(event(30, KEY, 2));
    q.push(event(20, RESIZE, 3));
    try std.testing.expect(q.head != 0);
    var busy: Mailboxes = .{ .full = &.{20} };
    const flushed = q.flush(&busy, Mailboxes.send);
    try std.testing.expectEqual(@as(usize, 2), flushed.held);
    try std.testing.expectEqual(@as(usize, 1), busy.n);
    try std.testing.expectEqual(@as(u32, 2), busy.sent[0].arg1);

    q.push(event(20, RESIZE, 4));
    var drained: Mailboxes = .{};
    _ = q.flush(&drained, Mailboxes.send);
    try std.testing.expectEqual(@as(usize, 3), drained.n);
    for (drained.sent[0..3], [_]u32{ 1, 3, 4 }) |e, want| try std.testing.expectEqual(want, e.arg1);
    try std.testing.expect(q.isEmpty());
}

test "a full ring overwrites its oldest event" {
    var q: eq.Queue(4) = .{};
    q.push(event(10, KEY, 1));
    q.push(event(10, KEY, 2));
    q.push(event(10, KEY, 3));
    q.push(event(10, KEY, 4));
    var mb: Mailboxes = .{};
    _ = q.flush(&mb, Mailboxes.send);
    try std.testing.expectEqual(@as(usize, 3), mb.n);
    try std.testing.expectEqual(@as(u32, 2), mb.sent[0].arg1);
    try std.testing.expectEqual(@as(u32, 4), mb.sent[2].arg1);
}

test "dropIf removes only the matching events" {
    var q: eq.Queue(8) = .{};
    q.push(event(10, RESIZE, 1));
    q.push(event(10, KEY, 2));
    q.push(event(11, RESIZE, 3));
    q.dropIf(@as(u32, 10), struct {
        fn f(endpoint: u32, e: eq.Event) bool {
            return e.endpoint == endpoint and e.event_type == RESIZE;
        }
    }.f);
    var mb: Mailboxes = .{};
    _ = q.flush(&mb, Mailboxes.send);
    try std.testing.expectEqual(@as(usize, 2), mb.n);
    try std.testing.expectEqual(@as(u32, 2), mb.sent[0].arg1);
    try std.testing.expectEqual(@as(u32, 3), mb.sent[1].arg1);
}

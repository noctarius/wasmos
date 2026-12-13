//! Host unit suite for the compositor's per-client event queues
//! (src/services/gfx_compositor/event_queue.zig).
const std = @import("std");
const eq = @import("event_queue");

const KEY: u32 = 3;
const POINTER: u32 = 4;
const RESIZE: u32 = 6;
const RENOTIFY: u32 = 100;
const motion = eq.sameMotion(POINTER);

/// A GFX_EVENT_POINTER payload: content-local x/y and the buttons held.
fn pointer(x: u32, y: u32, buttons: u32) u32 {
    return x | (y << 12) | (buttons << 24);
}

fn event(window_id: u32, event_type: u32, arg1: u32) eq.Event {
    return .{ .window_id = window_id, .event_type = event_type, .arg1 = arg1 };
}

/// Records which endpoints were notified; endpoints in `full` refuse.
const Notifier = struct {
    full: []const u32 = &.{},
    told: [16]u32 = undefined,
    n: usize = 0,

    fn notify(self: *Notifier, endpoint: u32) bool {
        for (self.full) |e| if (e == endpoint) return false;
        self.told[self.n] = endpoint;
        self.n += 1;
        return true;
    }
};

test "a queue hands events back oldest first and drops its oldest when full" {
    var q: eq.Queue(3) = .{};
    q.push(event(1, KEY, 1));
    q.push(event(1, KEY, 2));
    q.push(event(1, KEY, 3));
    q.push(event(1, KEY, 4));
    var out: [4]eq.Event = undefined;
    try std.testing.expectEqual(@as(usize, 3), q.take(&out));
    try std.testing.expectEqual(@as(u32, 2), out[0].arg1);
    try std.testing.expectEqual(@as(u32, 4), out[2].arg1);
    try std.testing.expectEqual(@as(usize, 0), q.len);
}

test "a client that never fetches does not hold up or displace another client's events" {
    // Regression: #596 -- the compositor pushed every client's events from one
    // shared ring and stopped at the first full mailbox, so a client that was
    // not draining held every other client's events: the workbench's
    // system-modal question never heard the Enter or Esc that answers it. Each
    // endpoint has a queue of its own and pulls it.
    var c: eq.Clients(4, 4) = .{};
    const stuck: u32 = 20;
    const workbench: u32 = 30;
    var i: u32 = 0;
    while (i < 10) : (i += 1) try std.testing.expect(c.post(stuck, event(7, RESIZE, i), eq.never));
    try std.testing.expect(c.post(workbench, event(9, KEY, 0x01), eq.never));
    var n: Notifier = .{ .full = &.{stuck} };
    c.notifyPending(&n, 0, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 1), n.n);
    try std.testing.expectEqual(workbench, n.told[0]);

    var out: [4]eq.Event = undefined;
    const got = c.fetch(workbench, &out);
    try std.testing.expectEqual(@as(usize, 1), got.written);
    try std.testing.expectEqual(@as(usize, 0), got.remaining);
    try std.testing.expectEqual(@as(u32, KEY), out[0].event_type);
    try std.testing.expectEqual(@as(u32, 0x01), out[0].arg1);
    // The stuck client's overflow cost it only its own oldest events.
    const rest = c.fetch(stuck, &out);
    try std.testing.expectEqual(@as(usize, 4), rest.written);
    try std.testing.expectEqual(@as(u32, 6), out[0].arg1);
    try std.testing.expectEqual(@as(u32, 9), out[3].arg1);
}

test "an endpoint is notified once until it fetches its queue empty" {
    var c: eq.Clients(4, 8) = .{};
    _ = c.post(10, event(1, KEY, 1), eq.never);
    var n: Notifier = .{};
    c.notifyPending(&n, 0, RENOTIFY, Notifier.notify);
    _ = c.post(10, event(1, KEY, 2), eq.never);
    c.notifyPending(&n, 0, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 1), n.n);

    // A partial fetch leaves the notification spent: the reply's remaining
    // count is what sends the client back for more.
    var one: [1]eq.Event = undefined;
    const first = c.fetch(10, &one);
    try std.testing.expectEqual(@as(usize, 1), first.remaining);
    c.notifyPending(&n, 0, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 1), n.n);

    const second = c.fetch(10, &one);
    try std.testing.expectEqual(@as(usize, 0), second.remaining);
    _ = c.post(10, event(1, KEY, 3), eq.never);
    c.notifyPending(&n, 0, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 2), n.n);
}

test "a refused notification is tried again" {
    var c: eq.Clients(4, 8) = .{};
    _ = c.post(10, event(1, KEY, 1), eq.never);
    var busy: Notifier = .{ .full = &.{10} };
    c.notifyPending(&busy, 0, RENOTIFY, Notifier.notify);
    var ok: Notifier = .{};
    c.notifyPending(&ok, 0, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 1), ok.n);
}

test "pointer motion for the same window keeps only the latest position" {
    var c: eq.Clients(4, 8) = .{};
    _ = c.post(10, .{ .window_id = 1, .event_type = POINTER, .arg1 = 1, .arg2 = pointer(1, 1, 0) }, motion);
    _ = c.post(10, .{ .window_id = 1, .event_type = POINTER, .arg1 = 1, .arg2 = pointer(2, 1, 0) }, motion);
    _ = c.post(10, .{ .window_id = 2, .event_type = POINTER, .arg1 = 2, .arg2 = pointer(3, 1, 0) }, motion);
    _ = c.post(10, .{ .window_id = 2, .event_type = POINTER, .arg1 = 2, .arg2 = pointer(4, 1, 0) }, motion);
    _ = c.post(10, event(2, KEY, 5), eq.never);
    _ = c.post(10, .{ .window_id = 2, .event_type = POINTER, .arg1 = 2, .arg2 = pointer(5, 1, 0) }, motion);
    var out: [8]eq.Event = undefined;
    const got = c.fetch(10, &out);
    try std.testing.expectEqual(@as(usize, 4), got.written);
    try std.testing.expectEqual(pointer(2, 1, 0), out[0].arg2);
    try std.testing.expectEqual(pointer(4, 1, 0), out[1].arg2);
    try std.testing.expectEqual(@as(u32, KEY), out[2].event_type);
    try std.testing.expectEqual(pointer(5, 1, 0), out[3].arg2);
}

test "a press and its release survive coalescing" {
    // A press and its release are pointer events too: coalescing by window
    // alone let the release replace a press the client had not fetched yet,
    // and the click was lost.
    var c: eq.Clients(4, 8) = .{};
    _ = c.post(10, .{ .window_id = 1, .event_type = POINTER, .arg1 = 1, .arg2 = pointer(5, 5, 0) }, motion);
    _ = c.post(10, .{ .window_id = 1, .event_type = POINTER, .arg1 = 1, .arg2 = pointer(5, 5, 1) }, motion);
    _ = c.post(10, .{ .window_id = 1, .event_type = POINTER, .arg1 = 1, .arg2 = pointer(6, 5, 1) }, motion);
    _ = c.post(10, .{ .window_id = 1, .event_type = POINTER, .arg1 = 1, .arg2 = pointer(6, 5, 0) }, motion);
    // The motion with the button held merges into the press (the buttons are
    // the same); every change of the buttons stays its own event.
    var out: [8]eq.Event = undefined;
    const got = c.fetch(10, &out);
    try std.testing.expectEqual(@as(usize, 3), got.written);
    try std.testing.expectEqual(@as(u32, 0), out[0].arg2 >> 24);
    try std.testing.expectEqual(pointer(6, 5, 1), out[1].arg2);
    try std.testing.expectEqual(pointer(6, 5, 0), out[2].arg2);
}

test "an endpoint that was told but never fetched is told again" {
    // A client that lost its notification or its fetch (a full mailbox, a
    // refused fetch) would otherwise never hear of its events again.
    var c: eq.Clients(4, 8) = .{};
    _ = c.post(10, event(1, KEY, 1), eq.never);
    var n: Notifier = .{};
    c.notifyPending(&n, 1000, RENOTIFY, Notifier.notify);
    c.notifyPending(&n, 1000 + RENOTIFY - 1, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 1), n.n);
    c.notifyPending(&n, 1000 + RENOTIFY, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 2), n.n);
    // The clock wraps.
    var w: eq.Clients(4, 8) = .{};
    _ = w.post(11, event(1, KEY, 1), eq.never);
    var m: Notifier = .{};
    w.notifyPending(&m, 0xFFFF_FFF0, RENOTIFY, Notifier.notify);
    w.notifyPending(&m, 0x10, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 1), m.n);
    w.notifyPending(&m, 0xFFFF_FFF0 +% RENOTIFY, RENOTIFY, Notifier.notify);
    try std.testing.expectEqual(@as(usize, 2), m.n);
}

test "a fetch for an endpoint with nothing queued writes nothing" {
    var c: eq.Clients(2, 4) = .{};
    var out: [2]eq.Event = undefined;
    const got = c.fetch(10, &out);
    try std.testing.expectEqual(@as(usize, 0), got.written);
    try std.testing.expectEqual(@as(usize, 0), got.remaining);
}

test "slots are reused once a queue is empty, and refused while all are held" {
    var c: eq.Clients(2, 4) = .{};
    try std.testing.expect(c.post(10, event(1, KEY, 1), eq.never));
    try std.testing.expect(c.post(11, event(2, KEY, 2), eq.never));
    try std.testing.expect(!c.post(12, event(3, KEY, 3), eq.never));
    var out: [4]eq.Event = undefined;
    _ = c.fetch(10, &out);
    try std.testing.expect(c.post(12, event(3, KEY, 3), eq.never));
}

test "dropIf removes only the matching events and frees emptied slots" {
    var c: eq.Clients(4, 8) = .{};
    _ = c.post(10, event(1, RESIZE, 1), eq.never);
    _ = c.post(10, event(1, KEY, 2), eq.never);
    _ = c.post(10, event(2, RESIZE, 3), eq.never);
    _ = c.post(11, event(5, KEY, 4), eq.never);
    c.dropIf(@as(u32, 1), struct {
        fn f(window_id: u32, endpoint: u32, e: eq.Event) bool {
            _ = endpoint;
            return e.window_id == window_id and e.event_type == RESIZE;
        }
    }.f);
    c.dropIf({}, struct {
        fn f(_: void, endpoint: u32, e: eq.Event) bool {
            _ = e;
            return endpoint == 11;
        }
    }.f);
    try std.testing.expect(c.find(11) == null);
    var out: [8]eq.Event = undefined;
    const got = c.fetch(10, &out);
    try std.testing.expectEqual(@as(usize, 2), got.written);
    try std.testing.expectEqual(@as(u32, 2), out[0].arg1);
    try std.testing.expectEqual(@as(u32, 3), out[1].arg1);
}

test "a queue keeps order across its wrap" {
    var q: eq.Queue(4) = .{};
    var out: [4]eq.Event = undefined;
    q.push(event(1, KEY, 1));
    q.push(event(1, KEY, 2));
    q.push(event(1, KEY, 3));
    _ = q.take(out[0..2]);
    q.push(event(1, KEY, 4));
    q.push(event(1, KEY, 5));
    q.push(event(1, KEY, 6));
    q.dropIf({}, struct {
        fn f(_: void, e: eq.Event) bool {
            return e.arg1 == 4;
        }
    }.f);
    try std.testing.expectEqual(@as(usize, 3), q.take(&out));
    try std.testing.expectEqual(@as(u32, 3), out[0].arg1);
    try std.testing.expectEqual(@as(u32, 5), out[1].arg1);
    try std.testing.expectEqual(@as(u32, 6), out[2].arg1);
}

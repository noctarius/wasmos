//! event_queue.zig — the compositor's outbound event queue.
//!
//! One ring shared by every client, holding the events the compositor owes
//! them (input, focus, resize, close) until flush() delivers each to its
//! owner endpoint as GFX_IPC_PUSH_EVENT. Pure data structure: the send itself
//! is the caller's, so the host unit suite runs the code the compositor runs
//! (tests/unit/test_gfx_event_queue.zig).
//!
//! Events for one endpoint are delivered in the order they were pushed. A
//! push into a full ring overwrites the oldest slot: its oldest event, or a
//! slot dropIf emptied, which still counts until the head passes it.

/// No endpoint: an empty slot.
pub const ENDPOINT_NONE: u32 = 0xFFFF_FFFF;

pub const Event = struct {
    endpoint: u32 = ENDPOINT_NONE,
    event_type: u32 = 0,
    arg1: u32 = 0,
    arg2: u32 = 0,
    /// The window the event is for, sent as the message's arg0.
    window_id: u32 = 0,
};

/// What one attempt to deliver an event came to.
pub const SendResult = enum {
    /// Delivered.
    sent,
    /// The endpoint's mailbox is full: worth trying again later.
    full,
    /// Refused for good (the endpoint is gone): the event is dropped.
    failed,
};

/// What a flush left queued.
pub const Flushed = struct {
    /// Events still queued for endpoints whose mailbox was full.
    held: usize = 0,
    /// The endpoint of the oldest held event; ENDPOINT_NONE when none is held.
    first_held_endpoint: u32 = ENDPOINT_NONE,
};

pub fn Queue(comptime capacity: usize) type {
    return struct {
        const Self = @This();

        events: [capacity]Event = @splat(.{}),
        head: usize = 0,
        tail: usize = 0,

        pub fn isEmpty(self: *const Self) bool {
            return self.head == self.tail;
        }

        pub fn push(self: *Self, ev: Event) void {
            const next_tail = (self.tail + 1) % capacity;
            if (next_tail == self.head) {
                self.head = (self.head + 1) % capacity;
            }
            self.events[self.tail] = ev;
            self.tail = next_tail;
        }

        /// Drop every queued event `pred(ctx, event)` holds for.
        pub fn dropIf(self: *Self, ctx: anytype, comptime pred: fn (@TypeOf(ctx), Event) bool) void {
            for (&self.events) |*ev| {
                if (ev.endpoint != ENDPOINT_NONE and pred(ctx, ev.*)) ev.* = .{};
            }
            self.skipEmptyHead();
        }

        /// Deliver the queued events oldest first through `send(ctx, event)`.
        /// An event refused with `.failed` is dropped. An endpoint answering
        /// `.full` is held for the rest of the flush: that event and the
        /// endpoint's later ones stay queued, in order, untried until the next
        /// flush, while every other endpoint's events are still delivered. The
        /// held events are packed together, so the slots of the delivered ones
        /// take new events.
        pub fn flush(self: *Self, ctx: anytype, comptime send: fn (@TypeOf(ctx), Event) SendResult) Flushed {
            var held: [capacity]u32 = undefined;
            var n_held: usize = 0;
            var out: Flushed = .{};
            var w = self.head;
            var r = self.head;
            while (r != self.tail) : (r = (r + 1) % capacity) {
                const ev = self.events[r];
                if (ev.endpoint == ENDPOINT_NONE) continue;
                var keep = false;
                for (held[0..n_held]) |e| {
                    if (e == ev.endpoint) keep = true;
                }
                if (!keep and send(ctx, ev) == .full) {
                    held[n_held] = ev.endpoint;
                    n_held += 1;
                    keep = true;
                }
                if (!keep) continue;
                if (out.held == 0) out.first_held_endpoint = ev.endpoint;
                out.held += 1;
                self.events[w] = ev;
                w = (w + 1) % capacity;
            }
            while (w != self.tail) : (w = (w + 1) % capacity) {
                self.events[w] = .{};
            }
            self.tail = (self.head + out.held) % capacity;
            if (out.held == 0) {
                self.head = 0;
                self.tail = 0;
            }
            return out;
        }

        fn skipEmptyHead(self: *Self) void {
            while (self.head != self.tail and self.events[self.head].endpoint == ENDPOINT_NONE) {
                self.head = (self.head + 1) % capacity;
            }
            if (self.head == self.tail) {
                self.head = 0;
                self.tail = 0;
            }
        }
    };
}

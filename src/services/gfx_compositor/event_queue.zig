//! event_queue.zig — the window events the compositor owes its clients.
//!
//! Each client endpoint has a queue of its own. Posting an event appends it to
//! the endpoint's queue; the endpoint is told once that it has events
//! (GFX_IPC_EVENTS_PENDING) and pulls them (GFX_IPC_FETCH_EVENTS) until its
//! queue is empty, which re-arms the notification
//! (docs/architecture/20-graphics-framebuffer-and-compositor.md, "Event
//! Delivery"). Pure data structure: sending is the caller's, so the host unit
//! suite runs the code the compositor runs (tests/unit/test_gfx_event_queue.zig).
//!
//! One client cannot hold up or displace another's events. Events for one
//! endpoint are kept in the order they were posted; a full queue drops that
//! endpoint's oldest event.

/// No endpoint: a free client slot.
pub const ENDPOINT_NONE: u32 = 0xFFFF_FFFF;

/// One queued event, laid out as gfx_event_record_t (gfx_ipc.h), the record
/// GFX_IPC_FETCH_EVENTS writes.
pub const Event = extern struct {
    window_id: u32 = 0,
    event_type: u32 = 0,
    arg1: u32 = 0,
    arg2: u32 = 0,
};

/// A ring of at most `capacity` events, oldest first.
pub fn Queue(comptime capacity: usize) type {
    return struct {
        const Self = @This();

        events: [capacity]Event = undefined,
        head: usize = 0,
        len: usize = 0,

        /// Append `ev`; a full queue drops its oldest event first.
        pub fn push(self: *Self, ev: Event) void {
            if (self.len == capacity) {
                self.head = (self.head + 1) % capacity;
                self.len -= 1;
            }
            self.events[(self.head + self.len) % capacity] = ev;
            self.len += 1;
        }

        /// The most recently pushed event, if any.
        pub fn newest(self: *Self) ?*Event {
            if (self.len == 0) return null;
            return &self.events[(self.head + self.len - 1) % capacity];
        }

        /// Move up to `out.len` of the oldest events into `out`; returns how
        /// many.
        pub fn take(self: *Self, out: []Event) usize {
            const n = @min(out.len, self.len);
            for (out[0..n]) |*o| {
                o.* = self.events[self.head];
                self.head = (self.head + 1) % capacity;
            }
            self.len -= n;
            if (self.len == 0) self.head = 0;
            return n;
        }

        /// Remove every event `pred(ctx, event)` holds for, keeping the order
        /// of the rest.
        pub fn dropIf(self: *Self, ctx: anytype, comptime pred: fn (@TypeOf(ctx), Event) bool) void {
            var kept: usize = 0;
            var i: usize = 0;
            while (i < self.len) : (i += 1) {
                const ev = self.events[(self.head + i) % capacity];
                if (pred(ctx, ev)) continue;
                self.events[(self.head + kept) % capacity] = ev;
                kept += 1;
            }
            self.len = kept;
            if (self.len == 0) self.head = 0;
        }
    };
}

/// What a fetch took from an endpoint's queue.
pub const Fetched = struct {
    /// Events written to the caller's slice.
    written: usize = 0,
    /// Events still queued for the endpoint.
    remaining: usize = 0,
};

/// The per-endpoint queues: at most `max_clients` endpoints with events
/// queued at once, `per_client` events each. A slot is held only while its
/// endpoint has events queued, so an endpoint that goes quiet costs nothing.
pub fn Clients(comptime max_clients: usize, comptime per_client: usize) type {
    return struct {
        const Self = @This();

        pub const Client = struct {
            endpoint: u32 = ENDPOINT_NONE,
            /// A GFX_IPC_EVENTS_PENDING has reached the endpoint and it has
            /// not yet fetched its queue empty.
            notified: bool = false,
            queue: Queue(per_client) = .{},
        };

        slots: [max_clients]Client = @splat(.{}),

        pub fn find(self: *Self, endpoint: u32) ?*Client {
            if (endpoint == ENDPOINT_NONE) return null;
            for (&self.slots) |*s| {
                if (s.endpoint == endpoint) return s;
            }
            return null;
        }

        /// Queue `ev` for `endpoint`. With `coalesce`, an event of the same
        /// type for the same window as the endpoint's newest queued event
        /// replaces it instead of queueing behind it (pointer motion: only the
        /// latest position matters). Returns false when every slot is held by
        /// another endpoint, and the event is not queued.
        pub fn post(self: *Self, endpoint: u32, ev: Event, coalesce: bool) bool {
            if (endpoint == ENDPOINT_NONE) return false;
            const client = self.find(endpoint) orelse self.claim(endpoint) orelse return false;
            if (coalesce) {
                if (client.queue.newest()) |last| {
                    if (last.event_type == ev.event_type and last.window_id == ev.window_id) {
                        last.* = ev;
                        return true;
                    }
                }
            }
            client.queue.push(ev);
            return true;
        }

        /// Move up to `out.len` of `endpoint`'s oldest events into `out`. A
        /// fetch that empties the queue frees the slot, which re-arms the
        /// notification for the endpoint's next event.
        pub fn fetch(self: *Self, endpoint: u32, out: []Event) Fetched {
            const client = self.find(endpoint) orelse return .{};
            const written = client.queue.take(out);
            const remaining = client.queue.len;
            if (remaining == 0) client.* = .{};
            return .{ .written = written, .remaining = remaining };
        }

        /// Tell every endpoint that has events queued and has not been told
        /// yet: `notify(ctx, endpoint)` returns whether the notification was
        /// delivered. One that was not is tried again on the next call.
        pub fn notifyPending(self: *Self, ctx: anytype, comptime notify: fn (@TypeOf(ctx), u32) bool) void {
            for (&self.slots) |*s| {
                if (s.endpoint == ENDPOINT_NONE or s.notified or s.queue.len == 0) continue;
                if (notify(ctx, s.endpoint)) s.notified = true;
            }
        }

        /// Remove every queued event `pred(ctx, endpoint, event)` holds for;
        /// a queue left empty frees its slot.
        pub fn dropIf(self: *Self, ctx: anytype, comptime pred: fn (@TypeOf(ctx), u32, Event) bool) void {
            const Bound = struct {
                ctx: @TypeOf(ctx),
                endpoint: u32,
                fn f(b: @This(), ev: Event) bool {
                    return pred(b.ctx, b.endpoint, ev);
                }
            };
            for (&self.slots) |*s| {
                if (s.endpoint == ENDPOINT_NONE) continue;
                s.queue.dropIf(Bound{ .ctx = ctx, .endpoint = s.endpoint }, Bound.f);
                if (s.queue.len == 0) s.* = .{};
            }
        }

        fn claim(self: *Self, endpoint: u32) ?*Client {
            for (&self.slots) |*s| {
                if (s.endpoint == ENDPOINT_NONE) {
                    s.* = .{ .endpoint = endpoint };
                    return s;
                }
            }
            return null;
        }
    };
}

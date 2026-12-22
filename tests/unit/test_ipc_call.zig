//! `ipc.call` in the Zig binding (src/libc/zig/wasmos.zig), run on the build
//! host against a fake kernel mailbox exported here in place of the IPC host
//! calls it reaches.
//!
//! Regression: 2026-11-26-lang-ipc-call-match -- `call` returned the first
//! message that arrived on the context's managed reply endpoint without
//! checking its request id or source, so a stale reply, or a message with the
//! right id from another endpoint, was handed back as the answer to the
//! request just sent. The C helper (`wasmos_ipc_call`) accepts only a message
//! carrying the request's id AND sent from the endpoint the request went to.
//!
//! The fake server on SERVER answers every request on the caller's reply
//! endpoint with `arg0 + 1`. `arg1` selects what it queues AHEAD of that
//! answer: nothing, a stale reply (another request id), or an impostor (this
//! request id, another source). Every case also checks that `call` consumed the
//! queue, so a message it skipped is not left for the next call.
//!
//! Regression: 2026-11-26-lang-ipc-call-hangup -- `call` never registered
//! `ipc_peer_await` before sending and never recognised WASMOS_IPC_HANGUP, so a
//! server that died before answering left the caller blocked forever: the
//! kernel owes a hangup only to an endpoint the server had sent to, or to one
//! that registered an await (docs/architecture/09-process-and-ipc.md, "Peer
//! Hangup"). The fake's `ipc_peer_await` records the registration and refuses
//! DEAD, an endpoint with no owner, with WASMOS_NOENT; HANGUP_INSTEAD has the
//! server queue a hangup naming itself in place of an answer.
const std = @import("std");
const wasmos = @import("wasmos");

const SERVER: i32 = 5;
const IMPOSTOR: i32 = 6;
const REPLY_ENDPOINT: i32 = 90;
const SCENARIO_CLEAN: i32 = 0;
const SCENARIO_STALE_FIRST: i32 = 1;
const SCENARIO_IMPOSTOR_FIRST: i32 = 2;
const SCENARIO_HANGUP_INSTEAD: i32 = 3;
const DEAD: i32 = 7;
const WASMOS_NOENT: i32 = -4;
const WASMOS_IPC_HANGUP: i32 = 0xFF03;

/// A message as the kernel writes it: eight words in wasmos_ipc_message_t
/// order (src/libc/include/wasmos/api.h), independent of the binding's struct,
/// so a binding that declares the fields in another order fails the cases.
const Message = [8]i32;
const W_TYPE = 0;
const W_REQUEST_ID = 1;
const W_ARG0 = 2;
const W_SOURCE = 6;
const W_DESTINATION = 7;

var queue: [8]Message = undefined;
var queue_head: usize = 0;
var queue_tail: usize = 0;
/// Receive host calls made, blocking and non-blocking.
var receives: u32 = 0;
/// The endpoint the last ipc_peer_await on the reply endpoint named.
var awaited: i32 = -1;
var sends: u32 = 0;
var sends_unawaited: u32 = 0;

fn push(msg_type: i32, request_id: i32, source: i32, arg0: i32) void {
    var m: Message = @splat(0);
    m[W_TYPE] = msg_type;
    m[W_REQUEST_ID] = request_id;
    m[W_SOURCE] = source;
    m[W_DESTINATION] = REPLY_ENDPOINT;
    m[W_ARG0] = arg0;
    queue[queue_tail % queue.len] = m;
    queue_tail += 1;
}

fn reset() void {
    queue_head = 0;
    queue_tail = 0;
    receives = 0;
    awaited = -1;
    sends = 0;
    sends_unawaited = 0;
}

export fn ipc_peer_await(waiter: i32, endpoint: i32) callconv(.c) i32 {
    std.debug.assert(waiter == REPLY_ENDPOINT);
    if (endpoint == DEAD) return WASMOS_NOENT;
    awaited = endpoint;
    return 0;
}

export fn ipc_create_endpoint() callconv(.c) i32 {
    return REPLY_ENDPOINT;
}

export fn ipc_send(
    destination: i32,
    source: i32,
    msg_type: i32,
    request_id: i32,
    arg0: i32,
    arg1: i32,
    arg2: i32,
    arg3: i32,
) callconv(.c) i32 {
    _ = arg2;
    _ = arg3;
    std.debug.assert(source == REPLY_ENDPOINT);
    sends += 1;
    if (awaited != destination) sends_unawaited += 1;
    if (destination != SERVER) return 0;
    if (arg1 == SCENARIO_HANGUP_INSTEAD) {
        push(WASMOS_IPC_HANGUP, 0, -1, SERVER);
        return 0;
    }
    switch (arg1) {
        SCENARIO_STALE_FIRST => push(msg_type, request_id + 1000, SERVER, -1),
        SCENARIO_IMPOSTOR_FIRST => push(msg_type, request_id, IMPOSTOR, -1),
        else => {},
    }
    push(msg_type, request_id, SERVER, arg0 + 1);
    return 0;
}

/// Copies up to len / 32 queued messages to `out` in queue order, as the
/// kernel's receive does (abi/hostcalls.yaml). An empty queue is a receive
/// error (WASMOS_NOENT) for the blocking call rather than a block, so a
/// `call` that keeps waiting fails the case instead of hanging it.
fn take(endpoint: i32, out: [*]Message, len: i32) i32 {
    std.debug.assert(endpoint == REPLY_ENDPOINT);
    std.debug.assert(len > 0 and @rem(len, @sizeOf(Message)) == 0);
    receives += 1;
    const capacity: usize = @intCast(@divExact(len, @sizeOf(Message)));
    var n: usize = 0;
    while (n < capacity and queue_head != queue_tail) : (n += 1) {
        out[n] = queue[queue_head % queue.len];
        queue_head += 1;
    }
    return @intCast(n);
}

export fn ipc_recv_messages(endpoint: i32, out: [*]Message, len: i32) callconv(.c) i32 {
    const n = take(endpoint, out, len);
    return if (n == 0) WASMOS_NOENT else n;
}

export fn ipc_try_recv_messages(endpoint: i32, out: [*]Message, len: i32) callconv(.c) i32 {
    return take(endpoint, out, len);
}

fn call(arg0: i32, scenario: i32) !wasmos.ipc.Reply {
    return wasmos.ipc.call(SERVER, 0x10, arg0, scenario, 0, 0);
}

test "a clean reply is returned" {
    reset();
    const reply = try call(41, SCENARIO_CLEAN);
    try std.testing.expectEqual(@as(i32, 42), reply.arg0);
    try std.testing.expectEqual(SERVER, reply.source);
    try std.testing.expectEqual(queue_tail, queue_head);
}

test "a stale reply queued ahead is skipped" {
    reset();
    const reply = try call(10, SCENARIO_STALE_FIRST);
    try std.testing.expectEqual(@as(i32, 11), reply.arg0);
    try std.testing.expectEqual(queue_tail, queue_head);
}

test "a reply from another endpoint is skipped" {
    reset();
    const reply = try call(20, SCENARIO_IMPOSTOR_FIRST);
    try std.testing.expectEqual(@as(i32, 21), reply.arg0);
    try std.testing.expectEqual(SERVER, reply.source);
    try std.testing.expectEqual(queue_tail, queue_head);
}

test "consecutive calls each get their own reply" {
    reset();
    const first = try call(1, SCENARIO_STALE_FIRST);
    const second = try call(2, SCENARIO_IMPOSTOR_FIRST);
    try std.testing.expectEqual(@as(i32, 2), first.arg0);
    try std.testing.expectEqual(@as(i32, 3), second.arg0);
    try std.testing.expect(first.request_id != second.request_id);
    try std.testing.expectEqual(queue_tail, queue_head);
}

test "the server is awaited before the request goes out" {
    reset();
    _ = try call(1, SCENARIO_CLEAN);
    try std.testing.expectEqual(@as(u32, 1), sends);
    try std.testing.expectEqual(@as(u32, 0), sends_unawaited);
}

test "a hangup naming the server ends the call" {
    reset();
    try std.testing.expectError(error.PeerGone, call(1, SCENARIO_HANGUP_INSTEAD));
    try std.testing.expectEqual(queue_tail, queue_head);
}

test "a server with no owner is refused before sending" {
    reset();
    try std.testing.expectError(error.PeerGone, wasmos.ipc.call(DEAD, 0x10, 1, SCENARIO_CLEAN, 0, 0));
    try std.testing.expectEqual(@as(u32, 0), sends);
}

// #671: a message costs one receive host call, not one per field.

test "call receives each message with one host call" {
    reset();
    _ = try call(10, SCENARIO_STALE_FIRST);
    try std.testing.expectEqual(@as(u32, 2), receives);
}

test "tryRecvBatch takes queued messages in order and stops when empty" {
    reset();
    push(0x20, 1, SERVER, 100);
    push(0x20, 2, SERVER, 200);
    push(0x20, 3, SERVER, 300);
    var out: [2]wasmos.ipc.Reply = undefined;
    try std.testing.expectEqual(@as(usize, 2), try wasmos.ipc.tryRecvBatch(REPLY_ENDPOINT, &out));
    try std.testing.expectEqual(@as(i32, 100), out[0].arg0);
    try std.testing.expectEqual(@as(i32, 200), out[1].arg0);
    try std.testing.expectEqual(@as(usize, 1), try wasmos.ipc.tryRecvBatch(REPLY_ENDPOINT, &out));
    try std.testing.expectEqual(@as(i32, 300), out[0].arg0);
    try std.testing.expectEqual(SERVER, out[0].source);
    try std.testing.expectEqual(REPLY_ENDPOINT, out[0].destination);
    try std.testing.expectEqual(@as(usize, 0), try wasmos.ipc.tryRecvBatch(REPLY_ENDPOINT, &out));
    try std.testing.expectEqual(@as(u32, 3), receives);
}

test "tryRecv is null on an empty queue" {
    reset();
    try std.testing.expectEqual(@as(?wasmos.ipc.Reply, null), try wasmos.ipc.tryRecv(REPLY_ENDPOINT));
    push(0x20, 4, SERVER, 7);
    const message = (try wasmos.ipc.tryRecv(REPLY_ENDPOINT)).?;
    try std.testing.expectEqual(@as(i32, 7), message.arg0);
    try std.testing.expectEqual(@as(i32, 4), message.request_id);
}

test "an empty batch is refused without a host call" {
    reset();
    var none: [0]wasmos.ipc.Reply = .{};
    try std.testing.expectError(error.InvalidArgument, wasmos.ipc.recvBatch(REPLY_ENDPOINT, &none));
    try std.testing.expectError(error.InvalidArgument, wasmos.ipc.tryRecvBatch(REPLY_ENDPOINT, &none));
    try std.testing.expectEqual(@as(u32, 0), receives);
}

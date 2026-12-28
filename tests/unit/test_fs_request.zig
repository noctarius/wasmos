//! The FS request path of the Zig binding (src/libc/zig/wasmos.zig), run on
//! the build host against a fake fs-manager exported here in place of the host
//! calls it reaches.
//!
//! Regression: #653 -- every reply other than FS_IPC_RESP surfaced as
//! BadResponse, so a caller could not tell NOT_FOUND from NOT_DIR or a
//! protocol fault, and fs-manager's retryable answer failed the call at once.
//! The C binding (libc_fs_exchange, src/libc/src/unistd.c) retries
//! WASMOS_ERR_FS_CLIENT_INFLIGHT, the one retryable fs code
//! (docs/architecture/33-completion-ports.md, "Plain IPC"), and returns every
//! other packed code the error reply carries, WASMOS_ERR_FS_BUSY included,
//! without a retry; a reply carrying another request's id is a leftover and is
//! skipped.
//!
//! `File.close` is the request under test: it needs no transfer buffer, so the
//! fake answers on the reply endpoint and nothing else. `scenario` selects the
//! answers queued for each request.
const std = @import("std");
const wasmos = @import("wasmos");
const status = wasmos.status;

const FS_ENDPOINT: i32 = 5;
const REPLY_ENDPOINT: i32 = 90;
const FS_IPC_RESP: i32 = 0x480;
const FS_IPC_ERROR: i32 = 0x4FF;

const Scenario = enum { not_found, inflight_twice, stale_first, inflight_always, busy_always, hrng_not_ready };

/// A message as the kernel writes it: eight words in wasmos_ipc_message_t
/// order (src/libc/include/wasmos/api.h), independent of the binding's struct,
/// so a binding that declares the fields in another order fails the cases.
const Message = [8]i32;
const W_TYPE = 0;
const W_REQUEST_ID = 1;
const W_ARG0 = 2;
const W_SOURCE = 6;
const W_DESTINATION = 7;
/// WASMOS_NOENT (abi/errors.yaml).
const WASMOS_NOENT: i32 = -4;

var queue: [8]Message = undefined;
var queue_head: usize = 0;
var queue_tail: usize = 0;
var scenario: Scenario = .not_found;
var sends: u32 = 0;
var yields: u32 = 0;

fn push(msg_type: i32, request_id: i32, arg0: i32) void {
    var m: Message = @splat(0);
    m[W_TYPE] = msg_type;
    m[W_REQUEST_ID] = request_id;
    m[W_SOURCE] = FS_ENDPOINT;
    m[W_DESTINATION] = REPLY_ENDPOINT;
    m[W_ARG0] = arg0;
    queue[queue_tail % queue.len] = m;
    queue_tail += 1;
}

fn reset(s: Scenario) void {
    queue_head = 0;
    queue_tail = 0;
    scenario = s;
    sends = 0;
    yields = 0;
}

export fn fs_endpoint() callconv(.c) i32 {
    return FS_ENDPOINT;
}

export fn ipc_create_endpoint() callconv(.c) i32 {
    return REPLY_ENDPOINT;
}

export fn thread_yield() callconv(.c) i32 {
    yields += 1;
    return 0;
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
    _ = .{ msg_type, arg0, arg1, arg2, arg3 };
    std.debug.assert(destination == FS_ENDPOINT and source == REPLY_ENDPOINT);
    sends += 1;
    switch (scenario) {
        .not_found => push(FS_IPC_ERROR, request_id, status.WASMOS_ERR_FS_NOT_FOUND),
        .inflight_twice => if (sends <= 2)
            push(FS_IPC_ERROR, request_id, status.WASMOS_ERR_FS_CLIENT_INFLIGHT)
        else
            push(FS_IPC_RESP, request_id, 0),
        .stale_first => {
            push(FS_IPC_ERROR, request_id + 1000, status.WASMOS_ERR_FS_IO);
            push(FS_IPC_RESP, request_id, 0);
        },
        .inflight_always => push(FS_IPC_ERROR, request_id, status.WASMOS_ERR_FS_CLIENT_INFLIGHT),
        .busy_always => push(FS_IPC_ERROR, request_id, status.WASMOS_ERR_FS_BUSY),
        // A backend's own code, relayed by fs-manager unchanged (sysfs).
        .hrng_not_ready => push(FS_IPC_ERROR, request_id, status.WASMOS_ERR_HRNG_NOT_READY),
    }
    return 0;
}

/// Copies the next queued message to `out`, as the kernel's blocking receive
/// does (abi/hostcalls.yaml); an empty queue is a receive error rather than a
/// block (WASMOS_NOENT), so a request that keeps waiting fails the case
/// instead of hanging it.
export fn ipc_recv_messages(endpoint: i32, out: [*]Message, len: i32) callconv(.c) i32 {
    std.debug.assert(endpoint == REPLY_ENDPOINT);
    std.debug.assert(len >= @sizeOf(Message));
    if (queue_head == queue_tail) return WASMOS_NOENT;
    out[0] = queue[queue_head % queue.len];
    queue_head += 1;
    return 1;
}

fn close() wasmos.Error!void {
    const file: wasmos.fs.File = .{ .fd = 3 };
    return file.close();
}

test "an error reply surfaces as the error its code names" {
    reset(.not_found);
    try std.testing.expectError(error.FsNotFound, close());
    try std.testing.expectEqual(@as(?i32, status.WASMOS_ERR_FS_NOT_FOUND), status.domainErrorCode(error.FsNotFound));
}

test "CLIENT_INFLIGHT is retried until the request is answered" {
    reset(.inflight_twice);
    try close();
    try std.testing.expectEqual(@as(u32, 3), sends);
    try std.testing.expect(yields >= 2);
}

test "a reply carrying another request's id is skipped" {
    reset(.stale_first);
    try close();
    try std.testing.expectEqual(@as(u32, 1), sends);
    try std.testing.expectEqual(queue_tail, queue_head);
}

test "CLIENT_INFLIGHT that never clears ends as CLIENT_INFLIGHT after 256 tries, as in C" {
    reset(.inflight_always);
    try std.testing.expectError(error.FsClientInflight, close());
    try std.testing.expectEqual(@as(u32, 256), sends);
    try std.testing.expectEqual(@as(u32, 255), yields);
}

test "BUSY is final: one send, no yield" {
    reset(.busy_always);
    try std.testing.expectError(error.FsBusy, close());
    try std.testing.expectEqual(@as(u32, 1), sends);
    try std.testing.expectEqual(@as(u32, 0), yields);
}

test "a code of another domain surfaces as the error it names" {
    reset(.hrng_not_ready);
    try std.testing.expectError(error.HrngNotReady, close());
}

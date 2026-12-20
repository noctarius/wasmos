//! The FS request path of the Zig binding (src/libc/zig/wasmos.zig), run on
//! the build host against a fake fs-manager exported here in place of the host
//! calls it reaches.
//!
//! Regression: #653 -- every reply other than FS_IPC_RESP surfaced as
//! BadResponse, so a caller could not tell NOT_FOUND from NOT_DIR or a
//! protocol fault, and fs-manager's retryable WASMOS_ERR_FS_BUSY failed the
//! call at once. The C binding (libc_fs_exchange, src/libc/src/unistd.c)
//! retries BUSY and returns the packed code the error reply carries; a reply
//! carrying another request's id is a leftover and is skipped.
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

/// Field indices of `ipc_last_field` (abi/hostcalls.yaml).
const F_TYPE = 0;
const F_REQUEST_ID = 1;
const F_ARG0 = 2;
const F_SOURCE = 4;

const Scenario = enum { not_found, busy_twice, stale_first, busy_always, hrng_not_ready };

const Message = [8]i32;

var queue: [8]Message = undefined;
var queue_head: usize = 0;
var queue_tail: usize = 0;
var last: Message = @splat(0);
var scenario: Scenario = .not_found;
var sends: u32 = 0;
var yields: u32 = 0;

fn push(msg_type: i32, request_id: i32, arg0: i32) void {
    var m: Message = @splat(0);
    m[F_TYPE] = msg_type;
    m[F_REQUEST_ID] = request_id;
    m[F_SOURCE] = FS_ENDPOINT;
    m[F_ARG0] = arg0;
    queue[queue_tail % queue.len] = m;
    queue_tail += 1;
}

fn reset(s: Scenario) void {
    queue_head = 0;
    queue_tail = 0;
    last = @splat(0);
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
        .busy_twice => if (sends <= 2)
            push(FS_IPC_ERROR, request_id, status.WASMOS_ERR_FS_BUSY)
        else
            push(FS_IPC_RESP, request_id, 0),
        .stale_first => {
            push(FS_IPC_ERROR, request_id + 1000, status.WASMOS_ERR_FS_IO);
            push(FS_IPC_RESP, request_id, 0);
        },
        .busy_always => push(FS_IPC_ERROR, request_id, status.WASMOS_ERR_FS_BUSY),
        // A backend's own code, relayed by fs-manager unchanged (sysfs).
        .hrng_not_ready => push(FS_IPC_ERROR, request_id, status.WASMOS_ERR_HRNG_NOT_READY),
    }
    return 0;
}

/// Pops the next message into the "last received" slot; an empty queue is a
/// receive error rather than a block, so a request that keeps waiting fails
/// the case instead of hanging it.
export fn ipc_select_one(endpoint: i32) callconv(.c) i32 {
    std.debug.assert(endpoint == REPLY_ENDPOINT);
    if (queue_head == queue_tail) return -1;
    last = queue[queue_head % queue.len];
    queue_head += 1;
    return 0;
}

export fn ipc_last_field(field: i32) callconv(.c) i32 {
    return last[@intCast(field)];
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

test "BUSY is retried until the request is answered" {
    reset(.busy_twice);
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

test "BUSY that never clears ends as BUSY after 256 tries, as in C" {
    reset(.busy_always);
    try std.testing.expectError(error.FsBusy, close());
    try std.testing.expectEqual(@as(u32, 256), sends);
    try std.testing.expectEqual(@as(u32, 255), yields);
}

test "a code of another domain surfaces as the error it names" {
    reset(.hrng_not_ready);
    try std.testing.expectError(error.HrngNotReady, close());
}

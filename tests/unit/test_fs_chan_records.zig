//! The fs channel request records of the Zig driver runtime
//! (src/libc/zig/driver.zig) against wasmos_driver_abi.h: each record has the
//! C size, and each field the C offset (docs/architecture/33-completion-ports.md,
//! "Request payloads").
const std = @import("std");
const driver = @import("driver");

test "FsPathReq is wasmos_fs_path_req_t" {
    try std.testing.expectEqual(@as(usize, 16), @sizeOf(driver.FsPathReq));
    try std.testing.expectEqual(@as(usize, 0), @offsetOf(driver.FsPathReq, "path_len"));
    try std.testing.expectEqual(@as(usize, 4), @offsetOf(driver.FsPathReq, "flags"));
    try std.testing.expectEqual(@as(usize, 8), @offsetOf(driver.FsPathReq, "second_len"));
    try std.testing.expectEqual(@as(usize, 12), @offsetOf(driver.FsPathReq, "opener_context"));
}

test "FsFdReq is wasmos_fs_fd_req_t" {
    try std.testing.expectEqual(@as(usize, 16), @sizeOf(driver.FsFdReq));
    try std.testing.expectEqual(@as(usize, 0), @offsetOf(driver.FsFdReq, "fd"));
    try std.testing.expectEqual(@as(usize, 4), @offsetOf(driver.FsFdReq, "arg1"));
    try std.testing.expectEqual(@as(usize, 8), @offsetOf(driver.FsFdReq, "arg2"));
}

test "FsWriteReq is wasmos_fs_write_req_t" {
    try std.testing.expectEqual(@as(usize, 16), @sizeOf(driver.FsWriteReq));
    try std.testing.expectEqual(@as(usize, 4), @offsetOf(driver.FsWriteReq, "length"));
    try std.testing.expectEqual(@as(usize, 8), @offsetOf(driver.FsWriteReq, "data_buffer_id"));
    try std.testing.expectEqual(@as(usize, 12), @offsetOf(driver.FsWriteReq, "data_offset"));
}

test "FsReaddirReq is wasmos_fs_readdir_req_t" {
    try std.testing.expectEqual(@as(usize, 8), @sizeOf(driver.FsReaddirReq));
    try std.testing.expectEqual(@as(usize, 0), @offsetOf(driver.FsReaddirReq, "cursor"));
    try std.testing.expectEqual(@as(usize, 4), @offsetOf(driver.FsReaddirReq, "path_len"));
}

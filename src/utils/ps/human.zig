//! Byte counts in binary units for ps --human.
const std = @import("std");

const units = "KMGTPE";

/// `bytes` in binary units, `ls -h` style: below 1 KiB the plain count, else
/// the largest unit that keeps the value at or above 1, rounded to nearest,
/// with one decimal while the value is below 10 ("1.5M", "88K", "2.0G"). A
/// value that rounds up to 1024 of a unit is shown as 1.0 of the next one.
/// Written into `buf`; 24 bytes hold any u64.
pub fn format(buf: []u8, bytes: u64) []const u8 {
    if (bytes < 1024) {
        return std.fmt.bufPrint(buf, "{d}", .{bytes}) catch buf[0..0];
    }
    const value: u128 = bytes;
    var unit: u128 = 1024;
    var index: usize = 0;
    while (index + 1 < units.len and value / unit >= 1024) {
        unit *= 1024;
        index += 1;
    }
    if (index + 1 < units.len and roundedDiv(value, unit) >= 1024) {
        unit *= 1024;
        index += 1;
    }
    const tenths = roundedDiv(value * 10, unit);
    if (tenths < 100) {
        return std.fmt.bufPrint(buf, "{d}.{d}{c}", .{ tenths / 10, tenths % 10, units[index] }) catch buf[0..0];
    }
    return std.fmt.bufPrint(buf, "{d}{c}", .{ roundedDiv(value, unit), units[index] }) catch buf[0..0];
}

fn roundedDiv(n: u128, d: u128) u128 {
    return (n + d / 2) / d;
}

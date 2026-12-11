//! Host unit suite for ps --human (src/utils/ps/human.zig): byte counts in
//! binary units, ls -h style.
const std = @import("std");
const human = @import("human");

fn expectHuman(expected: []const u8, bytes: u64) !void {
    var buf: [24]u8 = undefined;
    try std.testing.expectEqualStrings(expected, human.format(&buf, bytes));
}

test "below one KiB the plain count" {
    try expectHuman("0", 0);
    try expectHuman("1023", 1023);
}

test "one decimal below ten units, whole units above" {
    try expectHuman("1.0K", 1024);
    try expectHuman("1.5M", 3 * 512 * 1024);
    try expectHuman("88K", 90112);
    try expectHuman("512K", 524288);
    try expectHuman("31M", 32319396);
    try expectHuman("2.0G", 2 * 1024 * 1024 * 1024);
}

test "rounds to nearest, carrying into the next digit" {
    try expectHuman("2.0M", 2 * 1024 * 1024 - 1024);
    try expectHuman("10K", 10 * 1024 - 1);
    try expectHuman("1.0M", 1024 * 1024 - 1);
}

test "the largest unit is kept for huge counts" {
    try expectHuman("16E", std.math.maxInt(u64));
}

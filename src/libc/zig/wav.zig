//! wav.zig — the RIFF/WAVE header of a PCM file (`play`, the media player).
//!
//! `parse` reads the "fmt " and "data" chunks of a file held in memory: the
//! sample format (8-bit unsigned or 16-bit signed little-endian PCM), the
//! channel count and rate, and the data the file holds of its "data" chunk.
//!
//! Chunk sizes are the file's, up to 4 GiB each, and a guest's usize is 32
//! bits: every position is computed in 64 bits and checked against the input,
//! so no size can wrap the walk back or reach past the input.
const std = @import("std");

pub const Format = enum { u8, s16le };

pub const Wav = struct {
    format: Format,
    channels: u32,
    rate: u32,
    /// The "data" chunk's bytes present in the input; fewer than the chunk
    /// claims when the input ends first.
    data: []const u8,
    /// Bytes the "data" chunk claims, of which `data` is the start.
    data_size: u32,
};

fn le16(b: []const u8) u16 {
    return @as(u16, b[0]) | (@as(u16, b[1]) << 8);
}

fn le32(b: []const u8) u32 {
    return @as(u32, b[0]) | (@as(u32, b[1]) << 8) | (@as(u32, b[2]) << 16) | (@as(u32, b[3]) << 24);
}

/// The header of a PCM WAV in `bytes` (8- or 16-bit, mono or stereo), or
/// null when it is not one, or its "data" chunk does not start inside
/// `bytes`.
pub fn parse(bytes: []const u8) ?Wav {
    if (bytes.len < 12 or !std.mem.eql(u8, bytes[0..4], "RIFF") or !std.mem.eql(u8, bytes[8..12], "WAVE")) return null;
    const len: u64 = bytes.len;
    var pos: u64 = 12;
    var fmt: ?Wav = null;
    while (pos + 8 <= len) {
        const at: usize = @intCast(pos);
        const id = bytes[at .. at + 4];
        const size: u64 = le32(bytes[at + 4 .. at + 8]);
        const body = at + 8;
        if (std.mem.eql(u8, id, "fmt ")) {
            if (size < 16 or body + 16 > bytes.len or le16(bytes[body .. body + 2]) != 1) return null;
            const channels = le16(bytes[body + 2 .. body + 4]);
            if (channels < 1 or channels > 2) return null;
            fmt = .{
                .channels = channels,
                .rate = le32(bytes[body + 4 .. body + 8]),
                .format = switch (le16(bytes[body + 14 .. body + 16])) {
                    8 => .u8,
                    16 => .s16le,
                    else => return null,
                },
                .data = &.{},
                .data_size = 0,
            };
        } else if (std.mem.eql(u8, id, "data")) {
            var w = fmt orelse return null;
            const end: usize = @intCast(@min(len, body + size));
            w.data = bytes[body..end];
            w.data_size = @intCast(size);
            return w;
        }
        // Past the input: nothing after this chunk is in it.
        pos = body + size + (size & 1);
    }
    return null;
}

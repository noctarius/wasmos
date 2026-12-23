//! libvg.zig - SVG and TinyVG images of libvg.wlp (wasmos/libvg.h) for a Zig
//! fixed-layout main module that names libvg.wlp in its manifest's [libraries]
//! needed (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). The functions are `env` imports the link set binds to the
//! library; wasmos/libvg.h documents each. Every i32 result is 0 or a negative
//! packed code (WASMOS_ERR_VG_* in wasmos_status.zig).

/// A parsed image.
pub const Image = opaque {};

/// The largest raster edge, in pixels (WASMOS_VG_MAX_PX).
pub const max_px: u32 = 4096;

pub extern fn wasmos_vg_parse_svg(svg: [*]const u8, len: u32, out: *?*Image) callconv(.c) i32;
pub extern fn wasmos_vg_parse_tvg(tvg: [*]const u8, len: u32, out: *?*Image) callconv(.c) i32;
pub extern fn wasmos_vg_free(image: ?*Image) callconv(.c) void;
pub extern fn wasmos_vg_size(image: *const Image, width: *f32, height: *f32) callconv(.c) i32;
pub extern fn wasmos_vg_rasterize(image: *const Image, width: u32, height: u32, rgba: [*]u8, stride: u32) callconv(.c) i32;

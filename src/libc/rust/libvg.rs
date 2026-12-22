//! SVG and TinyVG images of libvg.wlp (wasmos/libvg.h) for a Rust
//! fixed-layout main module that names libvg.wlp in its manifest's [libraries]
//! needed (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
//! Languages"). The functions are `env` imports the link set binds to the
//! library; wasmos/libvg.h documents each. Every i32 result is 0 or a negative
//! packed code (WASMOS_ERR_VG_* in wasmos_status.rs).

/// A parsed image.
#[repr(C)]
pub struct Image {
    _private: [u8; 0],
}

/// The largest raster edge, in pixels (WASMOS_VG_MAX_PX).
pub const MAX_PX: u32 = 4096;

unsafe extern "C" {
    pub fn wasmos_vg_parse_svg(svg: *const u8, len: u32, out: *mut *mut Image) -> i32;
    pub fn wasmos_vg_parse_tvg(tvg: *const u8, len: u32, out: *mut *mut Image) -> i32;
    pub fn wasmos_vg_free(image: *mut Image);
    pub fn wasmos_vg_size(image: *const Image, width: *mut f32, height: *mut f32) -> i32;
    pub fn wasmos_vg_rasterize(
        image: *const Image,
        width: u32,
        height: u32,
        rgba: *mut u8,
        stride: u32,
    ) -> i32;
}

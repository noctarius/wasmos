// libvg.ts - SVG and TinyVG images of libvg.wlp (wasmos/libvg.h) for an
// AssemblyScript fixed-layout main module that names libvg.wlp in its
// manifest's [libraries] needed (docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). wasmos-asc stages it only for such a module,
// which imports it as "./libvg". Each function is an `env` import the link set
// binds to the library; wasmos/libvg.h documents each. Pointers are
// linear-memory addresses; `out` is the address of a usize handle, `width`
// and `height` of vgSize the addresses of f32 values. Every i32 result is 0
// or a negative packed code (WASMOS_ERR_VG_* in wasmos_status.ts).

// The largest raster edge, in pixels (WASMOS_VG_MAX_PX).
export const VG_MAX_PX: u32 = 4096;


@external("env", "wasmos_vg_parse_svg")
export declare function vgParseSvg(svg: usize, len: u32, out: usize): i32;


@external("env", "wasmos_vg_parse_tvg")
export declare function vgParseTvg(tvg: usize, len: u32, out: usize): i32;


@external("env", "wasmos_vg_free")
export declare function vgFree(image: usize): void;


@external("env", "wasmos_vg_size")
export declare function vgSize(image: usize, width: usize, height: usize): i32;


@external("env", "wasmos_vg_rasterize")
export declare function vgRasterize(
    image: usize,
    width: u32,
    height: u32,
    rgba: usize,
    stride: u32,
): i32;

// libvg.go - SVG and TinyVG images of libvg.wlp (wasmos/libvg.h) for a Go
// fixed-layout main module that names libvg.wlp in its manifest's [libraries]
// needed (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
// Languages"). wasmos-tinygo stages it only for such a module. Each function
// is an `env` import the link set binds to the library, declared with
// //export so it has the C signature; wasmos/libvg.h documents each. Every
// int32 result is 0 or a negative packed code (WASMOS_ERR_VG_* in
// wasmos_status.go).

package main

import "unsafe"

// VgMaxPx is the largest raster edge, in pixels (WASMOS_VG_MAX_PX).
const VgMaxPx uint32 = 4096

//export wasmos_vg_parse_svg
func vgParseSvg(svg unsafe.Pointer, len uint32, out *unsafe.Pointer) int32

//export wasmos_vg_parse_tvg
func vgParseTvg(tvg unsafe.Pointer, len uint32, out *unsafe.Pointer) int32

//export wasmos_vg_free
func vgFree(image unsafe.Pointer)

//export wasmos_vg_size
func vgSize(image unsafe.Pointer, width *float32, height *float32) int32

//export wasmos_vg_rasterize
func vgRasterize(image unsafe.Pointer, width uint32, height uint32, rgba unsafe.Pointer, stride uint32) int32

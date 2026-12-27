// libzstd.go - Zstandard compression of libzstd.wlp (wasmos/libzstd.h) for a
// Go fixed-layout main module that names libzstd.wlp in its manifest's
// [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
// in Other Languages"). wasmos-tinygo stages it only for such a module, and
// only when the SDK carries libzstd.wlp. Each function is an `env` import
// the link set binds to the library, declared with //export so it has the C
// signature; wasmos/libzstd.h documents each. Every int32 result is 0,
// ZstdEnd (zstdStep only) or a negative packed code (WASMOS_ERR_ZSTD_* in
// wasmos_status.go).

package main

import "unsafe"

// Compression levels: 1 is the fastest positive level, 22 the smallest
// output; negative levels are faster still. ZstdLevelDefault is zstd's 3.
const (
	ZstdLevelDefault int32 = 0
	ZstdLevelMin     int32 = -131072
	ZstdLevelMax     int32 = 22
)

// What a stream step does with its input (WASMOS_ZSTD_RUN, _FLUSH, _FINISH).
const (
	ZstdRun    uint32 = 0
	ZstdFlush  uint32 = 1
	ZstdFinish uint32 = 2
)

// ZstdEnd is zstdStep's answer once the frame has ended (WASMOS_ZSTD_END).
const ZstdEnd int32 = 1

// The base-2 logarithms of the window sizes a decompressing stream accepts
// (zstdSetWindowMax): 1 KiB to 1 GiB, 128 MiB by default.
const (
	ZstdWindowLogMin     uint32 = 10
	ZstdWindowLogDefault uint32 = 27
	ZstdWindowLogMax     uint32 = 30
)

//export wasmos_zstd_bound
func zstdBound(len uint32) uint32

//export wasmos_zstd_compress
func zstdCompress(level int32, src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_zstd_decompress
func zstdDecompress(src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_zstd_content_size
func zstdContentSize(src unsafe.Pointer, len uint32, out *uint64) int32

//export wasmos_zstd_frame_length
func zstdFrameLength(src unsafe.Pointer, len uint32, out *uint32) int32

//export wasmos_zstd_compress_new
func zstdCompressNew(level int32, out *unsafe.Pointer) int32

//export wasmos_zstd_decompress_new
func zstdDecompressNew(out *unsafe.Pointer) int32

//export wasmos_zstd_set_window_max
func zstdSetWindowMax(stream unsafe.Pointer, windowLog uint32) int32

//export wasmos_zstd_free
func zstdFree(stream unsafe.Pointer)

//export wasmos_zstd_step
func zstdStep(stream unsafe.Pointer, src unsafe.Pointer, len uint32, consumed *uint32, dst unsafe.Pointer, capacity uint32, produced *uint32, mode uint32) int32

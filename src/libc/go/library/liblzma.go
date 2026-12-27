// liblzma.go - .xz compression of liblzma.wlp (wasmos/liblzma.h) for a Go
// fixed-layout main module that names liblzma.wlp in its manifest's
// [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
// in Other Languages"). wasmos-tinygo stages it only for such a module, and
// only when the SDK carries liblzma.wlp. Each function is an `env` import
// the link set binds to the library, declared with //export so it has the C
// signature; wasmos/liblzma.h documents each. Every int32 result is 0,
// LzmaEnd (lzmaStep only) or a negative packed code (WASMOS_ERR_LZMA_* in
// wasmos_status.go).

package main

import "unsafe"

// Compression presets, as xz's -0..-9; LzmaExtreme, or-ed into one, is
// xz -e.
const (
	LzmaPresetMin     uint32 = 0
	LzmaPresetDefault uint32 = 6
	LzmaPresetMax     uint32 = 9
	LzmaExtreme       uint32 = 0x80000000
)

// The integrity check a compressor stores per block (WASMOS_LZMA_CHECK_*).
const (
	LzmaCheckNone   uint32 = 0
	LzmaCheckCrc32  uint32 = 1
	LzmaCheckCrc64  uint32 = 4
	LzmaCheckSha256 uint32 = 10
)

// LzmaMemlimitDefault is a decoder's memory limit in bytes when the caller
// names none (WASMOS_LZMA_MEMLIMIT_DEFAULT).
const LzmaMemlimitDefault uint32 = 128 << 20

// What a stream step does with its input (WASMOS_LZMA_RUN, _FLUSH, _FINISH).
const (
	LzmaRun    uint32 = 0
	LzmaFlush  uint32 = 1
	LzmaFinish uint32 = 2
)

// LzmaEnd is lzmaStep's answer once the stream has ended (WASMOS_LZMA_END).
const LzmaEnd int32 = 1

//export wasmos_lzma_bound
func lzmaBound(len uint32) uint32

//export wasmos_lzma_compress
func lzmaCompress(preset uint32, check uint32, src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_lzma_decompress
func lzmaDecompress(src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, memlimit uint32, outLen *uint32) int32

//export wasmos_lzma_compress_new
func lzmaCompressNew(preset uint32, check uint32, out *unsafe.Pointer) int32

//export wasmos_lzma_decompress_new
func lzmaDecompressNew(out *unsafe.Pointer) int32

//export wasmos_lzma_set_memlimit
func lzmaSetMemlimit(stream unsafe.Pointer, memlimit uint32) int32

//export wasmos_lzma_free
func lzmaFree(stream unsafe.Pointer)

//export wasmos_lzma_step
func lzmaStep(stream unsafe.Pointer, src unsafe.Pointer, len uint32, consumed *uint32, dst unsafe.Pointer, capacity uint32, produced *uint32, mode uint32) int32

// libz.go - deflate, zlib and gzip compression of libz.wlp (wasmos/libz.h)
// for a Go fixed-layout main module that names libz.wlp in its manifest's
// [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
// in Other Languages"). wasmos-tinygo stages it only for such a module, and
// only when the SDK carries libz.wlp. Each function is an `env` import the
// link set binds to the library, declared with //export so it has the C
// signature; wasmos/libz.h documents each. Every int32 result is 0, ZEnd
// (zStep only) or a negative packed code (WASMOS_ERR_ZLIB_* in
// wasmos_status.go).

package main

import "unsafe"

// Containers around the deflate data (WASMOS_Z_*); ZAuto decompresses zlib
// or gzip.
const (
	ZDeflate uint32 = 0
	ZZlib    uint32 = 1
	ZGzip    uint32 = 2
	ZAuto    uint32 = 3
)

// Compression levels: 0 stores, 1 is the fastest, 9 the smallest.
const (
	ZLevelDefault int32 = -1
	ZLevelMax     int32 = 9
)

// What a stream step does with its input (WASMOS_Z_RUN, _FLUSH, _FINISH).
const (
	ZRun    uint32 = 0
	ZFlush  uint32 = 1
	ZFinish uint32 = 2
)

// ZEnd is zStep's answer once the stream has ended (WASMOS_Z_END).
const ZEnd int32 = 1

//export wasmos_z_bound
func zBound(format uint32, len uint32) uint32

//export wasmos_z_compress
func zCompress(format uint32, level int32, src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_z_decompress
func zDecompress(format uint32, src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_z_crc32
func zCrc32(crc uint32, buf unsafe.Pointer, len uint32) uint32

//export wasmos_z_adler32
func zAdler32(adler uint32, buf unsafe.Pointer, len uint32) uint32

//export wasmos_z_deflate_new
func zDeflateNew(format uint32, level int32, out *unsafe.Pointer) int32

//export wasmos_z_inflate_new
func zInflateNew(format uint32, out *unsafe.Pointer) int32

//export wasmos_z_free
func zFree(stream unsafe.Pointer)

//export wasmos_z_step
func zStep(stream unsafe.Pointer, src unsafe.Pointer, len uint32, consumed *uint32, dst unsafe.Pointer, capacity uint32, produced *uint32, flush uint32) int32

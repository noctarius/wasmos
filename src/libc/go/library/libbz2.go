// libbz2.go - bzip2 compression of libbz2.wlp (wasmos/libbz2.h) for a Go
// fixed-layout main module that names libbz2.wlp in its manifest's
// [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers
// in Other Languages"). wasmos-tinygo stages it only for such a module, and
// only when the SDK carries libbz2.wlp. Each function is an `env` import the
// link set binds to the library, declared with //export so it has the C
// signature; wasmos/libbz2.h documents each. Every int32 result is 0, Bz2End
// (bz2Step only) or a negative packed code (WASMOS_ERR_BZIP2_* in
// wasmos_status.go).

package main

import "unsafe"

// Compression levels: the block size in units of 100 000 bytes; 9 is
// bzip2's default. Also the bounds of bz2SetBlockMax.
const (
	Bz2LevelMin     int32 = 1
	Bz2LevelDefault int32 = 9
	Bz2LevelMax     int32 = 9
)

// Bz2Small is bz2DecompressNew's flag for libbzip2's small-memory decoder
// (WASMOS_BZ2_SMALL).
const Bz2Small uint32 = 1

// What a stream step does with its input (WASMOS_BZ2_RUN, _FLUSH, _FINISH).
const (
	Bz2Run    uint32 = 0
	Bz2Flush  uint32 = 1
	Bz2Finish uint32 = 2
)

// Bz2End is bz2Step's answer once the stream has ended (WASMOS_BZ2_END).
const Bz2End int32 = 1

//export wasmos_bz2_bound
func bz2Bound(len uint32) uint32

//export wasmos_bz2_compress
func bz2Compress(level int32, src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_bz2_decompress
func bz2Decompress(src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_bz2_compress_new
func bz2CompressNew(level int32, out *unsafe.Pointer) int32

//export wasmos_bz2_decompress_new
func bz2DecompressNew(flags uint32, out *unsafe.Pointer) int32

//export wasmos_bz2_set_block_max
func bz2SetBlockMax(stream unsafe.Pointer, level uint32) int32

//export wasmos_bz2_free
func bz2Free(stream unsafe.Pointer)

//export wasmos_bz2_step
func bz2Step(stream unsafe.Pointer, src unsafe.Pointer, len uint32, consumed *uint32, dst unsafe.Pointer, capacity uint32, produced *uint32, mode uint32) int32

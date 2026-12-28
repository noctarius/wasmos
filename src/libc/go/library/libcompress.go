// libcompress.go - compression and zip archives of libcompress.wlp
// (wasmos/libcompress.h) for a Go fixed-layout main module that names
// libcompress.wlp in its manifest's [libraries] needed
// (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
// Languages"). wasmos-tinygo stages it only for such a module, and only when
// the SDK carries libcompress.wlp. Each function is an `env` import the link
// set binds to the library, declared with //export so it has the C
// signature; wasmos/libcompress.h documents each. Every int32 result is 0,
// CompressEnd (compressStep and compressZipEntryRead only), a method
// (compressDetect only) or a negative packed code (WASMOS_ERR_COMPRESS_* in
// wasmos_status.go).

package main

import "unsafe"

// A stream's method (WASMOS_COMPRESS_*); CompressAuto decodes only.
const (
	CompressAuto    uint32 = 0
	CompressDeflate uint32 = 1
	CompressZlib    uint32 = 2
	CompressGzip    uint32 = 3
	CompressZstd    uint32 = 4
	CompressBzip2   uint32 = 5
	CompressXz      uint32 = 6
	CompressLzma    uint32 = 7
)

// A stream's direction.
const (
	CompressEncode uint32 = 0
	CompressDecode uint32 = 1
)

// CompressLevelDefault is the method's own default level
// (WASMOS_COMPRESS_LEVEL_DEFAULT).
const CompressLevelDefault int32 = -2147483648

// A decoder's memory limit in bytes (WASMOS_COMPRESS_LIMIT_*).
const (
	CompressLimitDefault uint32 = 128 << 20
	CompressLimitMin     uint32 = 1 << 20
)

// What a stream step does with its input.
const (
	CompressRun    uint32 = 0
	CompressFlush  uint32 = 1
	CompressFinish uint32 = 2
)

// CompressEnd is the answer once a stream or zip entry has ended
// (WASMOS_COMPRESS_END).
const CompressEnd int32 = 1

// Zip compression methods (APPNOTE 4.4.5).
const (
	CompressZipStore   uint32 = 0
	CompressZipDeflate uint32 = 8
	CompressZipBzip2   uint32 = 12
	CompressZipLzma    uint32 = 14
	CompressZipZstd    uint32 = 93
	CompressZipXz      uint32 = 95
)

// compressZipStat's flags.
const (
	CompressZipDir       uint32 = 1
	CompressZipSymlink   uint32 = 2
	CompressZipEncrypted uint32 = 4
)

//export wasmos_compress_methods
func compressMethods() uint32

//export wasmos_compress_detect
func compressDetect(buf unsafe.Pointer, len uint32) int32

//export wasmos_compress_bound
func compressBound(method uint32, len uint32) uint32

//export wasmos_compress_compress
func compressCompress(method uint32, level int32, src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_compress_decompress
func compressDecompress(method uint32, src unsafe.Pointer, len uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_compress_new
func compressNew(method uint32, direction uint32, level int32, out *unsafe.Pointer) int32

//export wasmos_compress_set_limit
func compressSetLimit(stream unsafe.Pointer, limit uint32) int32

//export wasmos_compress_method
func compressMethod(stream unsafe.Pointer, out *uint32) int32

//export wasmos_compress_free
func compressFree(stream unsafe.Pointer)

//export wasmos_compress_step
func compressStep(stream unsafe.Pointer, src unsafe.Pointer, len uint32, consumed *uint32, dst unsafe.Pointer, capacity uint32, produced *uint32, mode uint32) int32

//export wasmos_compress_zip_open
func compressZipOpen(data unsafe.Pointer, len uint32, out *unsafe.Pointer) int32

//export wasmos_compress_zip_open_path
func compressZipOpenPath(path unsafe.Pointer, pathLen uint32, out *unsafe.Pointer) int32

//export wasmos_compress_zip_create
func compressZipCreate(out *unsafe.Pointer) int32

//export wasmos_compress_zip_create_path
func compressZipCreatePath(path unsafe.Pointer, pathLen uint32, out *unsafe.Pointer) int32

//export wasmos_compress_zip_set_limit
func compressZipSetLimit(zip unsafe.Pointer, limit uint32) int32

//export wasmos_compress_zip_free
func compressZipFree(zip unsafe.Pointer)

//export wasmos_compress_zip_count
func compressZipCount(zip unsafe.Pointer, out *uint32) int32

//export wasmos_compress_zip_find
func compressZipFind(zip unsafe.Pointer, name unsafe.Pointer, len uint32, index *uint32) int32

//export wasmos_compress_zip_name
func compressZipName(zip unsafe.Pointer, index uint32, out unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_compress_zip_stat
func compressZipStat(zip unsafe.Pointer, index uint32, size *uint64, compressedSize *uint64, method *uint32, crc32 *uint32, mtime *int64, flags *uint32) int32

//export wasmos_compress_zip_read
func compressZipRead(zip unsafe.Pointer, index uint32, dst unsafe.Pointer, capacity uint32, outLen *uint32) int32

//export wasmos_compress_zip_entry_open
func compressZipEntryOpen(zip unsafe.Pointer, index uint32) int32

//export wasmos_compress_zip_entry_read
func compressZipEntryRead(zip unsafe.Pointer, dst unsafe.Pointer, capacity uint32, produced *uint32) int32

//export wasmos_compress_zip_entry_close
func compressZipEntryClose(zip unsafe.Pointer)

//export wasmos_compress_zip_extract
func compressZipExtract(zip unsafe.Pointer, index uint32, dir unsafe.Pointer, dirLen uint32) int32

//export wasmos_compress_zip_add
func compressZipAdd(zip unsafe.Pointer, name unsafe.Pointer, nameLen uint32, data unsafe.Pointer, len uint32, method uint32, level int32, mtime int64) int32

//export wasmos_compress_zip_finish
func compressZipFinish(zip unsafe.Pointer) int32

//export wasmos_compress_zip_data
func compressZipData(zip unsafe.Pointer, data *unsafe.Pointer, len *uint32) int32

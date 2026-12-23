// libcbor.go - the reader and writer of libcbor.wlp (wasmos/libcbor.h) for a
// Go fixed-layout main module that names libcbor.wlp in its manifest's
// [libraries] needed (docs/architecture/41-dynamic-libraries.md, "Consumers in
// Other Languages"). wasmos-tinygo stages it only for such a module. Each
// function is an `env` import the link set binds to the library, declared
// with //export so it has the C signature; wasmos/libcbor.h documents each.
// Every int32 result is 0 or a negative packed code (WASMOS_ERR_CBOR_* in
// wasmos_status.go).
//
// The handles are C pointers. A reader keeps pointing into the buffer it was
// made over, which the Go heap never moves or reclaims (app_heap.go).

package main

import "unsafe"

// CborMaxDepth is the deepest arrays and maps nest (WASMOS_CBOR_MAX_DEPTH).
const CborMaxDepth = 8

// CborIndefinite is an array or map of indefinite length, for
// cborWriterBeginArray/Map.
const CborIndefinite uint32 = 0xFFFFFFFF

// The type of a reader's current item (WASMOS_CBOR_*).
const (
	CborEnd       int32 = 0
	CborUint      int32 = 1
	CborNegint    int32 = 2
	CborBytes     int32 = 3
	CborText      int32 = 4
	CborArray     int32 = 5
	CborMap       int32 = 6
	CborTag       int32 = 7
	CborBool      int32 = 8
	CborNull      int32 = 9
	CborUndefined int32 = 10
	CborSimple    int32 = 11
	CborFloat     int32 = 12
)

//export wasmos_cbor_reader_new
func cborReaderNew(buf unsafe.Pointer, len uint32, out *unsafe.Pointer) int32

//export wasmos_cbor_reader_free
func cborReaderFree(reader unsafe.Pointer)

//export wasmos_cbor_reader_type
func cborReaderType(reader unsafe.Pointer) int32

//export wasmos_cbor_reader_next
func cborReaderNext(reader unsafe.Pointer) int32

//export wasmos_cbor_reader_enter
func cborReaderEnter(reader unsafe.Pointer) int32

//export wasmos_cbor_reader_leave
func cborReaderLeave(reader unsafe.Pointer) int32

//export wasmos_cbor_reader_find
func cborReaderFind(reader unsafe.Pointer, key unsafe.Pointer, len uint32) int32

//export wasmos_cbor_reader_length
func cborReaderLength(reader unsafe.Pointer, out *uint32) int32

//export wasmos_cbor_reader_get_uint
func cborReaderGetUint(reader unsafe.Pointer, out *uint64) int32

//export wasmos_cbor_reader_get_int
func cborReaderGetInt(reader unsafe.Pointer, out *int64) int32

//export wasmos_cbor_reader_get_bool
func cborReaderGetBool(reader unsafe.Pointer, out *int32) int32

//export wasmos_cbor_reader_get_tag
func cborReaderGetTag(reader unsafe.Pointer, out *uint64) int32

//export wasmos_cbor_reader_get_text
func cborReaderGetText(reader unsafe.Pointer, out unsafe.Pointer, cap uint32, len *uint32) int32

//export wasmos_cbor_reader_get_bytes
func cborReaderGetBytes(reader unsafe.Pointer, out unsafe.Pointer, cap uint32, len *uint32) int32

//export wasmos_cbor_writer_new
func cborWriterNew(out *unsafe.Pointer) int32

//export wasmos_cbor_writer_free
func cborWriterFree(writer unsafe.Pointer)

//export wasmos_cbor_writer_data
func cborWriterData(writer unsafe.Pointer, data *unsafe.Pointer, len *uint32) int32

//export wasmos_cbor_writer_put_uint
func cborWriterPutUint(writer unsafe.Pointer, value uint64) int32

//export wasmos_cbor_writer_put_int
func cborWriterPutInt(writer unsafe.Pointer, value int64) int32

//export wasmos_cbor_writer_put_bool
func cborWriterPutBool(writer unsafe.Pointer, value int32) int32

//export wasmos_cbor_writer_put_null
func cborWriterPutNull(writer unsafe.Pointer) int32

//export wasmos_cbor_writer_put_tag
func cborWriterPutTag(writer unsafe.Pointer, tag uint64) int32

//export wasmos_cbor_writer_put_text
func cborWriterPutText(writer unsafe.Pointer, text unsafe.Pointer, len uint32) int32

//export wasmos_cbor_writer_put_bytes
func cborWriterPutBytes(writer unsafe.Pointer, bytes unsafe.Pointer, len uint32) int32

//export wasmos_cbor_writer_begin_array
func cborWriterBeginArray(writer unsafe.Pointer, count uint32) int32

//export wasmos_cbor_writer_begin_map
func cborWriterBeginMap(writer unsafe.Pointer, count uint32) int32

//export wasmos_cbor_writer_end
func cborWriterEnd(writer unsafe.Pointer) int32

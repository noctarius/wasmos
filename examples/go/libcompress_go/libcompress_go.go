// libcompress_go - a Go main module that compresses and writes and reads a
// zip archive with libcompress.wlp through the SDK's binding
// (wasmos/libcompress.h; docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). It is a fixed-layout main module: the
// libraries -- libcompress.wlp and the codec libraries it needs -- are placed
// in its library region.
//
// It prints "libcompress_go: methods <mask> gzip <rc> <rc> <n> <same> detect
// <method> stream <rc> <n> zip <rc> <count> <rc> <n> <same> unknown <rc>":
// the methods the build carries (wasmos_compress_methods, in decimal), 448
// bytes of "wasmos " gzip-compressed and decompressed (both 0, the length,
// and 1 when the bytes came back), the method detected in the gzip bytes
// (3), the gzip bytes decompressed by an AUTO stream one byte at a time
// (WASMOS_COMPRESS_END, 448), a zip archive of the 448 bytes deflated written
// and read back (0, 1 entry, 0, 448, 1), and the detection of "hello"
// (UNKNOWN_FORMAT).
package main

import "unsafe"

// The bytes handed to the library are package-level: TinyGo hands C a pointer
// into a fixed array, never into a heap slice.
var (
	data   [448]byte
	packed [1100]byte
	back   [448]byte
	// One byte more than the data: &streamed[made] stays in range once all
	// of it is made.
	streamed [449]byte
	zipped   [448]byte
	name     = [5]byte{'a', '.', 't', 'x', 't'}
	hello    = [5]byte{'h', 'e', 'l', 'l', 'o'}
	zlen     uint32
	n        uint32
	used     uint32
	produced uint32
	count    uint32
	zn       uint32
	zipLen   uint32
	zipBytes unsafe.Pointer
	stream   unsafe.Pointer
	writer   unsafe.Pointer
	reader   unsafe.Pointer
)

func number(v uintptr) string {
	if v == 0 {
		return "0"
	}
	var digits [20]byte
	n := len(digits)
	for v > 0 {
		n--
		digits[n] = byte('0' + v%10)
		v /= 10
	}
	return string(digits[n:])
}

func signed(v int32) string {
	if v < 0 {
		return "-" + number(uintptr(-int64(v)))
	}
	return number(uintptr(v))
}

func Main(args []string) int32 {
	methods := compressMethods()
	word := "wasmos "
	for i := range data {
		data[i] = word[i%7]
	}
	compressRC := compressCompress(CompressGzip, CompressLevelDefault, unsafe.Pointer(&data[0]), 448, unsafe.Pointer(&packed[0]), 1100, &zlen)
	decompressRC := compressDecompress(CompressGzip, unsafe.Pointer(&packed[0]), zlen, unsafe.Pointer(&back[0]), 448, &n)
	same := int32(1)
	if back != data {
		same = 0
	}
	detected := compressDetect(unsafe.Pointer(&packed[0]), zlen)

	stepRC := compressNew(CompressAuto, CompressDecode, 0, &stream)
	fed, made := uint32(0), uint32(0)
	for stepRC == 0 && fed < zlen {
		mode := CompressRun
		if fed+1 == zlen {
			mode = CompressFinish
		}
		stepRC = compressStep(stream, unsafe.Pointer(&packed[fed]), 1, &used,
			unsafe.Pointer(&streamed[made]), 449-made, &produced, mode)
		fed += used
		made += produced
	}
	compressFree(stream)

	readRC := int32(-1)
	zipRC := compressZipCreate(&writer)
	if zipRC == 0 {
		zipRC = compressZipAdd(writer, unsafe.Pointer(&name[0]), 5, unsafe.Pointer(&data[0]), 448,
			CompressZipDeflate, CompressLevelDefault, 0)
	}
	if zipRC == 0 {
		zipRC = compressZipFinish(writer)
	}
	if zipRC == 0 {
		zipRC = compressZipData(writer, &zipBytes, &zipLen)
	}
	if zipRC == 0 {
		zipRC = compressZipOpen(zipBytes, zipLen, &reader)
	}
	if zipRC == 0 {
		zipRC = compressZipCount(reader, &count)
	}
	if zipRC == 0 {
		readRC = compressZipRead(reader, 0, unsafe.Pointer(&zipped[0]), 448, &zn)
	}
	compressZipFree(reader)
	compressZipFree(writer)
	zipSame := int32(1)
	if zipped != data {
		zipSame = 0
	}
	unknown := compressDetect(unsafe.Pointer(&hello[0]), 5)

	_ = std.Puts("libcompress_go: methods " + number(uintptr(methods)) + " gzip " +
		signed(compressRC) + " " + signed(decompressRC) + " " + number(uintptr(n)) + " " +
		signed(same) + " detect " + signed(detected) + " stream " + signed(stepRC) + " " +
		number(uintptr(made)) + " zip " + signed(zipRC) + " " + number(uintptr(count)) + " " +
		signed(readRC) + " " + number(uintptr(zn)) + " " + signed(zipSame) + " unknown " +
		signed(unknown) + "\n")
	return 0
}

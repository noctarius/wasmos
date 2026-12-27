// libz_go - a Go main module that compresses with libz.wlp through the SDK's
// binding (wasmos/libz.h; docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). It is a fixed-layout main module: the
// libraries are placed in its library region.
//
// It prints "libz_go: crc32 <v> adler32 <v> round <rc> <rc> <n> <same> hello
// <rc> <n> corrupt <rc> truncated <rc> stream <rc> <n>": the CRC-32 of
// "123456789" and the Adler-32 of "Wikipedia" (their published check values),
// 448 bytes of "wasmos " compressed as gzip at level 9 and decompressed as
// WASMOS_Z_AUTO (both 0, the length, and 1 when the bytes came back), CPython's
// zlib.compress(b"hello") decompressed (0, 5), that stream with its Adler-32's
// last byte flipped (DATA) and without its last byte (TRUNCATED), and
// CPython's gzip.compress(b"hello", mtime=0) decompressed through a stream one
// byte at a time (WASMOS_Z_END, 5).
package main

import "unsafe"

// The bytes handed to the library are package-level: TinyGo hands C a pointer
// into a fixed array, never into a heap slice.
var (
	digits    = [9]byte{'1', '2', '3', '4', '5', '6', '7', '8', '9'}
	wikipedia = [9]byte{'W', 'i', 'k', 'i', 'p', 'e', 'd', 'i', 'a'}
	zlibHello = [13]byte{0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x06, 0x2c, 0x02, 0x15}
	gzipHello = [25]byte{0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xcb, 0x48, 0xcd,
		0xc9, 0xc9, 0x07, 0x00, 0x86, 0xa6, 0x10, 0x36, 0x05, 0x00, 0x00, 0x00}
	bad      [13]byte
	data     [448]byte
	packed   [640]byte
	back     [448]byte
	out      [16]byte
	streamed [16]byte
	zlen     uint32
	n        uint32
	hn       uint32
	ignored  uint32
	used     uint32
	produced uint32
	stream   unsafe.Pointer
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
	crc := zCrc32(0, unsafe.Pointer(&digits[0]), 9)
	adler := zAdler32(1, unsafe.Pointer(&wikipedia[0]), 9)

	word := "wasmos "
	for i := range data {
		data[i] = word[i%7]
	}
	compressRC := zCompress(ZGzip, 9, unsafe.Pointer(&data[0]), 448, unsafe.Pointer(&packed[0]), 640, &zlen)
	decompressRC := zDecompress(ZAuto, unsafe.Pointer(&packed[0]), zlen, unsafe.Pointer(&back[0]), 448, &n)
	same := int32(1)
	if back != data {
		same = 0
	}

	bad = zlibHello
	bad[12] ^= 1
	helloRC := zDecompress(ZZlib, unsafe.Pointer(&zlibHello[0]), 13, unsafe.Pointer(&out[0]), 16, &hn)
	corruptRC := zDecompress(ZZlib, unsafe.Pointer(&bad[0]), 13, unsafe.Pointer(&out[0]), 16, &ignored)
	truncatedRC := zDecompress(ZZlib, unsafe.Pointer(&zlibHello[0]), 12, unsafe.Pointer(&out[0]), 16, &ignored)

	stepRC := zInflateNew(ZGzip, &stream)
	fed, made := uint32(0), uint32(0)
	for stepRC == 0 && fed < 25 {
		flush := ZRun
		if fed+1 == 25 {
			flush = ZFinish
		}
		stepRC = zStep(stream, unsafe.Pointer(&gzipHello[fed]), 1, &used,
			unsafe.Pointer(&streamed[made]), 16-made, &produced, flush)
		fed += used
		made += produced
	}
	zFree(stream)

	_ = std.Puts("libz_go: crc32 " + number(uintptr(crc)) + " adler32 " + number(uintptr(adler)) +
		" round " + signed(compressRC) + " " + signed(decompressRC) + " " + number(uintptr(n)) + " " +
		signed(same) + " hello " + signed(helloRC) + " " + number(uintptr(hn)) + " corrupt " +
		signed(corruptRC) + " truncated " + signed(truncatedRC) + " stream " + signed(stepRC) + " " +
		number(uintptr(made)) + "\n")
	return 0
}

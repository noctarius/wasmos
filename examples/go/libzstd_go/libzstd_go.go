// libzstd_go - a Go main module that compresses with libzstd.wlp through the
// SDK's binding (wasmos/libzstd.h; docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). It is a fixed-layout main module: the
// libraries are placed in its library region.
//
// It prints "libzstd_go: size <n> hello <rc> <n> round <rc> <rc> <n> <same>
// corrupt <rc> truncated <rc> stream <rc> <n>": the content size CPython's
// compression.zstd recorded for "hello hello hello hello hello" (29), the
// zstd CLI's streamed frame of it decompressed (0, 29), 448 bytes of "wasmos "
// compressed at level 19 and decompressed (both 0, the length, and 1 when the
// bytes came back), the CLI frame with its checksum's last byte flipped
// (DATA) and without its last byte (TRUNCATED), and CPython's frame
// decompressed through a stream one byte at a time (WASMOS_ZSTD_END, 29),
// its window capped at 1 KiB, which that frame fits.
package main

import "unsafe"

// The bytes handed to the library are package-level: TinyGo hands C a pointer
// into a fixed array, never into a heap slice.
var (
	refSized    = [21]byte{0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x1d, 0x65, 0x00, 0x00, 0x30, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x01, 0x00, 0xa9, 0x4b, 0x11}
	refStreamed = [25]byte{0x28, 0xb5, 0x2f, 0xfd, 0x04, 0x58, 0x65, 0x00, 0x00, 0x30, 0x68, 0x65, 0x6c,
		0x6c, 0x6f, 0x20, 0x01, 0x00, 0xa9, 0x4b, 0x11, 0x87, 0x4e, 0x20, 0x0a}
	bad      [25]byte
	data     [448]byte
	packed   [640]byte
	back     [448]byte
	out      [64]byte
	streamed [64]byte
	size     uint64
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
	_ = zstdContentSize(unsafe.Pointer(&refSized[0]), 21, &size)
	helloRC := zstdDecompress(unsafe.Pointer(&refStreamed[0]), 25, unsafe.Pointer(&out[0]), 64, &hn)

	word := "wasmos "
	for i := range data {
		data[i] = word[i%7]
	}
	compressRC := zstdCompress(19, unsafe.Pointer(&data[0]), 448, unsafe.Pointer(&packed[0]), 640, &zlen)
	decompressRC := zstdDecompress(unsafe.Pointer(&packed[0]), zlen, unsafe.Pointer(&back[0]), 448, &n)
	same := int32(1)
	if back != data {
		same = 0
	}

	bad = refStreamed
	bad[24] ^= 1
	corruptRC := zstdDecompress(unsafe.Pointer(&bad[0]), 25, unsafe.Pointer(&out[0]), 64, &ignored)
	truncatedRC := zstdDecompress(unsafe.Pointer(&refStreamed[0]), 24, unsafe.Pointer(&out[0]), 64, &ignored)

	stepRC := zstdDecompressNew(&stream)
	if stepRC == 0 {
		stepRC = zstdSetWindowMax(stream, ZstdWindowLogMin)
	}
	fed, made := uint32(0), uint32(0)
	for stepRC == 0 && fed < 21 {
		mode := ZstdRun
		if fed+1 == 21 {
			mode = ZstdFinish
		}
		stepRC = zstdStep(stream, unsafe.Pointer(&refSized[fed]), 1, &used,
			unsafe.Pointer(&streamed[made]), 64-made, &produced, mode)
		fed += used
		made += produced
	}
	zstdFree(stream)

	_ = std.Puts("libzstd_go: size " + number(uintptr(size)) + " hello " + signed(helloRC) + " " +
		number(uintptr(hn)) + " round " + signed(compressRC) + " " + signed(decompressRC) + " " +
		number(uintptr(n)) + " " + signed(same) + " corrupt " + signed(corruptRC) + " truncated " +
		signed(truncatedRC) + " stream " + signed(stepRC) + " " + number(uintptr(made)) + "\n")
	return 0
}

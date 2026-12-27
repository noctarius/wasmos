// liblzma_go - a Go main module that compresses with liblzma.wlp through the
// SDK's binding (wasmos/liblzma.h; docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). It is a fixed-layout main module: the
// libraries are placed in its library region.
//
// It prints "liblzma_go: hello <rc> <n> two <rc> <n> round <rc> <rc> <n>
// <same> corrupt <rc> truncated <rc> stream <rc> <n> max <rc>": the xz CLI's
// preset-0 stream of "hello hello hello hello hello" decompressed (0, 29),
// two copies of it with four bytes of stream padding between them (0, 58),
// 448 bytes of "wasmos " compressed at preset 0 and decompressed (both 0, the
// length, and 1 when the bytes came back), the stream with a byte of its
// CRC64 flipped (DATA) and without its last byte (TRUNCATED), the stream
// decompressed by a stream one byte at a time (WASMOS_LZMA_END, 29), and a
// stream limited to 64 KiB refusing the stream's 256 KiB dictionary
// (TOO_LARGE).
package main

import "unsafe"

// The bytes handed to the library are package-level: TinyGo hands C a pointer
// into a fixed array, never into a heap slice.
var (
	refHello = [72]byte{0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46, 0x02, 0x00, 0x21, 0x01,
		0x0c, 0x00, 0x00, 0x00, 0x8f, 0x98, 0x41, 0x9c, 0xe0, 0x00, 0x1c, 0x00, 0x0c, 0x5d, 0x00, 0x34,
		0x19, 0x49, 0xdb, 0x85, 0x5c, 0x67, 0xf2, 0x19, 0x1b, 0x08, 0x00, 0x00, 0x64, 0x78, 0x33, 0x6b,
		0x7c, 0xde, 0x9b, 0x6d, 0x00, 0x01, 0x28, 0x1d, 0x58, 0x77, 0xdd, 0x1e, 0x1f, 0xb6, 0xf3, 0x7d,
		0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a}
	two      [148]byte
	bad      [72]byte
	data     [448]byte
	packed   [1100]byte
	back     [448]byte
	out      [64]byte
	streamed [64]byte
	zlen     uint32
	n        uint32
	hn       uint32
	tn       uint32
	ignored  uint32
	used     uint32
	produced uint32
	stream   unsafe.Pointer
	limited  unsafe.Pointer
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
	helloRC := lzmaDecompress(unsafe.Pointer(&refHello[0]), 72, unsafe.Pointer(&out[0]), 64, LzmaMemlimitDefault, &hn)
	copy(two[:72], refHello[:])
	copy(two[76:], refHello[:])
	twoRC := lzmaDecompress(unsafe.Pointer(&two[0]), 148, unsafe.Pointer(&out[0]), 64, LzmaMemlimitDefault, &tn)

	word := "wasmos "
	for i := range data {
		data[i] = word[i%7]
	}
	compressRC := lzmaCompress(LzmaPresetMin, LzmaCheckCrc32, unsafe.Pointer(&data[0]), 448, unsafe.Pointer(&packed[0]), 1100, &zlen)
	decompressRC := lzmaDecompress(unsafe.Pointer(&packed[0]), zlen, unsafe.Pointer(&back[0]), 448, LzmaMemlimitDefault, &n)
	same := int32(1)
	if back != data {
		same = 0
	}

	bad = refHello
	bad[44] ^= 1
	corruptRC := lzmaDecompress(unsafe.Pointer(&bad[0]), 72, unsafe.Pointer(&out[0]), 64, LzmaMemlimitDefault, &ignored)
	truncatedRC := lzmaDecompress(unsafe.Pointer(&refHello[0]), 71, unsafe.Pointer(&out[0]), 64, LzmaMemlimitDefault, &ignored)

	stepRC := lzmaDecompressNew(&stream)
	fed, made := uint32(0), uint32(0)
	for stepRC == 0 && fed < 72 {
		mode := LzmaRun
		if fed+1 == 72 {
			mode = LzmaFinish
		}
		stepRC = lzmaStep(stream, unsafe.Pointer(&refHello[fed]), 1, &used,
			unsafe.Pointer(&streamed[made]), 64-made, &produced, mode)
		fed += used
		made += produced
	}
	lzmaFree(stream)

	maxRC := lzmaDecompressNew(&limited)
	if maxRC == 0 {
		maxRC = lzmaSetMemlimit(limited, 65536)
	}
	if maxRC == 0 {
		maxRC = lzmaStep(limited, unsafe.Pointer(&refHello[0]), 72, &used,
			unsafe.Pointer(&out[0]), 64, &produced, LzmaFinish)
	}
	lzmaFree(limited)

	_ = std.Puts("liblzma_go: hello " + signed(helloRC) + " " + number(uintptr(hn)) + " two " +
		signed(twoRC) + " " + number(uintptr(tn)) + " round " + signed(compressRC) + " " +
		signed(decompressRC) + " " + number(uintptr(n)) + " " + signed(same) + " corrupt " +
		signed(corruptRC) + " truncated " + signed(truncatedRC) + " stream " + signed(stepRC) +
		" " + number(uintptr(made)) + " max " + signed(maxRC) + "\n")
	return 0
}

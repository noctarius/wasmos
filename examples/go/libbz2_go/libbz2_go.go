// libbz2_go - a Go main module that compresses with libbz2.wlp through the
// SDK's binding (wasmos/libbz2.h; docs/architecture/41-dynamic-libraries.md,
// "Consumers in Other Languages"). It is a fixed-layout main module: the
// libraries are placed in its library region.
//
// It prints "libbz2_go: hello <rc> <n> two <rc> <n> round <rc> <rc> <n>
// <same> corrupt <rc> truncated <rc> stream <rc> <n> max <rc>": the bzip2
// CLI's stream of "hello hello hello hello hello" decompressed (0, 29), two
// copies of it back to back (0, 58), 448 bytes of "wasmos " compressed at
// level 1 and decompressed (both 0, the length, and 1 when the bytes came
// back), the stream with a byte of its CRC flipped (DATA) and without its
// last byte (TRUNCATED), the stream decompressed by a small-memory stream one
// byte at a time (WASMOS_BZ2_END, 29), and a stream capped at level-1 blocks
// refusing its level-9 header (TOO_LARGE).
package main

import "unsafe"

// The bytes handed to the library are package-level: TinyGo hands C a pointer
// into a fixed array, never into a heap slice.
var (
	refHello = [46]byte{0x42, 0x5a, 0x68, 0x39, 0x31, 0x41, 0x59, 0x26, 0x53, 0x59, 0x89, 0xe4, 0xcb, 0x41, 0x00, 0x00,
		0x04, 0x91, 0x00, 0x40, 0x00, 0x02, 0x44, 0xa0, 0x00, 0x30, 0xcd, 0x00, 0x54, 0x86, 0x94, 0xe8,
		0xcd, 0x3a, 0x2a, 0x3c, 0x5d, 0xc9, 0x14, 0xe1, 0x42, 0x42, 0x27, 0x93, 0x2d, 0x04}
	two      [92]byte
	bad      [46]byte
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
	capped   unsafe.Pointer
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
	helloRC := bz2Decompress(unsafe.Pointer(&refHello[0]), 46, unsafe.Pointer(&out[0]), 64, &hn)
	copy(two[:46], refHello[:])
	copy(two[46:], refHello[:])
	twoRC := bz2Decompress(unsafe.Pointer(&two[0]), 92, unsafe.Pointer(&out[0]), 64, &tn)

	word := "wasmos "
	for i := range data {
		data[i] = word[i%7]
	}
	compressRC := bz2Compress(Bz2LevelMin, unsafe.Pointer(&data[0]), 448, unsafe.Pointer(&packed[0]), 1100, &zlen)
	decompressRC := bz2Decompress(unsafe.Pointer(&packed[0]), zlen, unsafe.Pointer(&back[0]), 448, &n)
	same := int32(1)
	if back != data {
		same = 0
	}

	bad = refHello
	bad[44] ^= 1
	corruptRC := bz2Decompress(unsafe.Pointer(&bad[0]), 46, unsafe.Pointer(&out[0]), 64, &ignored)
	truncatedRC := bz2Decompress(unsafe.Pointer(&refHello[0]), 45, unsafe.Pointer(&out[0]), 64, &ignored)

	stepRC := bz2DecompressNew(Bz2Small, &stream)
	fed, made := uint32(0), uint32(0)
	for stepRC == 0 && fed < 46 {
		mode := Bz2Run
		if fed+1 == 46 {
			mode = Bz2Finish
		}
		stepRC = bz2Step(stream, unsafe.Pointer(&refHello[fed]), 1, &used,
			unsafe.Pointer(&streamed[made]), 64-made, &produced, mode)
		fed += used
		made += produced
	}
	bz2Free(stream)

	maxRC := bz2DecompressNew(0, &capped)
	if maxRC == 0 {
		maxRC = bz2SetBlockMax(capped, uint32(Bz2LevelMin))
	}
	if maxRC == 0 {
		maxRC = bz2Step(capped, unsafe.Pointer(&refHello[0]), 46, &used,
			unsafe.Pointer(&out[0]), 64, &produced, Bz2Finish)
	}
	bz2Free(capped)

	_ = std.Puts("libbz2_go: hello " + signed(helloRC) + " " + number(uintptr(hn)) + " two " +
		signed(twoRC) + " " + number(uintptr(tn)) + " round " + signed(compressRC) + " " +
		signed(decompressRC) + " " + number(uintptr(n)) + " " + signed(same) + " corrupt " +
		signed(corruptRC) + " truncated " + signed(truncatedRC) + " stream " + signed(stepRC) +
		" " + number(uintptr(made)) + " max " + signed(maxRC) + "\n")
	return 0
}

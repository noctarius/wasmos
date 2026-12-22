// dylink_go - a Go main module that takes the service runtime from
// libsys.wlp and the C library from libc.wlp (docs/architecture/
// 41-dynamic-libraries.md, "Consumers in Other Languages"). It is a
// fixed-layout main module: the libraries are placed in its library region,
// between its shadow stack and its data.
//
// The runtime in libsys.wlp resumes a task and dispatches a continuation whose
// functions are in this module, through the link set's table. libc.wlp
// allocates through the Go runtime's allocator, which this module exports: a
// string libc copies (strdup) lies below a block the Go runtime allocates
// after it, and survives that block's growing the memory.
//
// The runtime's heap also skips the pages the kernel commits for a
// transfer-buffer mapping (xfer_buffer_map): the blocks it allocates after the
// mapping, until one lies above it, never overlap it, and the mapped bytes stay
// as written ("map ok"). Regression: #686.
//
// It takes CBOR and vector images from libcbor.wlp and libvg.wlp as well,
// through the SDK's bindings: a map written with libcbor's writer reads back
// by key, and an 8x4 SVG rectangle measures 8 x 4 and rasterizes opaque red.
package main

import "unsafe"

// libc.wlp's strdup, declared with //export so it has the C signature.
//
//export strdup
func cStrdup(s unsafe.Pointer) unsafe.Pointer

// The task, its continuation and the string libc copies are package-level:
// TinyGo hands C a pointer into a fixed array, never into a heap slice.
var (
	runtime  Runtime
	task     Coroutine
	then     Continuation
	steps    uint32
	original = [8]byte{'w', 'a', 's', 'm', 'o', 's', '!', 0}
)

// More than the memory wasm-ld leaves free above the module's data, so the Go
// runtime grows the memory.
const blockSize = 256 << 10

//export wasmos_go_coroutine_resume
func goCoroutineResume(taskID uint32, out *uintptr) int32 {
	steps++
	if steps < 3 {
		return 1
	}
	*out = 7
	return 0
}

func libcAllocatesFromGo() bool {
	copied := cStrdup(unsafe.Pointer(&original[0]))
	if copied == nil {
		return false
	}
	block := make([]byte, blockSize)
	for i := range block {
		block[i] = 0xa5
	}
	if uintptr(copied) >= uintptr(unsafe.Pointer(&block[0])) {
		return false
	}
	seen := (*[8]byte)(copied)
	for i := range original {
		if seen[i] != original[i] {
			return false
		}
	}
	return true
}

//go:wasmimport wasmos xfer_buffer_map
func xferBufferMap(bufferID int32) int32

// The mapped buffer's size, and the size of the blocks allocated after it.
const (
	mapSize   = 64 << 10
	mapBlock  = 64 << 10
	mapBlocks = 256
)

func runtimeSkipsMapping() bool {
	buffer := xferBufferAcquire(mapSize)
	if buffer < 0 {
		return false
	}
	defer xferBufferRelease(buffer)
	offset := xferBufferMap(buffer)
	if offset < 0 {
		return false
	}
	start := uintptr(offset)
	end := start + mapSize
	mapped := unsafe.Slice((*byte)(unsafe.Pointer(start)), mapSize)
	for i := range mapped {
		mapped[i] = byte(i * 7)
	}
	above := false
	for n := 0; n < mapBlocks && !above; n++ {
		block := make([]byte, mapBlock)
		first := uintptr(unsafe.Pointer(&block[0]))
		if first < end && first+mapBlock > start {
			return false
		}
		for i := range block {
			block[i] = 0x5a
		}
		above = first >= end
	}
	for i := range mapped {
		if mapped[i] != byte(i*7) {
			return false
		}
	}
	return above
}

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

// The bytes handed to the libraries are package-level, as above.
var (
	cborText [8]byte
	vgRGBA   [8 * 4 * 4]byte
	keyN     = [1]byte{'n'}
	keyS     = [1]byte{'s'}
	valueHi  = [2]byte{'h', 'i'}
	vgWidth  float32
	vgHeight float32
)

// An 8 x 4 opaque red rectangle.
const rectangleSVG = "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='4'>" +
	"<rect width='8' height='4' fill='#ff0000'/></svg>"

// cborRoundTrip writes {"n": 42, "s": "hi"} and reads both values back by
// key, into its result and cborText. It returns the first failing call's code
// and the text's length.
func cborRoundTrip() (rc int32, n uint64, textLen uint32) {
	var writer, reader, data unsafe.Pointer
	var length uint32
	rc = cborWriterNew(&writer)
	steps := []func() int32{
		func() int32 { return cborWriterBeginMap(writer, 2) },
		func() int32 { return cborWriterPutText(writer, unsafe.Pointer(&keyN[0]), 1) },
		func() int32 { return cborWriterPutUint(writer, 42) },
		func() int32 { return cborWriterPutText(writer, unsafe.Pointer(&keyS[0]), 1) },
		func() int32 { return cborWriterPutText(writer, unsafe.Pointer(&valueHi[0]), 2) },
		func() int32 { return cborWriterEnd(writer) },
		func() int32 { return cborWriterData(writer, &data, &length) },
		func() int32 { return cborReaderNew(data, length, &reader) },
		func() int32 { return cborReaderEnter(reader) },
		func() int32 { return cborReaderFind(reader, unsafe.Pointer(&keyS[0]), 1) },
		func() int32 {
			return cborReaderGetText(reader, unsafe.Pointer(&cborText[0]), uint32(len(cborText)), &textLen)
		},
		func() int32 { return cborReaderFind(reader, unsafe.Pointer(&keyN[0]), 1) },
		func() int32 { return cborReaderGetUint(reader, &n) },
		func() int32 { return cborReaderLeave(reader) },
	}
	for _, step := range steps {
		if rc != 0 {
			break
		}
		rc = step()
	}
	cborReaderFree(reader)
	cborWriterFree(writer)
	return rc, n, textLen
}

// vgRectangle parses rectangleSVG into vgWidth and vgHeight and rasterizes it
// at 8 x 4 into vgRGBA. It returns the first failing call's code.
func vgRectangle() int32 {
	var image unsafe.Pointer
	rc := vgParseSvg(unsafe.Pointer(unsafe.StringData(rectangleSVG)), uint32(len(rectangleSVG)), &image)
	if rc == 0 {
		rc = vgSize(image, &vgWidth, &vgHeight)
	}
	if rc == 0 {
		rc = vgRasterize(image, 8, 4, unsafe.Pointer(&vgRGBA[0]), 8*4)
	}
	vgFree(image)
	return rc
}

func signed(v int32) string {
	if v < 0 {
		return "-" + number(uintptr(-int64(v)))
	}
	return number(uintptr(v))
}

func Main(args []string) int32 {
	runtime.Init()
	done := task.StartTask(&runtime, 1)
	if done == nil {
		return 1
	}
	product := done.ThenGo(&runtime, &then, func(value uintptr) (uintptr, int32) {
		return value * 6, 0
	}, nil)
	if product == nil {
		return 1
	}
	runtime.Run()
	value, _, settled := product.Poll()
	if !settled {
		_ = std.Puts("dylink_go: not settled\n")
		return 1
	}
	heap := "clobbered"
	if libcAllocatesFromGo() {
		heap = "ok"
	}
	mapping := "clobbered"
	if runtimeSkipsMapping() {
		mapping = "ok"
	}
	_ = std.Puts("dylink_go: " + number(uintptr(steps)) + " " + number(value) + " heap " + heap + " map " + mapping + "\n")
	cborRC, n, textLen := cborRoundTrip()
	vgRC := vgRectangle()
	px := (8 + 2) * 4
	_ = std.Puts("dylink_go: cbor " + signed(cborRC) + " " + number(uintptr(n)) + " " +
		string(cborText[:textLen]) + " vg " + signed(vgRC) + " " + number(uintptr(vgWidth)) + " " +
		number(uintptr(vgHeight)) + " " + number(uintptr(vgRGBA[px])) + " " +
		number(uintptr(vgRGBA[px+3])) + "\n")
	return 0
}

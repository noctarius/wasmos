// test_fs_layer.go - the Go binding's synchronous file calls over the real
// libsys fs layer (fs_wasm.c), channel library (chan.c, chan_loop_wasm.c) and
// Go C heap (go_c_heap.c), on wasm32 under tests/unit/go/run_go_test.mjs.
// The kernel below them is the C host tests' simulated one and their stub
// fs-manager (chan_sim.c, chan_loop_host.c, fs_chan_host.c), built into the
// module in place of chan_wasm.c (go_sim_target.py), so the module runs the
// layer as a Go guest does: every C allocation comes from the Go runtime's
// heap (heap.go).
//
// Each case returns 0 or a marker; runTests returns the first non-zero. The
// cases share one stub, reset once: the layer's synchronous client lives as
// long as the module does.

package main

import "unsafe"

func Main(args []string) int32 { return 0 }

//export fsh_reset
func fshReset()

//export fsh_file_set
//go:noescape
func fshFileSet(name unsafe.Pointer, data unsafe.Pointer, size uint32)

//export malloc
func cMalloc(size uintptr) unsafe.Pointer

//export aligned_alloc
func cAlignedAlloc(align uintptr, size uintptr) unsafe.Pointer

//export free
func cFreeBlock(ptr unsafe.Pointer)

var (
	bigName   = [...]byte{'/', 'b', 'i', 'g', 0}
	smallName = [...]byte{'/', 's', 'm', 'a', 'l', 'l', 0}
)

func pattern(n int, seed int) []byte {
	b := make([]byte, n)
	for i := range b {
		b[i] = byte(i*7 + i>>8 + seed)
	}
	return b
}

// A read lands in a heap slice made with make([]byte, n), through the loop's
// read buffer for a large one and a slice of the result buffer for a small
// one, and the bytes are the file's.
func testAHeapSliceTakesARead() int32 {
	content := pattern(200*1024, 1)
	fshFileSet(unsafe.Pointer(&bigName[0]), unsafe.Pointer(&content[0]), uint32(len(content)))
	f, err := fs.OpenRead("/big")
	if err != ErrOK {
		return 101
	}
	got := make([]byte, len(content))
	n, err := f.Read(got)
	if err != ErrOK || n != len(content) {
		return 102
	}
	for i := range got {
		if got[i] != content[i] {
			return 103
		}
	}
	if err := f.Close(); err != ErrOK {
		return 104
	}
	return 0
}

// Every request allocates and frees in the C layer (its record, the
// channel's call records); with the heap's free a no-op each one grew the
// heap for good. After a warm-up, a thousand open/read/close rounds leave the
// heap where it was.
func testRequestsKeepTheHeapBounded() int32 {
	content := pattern(3000, 2)
	fshFileSet(unsafe.Pointer(&smallName[0]), unsafe.Pointer(&content[0]), uint32(len(content)))
	buf := make([]byte, 4096)
	round := func() int32 {
		f, err := fs.OpenRead("/small")
		if err != ErrOK {
			return 201
		}
		if n, err := f.Read(buf); err != ErrOK || n != len(content) {
			return 202
		}
		if err := f.Close(); err != ErrOK {
			return 203
		}
		return 0
	}
	for i := 0; i < 32; i++ {
		if rc := round(); rc != 0 {
			return rc
		}
	}
	before := heapAllocated
	for i := 0; i < 1000; i++ {
		if rc := round(); rc != 0 {
			return rc
		}
	}
	if heapAllocated-before > 4096 {
		return 204
	}
	return 0
}

// The C heap (go_c_heap.c over heap.go's C blocks): every block is aligned
// to max_align_t (16 on wasm32) or the alignment asked for, malloc(0) returns
// a block of its own, and a freed block is the next of its size.
func testTheCHeapAlignsAndReuses() int32 {
	a := uintptr(cMalloc(0))
	b := uintptr(cMalloc(0))
	if a == 0 || b == 0 || a == b {
		return 301
	}
	c := uintptr(cMalloc(24))
	if a%16 != 0 || c%16 != 0 {
		return 302
	}
	page := uintptr(cAlignedAlloc(4096, 100))
	if page == 0 || page%4096 != 0 {
		return 303
	}
	cFreeBlock(unsafe.Pointer(c))
	if uintptr(cMalloc(20)) != c {
		return 304
	}
	return 0
}

// heapInit forgets C blocks freed before it (a link-set constructor's malloc
// and free, TODO(#695)): the cursor it resets hands that memory to the Go
// runtime, so a free list still naming it would give it a second owner. The
// cursor and limit are put back at once, with nothing allocated in between,
// so the objects live in this run stay where they are.
func testHeapInitForgetsFreedCBlocks() int32 {
	p := cBlockAlloc(48, 16)
	if p == nil {
		return 401
	}
	cBlockFree(p)
	cursor, limit := heapCursor, heapLimit
	heapInit()
	left := uintptr(0)
	for i := range cFree {
		left |= cFree[i]
	}
	heapCursor, heapLimit = cursor, limit
	if left != 0 {
		return 402
	}
	return 0
}

//go:wasmexport runTests
func runTests() int32 {
	fshReset()
	if rc := testTheCHeapAlignsAndReuses(); rc != 0 {
		return rc
	}
	if rc := testHeapInitForgetsFreedCBlocks(); rc != 0 {
		return rc
	}
	if rc := testAHeapSliceTakesARead(); rc != 0 {
		return rc
	}
	return testRequestsKeepTheHeapBounded()
}

// The Go runtime's heap: TinyGo's allocator hooks (-gc=custom, TinyGo's
// src/runtime/gc_custom.go), which wasmos-tinygo builds every Go module with.
//
// The heap owns linear memory from __heap_base up to heapLimit, and nothing
// above it it did not grow itself. Linear memory is not the heap's alone: the
// kernel commits pages of its own for a transfer-buffer mapping
// (xfer_buffer_map), above what is committed when the mapping is made, and
// those pages are the mapping's. So the heap takes its limit from the memory
// size when the runtime initialises (_initialize, which wasmos_main calls
// before any other code of the module runs), and when it grows the memory and
// finds pages it did not grow, it resumes above them and never hands them out.
// libc's heap keeps the same rule (src/libc/src/stdlib.c, heap_extend).
//
// TODO(#695): a link-set library constructor runs before the main's entry; one
// that allocates through __wasmos_app_malloc reaches heapAlloc before heapInit,
// and its block is handed out again once heapInit resets the cursor.
//
// The heap never frees: a block stays allocated for the life of the process,
// as with TinyGo's leaking collector, so the runtime never scans for roots.
// Every block is zeroed, as Go requires of new memory. When the memory cannot
// grow, the runtime panics "out of memory".
package main

import (
	goruntime "runtime"
	"unsafe"
)

//go:extern __heap_base
var heapBaseSymbol [0]byte

// The memory.size and memory.grow instructions, as TinyGo's runtime declares
// them (src/runtime/arch_tinygowasm.go).
//
//export llvm.wasm.memory.size.i32
func heapMemorySize(index int32) int32

//export llvm.wasm.memory.grow.i32
func heapMemoryGrow(index int32, delta int32) int32

//go:linkname heapPanic runtime.runtimePanic
func heapPanic(msg string)

//go:linkname heapZero runtime.memzero
func heapZero(ptr unsafe.Pointer, size uintptr)

//go:linkname heapCopy runtime.memcpy
func heapCopy(dst, src unsafe.Pointer, size uintptr)

const (
	heapPage  = 65536
	heapAlign = 8
)

var (
	heapCursor    uintptr
	heapLimit     uintptr
	heapStart     uintptr
	heapAllocated uint64
	heapMallocs   uint64
)

func heapRound(v uint64) uint64 {
	return (v + heapAlign - 1) &^ (heapAlign - 1)
}

// heapExtend makes [*start, *start + size) heap memory, moving *start up
// when pages someone else committed lie above heapLimit. It returns false when
// the memory cannot grow.
func heapExtend(start *uintptr, size uintptr) bool {
	end := uint64(*start) + uint64(size)
	if end <= uint64(heapLimit) {
		return true
	}
	for {
		memEnd := uint64(heapMemorySize(0)) * heapPage
		if memEnd > uint64(heapLimit) {
			resume := heapRound(memEnd)
			end = resume + uint64(size)
			if end > 1<<32 {
				return false
			}
			*start = uintptr(resume)
			heapLimit = uintptr(memEnd)
			if end <= memEnd {
				return true
			}
		}
		if end > 1<<32 {
			return false
		}
		pages := (end - uint64(heapLimit) + heapPage - 1) / heapPage
		old := heapMemoryGrow(0, int32(pages))
		if old < 0 {
			return false
		}
		// The pages land at the end that was current at the call; if that
		// was not the heap's limit, someone committed memory in between, and
		// the loop resumes above it.
		if uint64(old)*heapPage == uint64(heapLimit) {
			heapLimit += uintptr(pages * heapPage)
			return true
		}
	}
}

//go:linkname heapInit runtime.initHeap
func heapInit() {
	heapStart = uintptr(heapRound(uint64(uintptr(unsafe.Pointer(&heapBaseSymbol)))))
	heapCursor = heapStart
	heapLimit = uintptr(heapMemorySize(0)) * heapPage
	if heapLimit < heapCursor {
		heapLimit = heapCursor
	}
}

//go:linkname heapAlloc runtime.alloc
func heapAlloc(size uintptr, layout unsafe.Pointer) unsafe.Pointer {
	size = uintptr(heapRound(uint64(size)))
	start := heapCursor
	if !heapExtend(&start, size) {
		heapPanic("out of memory")
	}
	heapCursor = start + size
	heapAllocated += uint64(size)
	heapMallocs++
	p := unsafe.Pointer(start)
	heapZero(p, size)
	return p
}

// heapRealloc returns a block of size bytes that starts with the old block's
// bytes: the heap does not record block sizes, so size bytes are copied, and
// the bytes past the old block's end are unspecified, as realloc allows.
func heapRealloc(ptr unsafe.Pointer, size uintptr) unsafe.Pointer {
	p := heapAlloc(size, nil)
	if ptr != nil {
		heapCopy(p, ptr, size)
	}
	return p
}

// The heap as the C shims of a module without libc.wlp allocate from it
// (src/libsys/wasm/go_c_heap.c, which serves malloc, calloc and realloc).
//
//export wasmos_go_heap_alloc
func heapCAlloc(size uintptr) unsafe.Pointer {
	return heapAlloc(size, nil)
}

//export wasmos_go_heap_realloc
func heapCRealloc(ptr unsafe.Pointer, size uintptr) unsafe.Pointer {
	return heapRealloc(ptr, size)
}

//go:linkname heapFree runtime.free
func heapFree(ptr unsafe.Pointer) {}

//go:linkname heapMarkRoots runtime.markRoots
func heapMarkRoots(start, end uintptr) {
	heapPanic("unreachable: markRoots")
}

//go:linkname heapGC runtime.GC
func heapGC() {}

//go:linkname heapSetFinalizer runtime.SetFinalizer
func heapSetFinalizer(obj interface{}, finalizer interface{}) {}

//go:linkname heapReadMemStats runtime.ReadMemStats
func heapReadMemStats(m *goruntime.MemStats) {
	m.HeapIdle = 0
	m.HeapInuse = heapAllocated
	m.HeapReleased = 0
	m.HeapSys = heapAllocated
	m.GCSys = 0
	m.TotalAlloc = heapAllocated
	m.Mallocs = heapMallocs
	m.Frees = 0
	m.Sys = uint64(heapLimit - heapStart)
	m.HeapAlloc = heapAllocated
	m.HeapObjects = heapMallocs
	m.Alloc = heapAllocated
}

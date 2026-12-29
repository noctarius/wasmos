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
// The Go runtime's blocks are never freed: a block stays allocated for the
// life of the process, as with TinyGo's leaking collector, so the runtime
// never scans for roots. C blocks (see cBlockAlloc) are freed onto free lists
// and reused. Every block is zeroed, as Go requires of new memory. When the
// memory cannot grow, the runtime panics "out of memory".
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

// heapAlign is every block's alignment: 16, max_align_t's on wasm32, so a C
// block of any type is aligned.
const (
	heapPage  = 65536
	heapAlign = 16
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
	// The cursor starts over, so a C block freed before this (a link-set
	// constructor's, TODO(#695)) is the runtime's memory now: no free list
	// may hand it out again.
	for i := range cFree {
		cFree[i] = 0
	}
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

// C blocks: what C code in the module allocates (src/libsys/wasm/go_c_heap.c's
// malloc, calloc, realloc, aligned_alloc and free, and libc.wlp's through
// library/app_heap.go). Unlike the Go runtime's own blocks they are freed, so
// a C caller that allocates and frees per request holds a bounded amount of
// memory. A block is a heap block of 1 << class bytes (cMinClass..cMaxClass);
// a freed block goes on its class's free list, the next allocation of that
// class takes it back, and no block ever returns to the heap, so the memory C
// holds is its peak per class. The cHeader bytes before the pointer C is given
// hold the block's class and the pointer's offset into it. Every block comes
// back zeroed. The Go runtime never collects (heapGC), so nothing C holds is
// reclaimed under it.
const (
	cHeader   = 16
	cMinClass = 5
	cMaxClass = 31
)

// cFree heads each class's free list; a free block's first word is the next.
var cFree [cMaxClass + 1]uintptr

// cBlockAlloc returns a zeroed block of size bytes aligned to align (a power
// of two; at least heapAlign), panicking "out of memory" when it cannot.
func cBlockAlloc(size uintptr, align uintptr) unsafe.Pointer {
	if align < heapAlign {
		align = heapAlign
	}
	slack := uintptr(cHeader)
	if align > slack {
		slack = align
	}
	need := uint64(size) + uint64(slack)
	class := uint(cMinClass)
	for class <= cMaxClass && uint64(1)<<class < need {
		class++
	}
	if class > cMaxClass {
		heapPanic("out of memory")
	}
	n := uintptr(1) << class
	block := cFree[class]
	if block != 0 {
		cFree[class] = *(*uintptr)(unsafe.Pointer(block))
		heapZero(unsafe.Pointer(block), n)
	} else {
		block = uintptr(heapAlloc(n, nil))
	}
	user := (block + cHeader + align - 1) &^ (align - 1)
	*(*uint32)(unsafe.Pointer(user - cHeader)) = uint32(class)
	*(*uint32)(unsafe.Pointer(user - cHeader + 4)) = uint32(user - block)
	return unsafe.Pointer(user)
}

// cBlockFree puts the block of ptr (from cBlockAlloc; nil is ignored) on its
// class's free list.
func cBlockFree(ptr unsafe.Pointer) {
	if ptr == nil {
		return
	}
	user := uintptr(ptr)
	class := *(*uint32)(unsafe.Pointer(user - cHeader))
	block := user - uintptr(*(*uint32)(unsafe.Pointer(user - cHeader + 4)))
	*(*uintptr)(unsafe.Pointer(block)) = cFree[class]
	cFree[class] = block
}

// cBlockRealloc returns a block of size bytes that starts with ptr's bytes (as
// many as both hold): ptr itself when its block holds size bytes, else a new
// block, ptr's being freed. A nil ptr is a new block.
func cBlockRealloc(ptr unsafe.Pointer, size uintptr) unsafe.Pointer {
	if ptr == nil {
		return cBlockAlloc(size, heapAlign)
	}
	user := uintptr(ptr)
	class := *(*uint32)(unsafe.Pointer(user - cHeader))
	usable := uintptr(1)<<class - uintptr(*(*uint32)(unsafe.Pointer(user - cHeader + 4)))
	if size <= usable {
		return ptr
	}
	p := cBlockAlloc(size, heapAlign)
	heapCopy(p, ptr, usable)
	cBlockFree(ptr)
	return p
}

// The C blocks as the C shims of a module without libc.wlp allocate them
// (src/libsys/wasm/go_c_heap.c).
//
//export wasmos_go_heap_alloc
func heapCAlloc(size uintptr, align uintptr) unsafe.Pointer {
	return cBlockAlloc(size, align)
}

//export wasmos_go_heap_realloc
func heapCRealloc(ptr unsafe.Pointer, size uintptr) unsafe.Pointer {
	return cBlockRealloc(ptr, size)
}

//export wasmos_go_heap_free
func heapCFree(ptr unsafe.Pointer) {
	cBlockFree(ptr)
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

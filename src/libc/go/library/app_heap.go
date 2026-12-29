// The Go runtime's allocator, exported for libc.wlp (docs/architecture/
// 41-dynamic-libraries.md, "Consumers in Other Languages").
//
// wasmos-tinygo stages this file only into a main module that loads shared
// libraries. The Go runtime's heap (heap.go) owns the memory above
// __heap_base and grows it on demand, so libc.wlp allocates through these
// exports instead of keeping a heap of its own, which would grow the same
// memory. Its blocks are the heap's C blocks (heap.go, cBlockAlloc): freed
// onto free lists and reused, never moved, and never reclaimed while a
// library holds them. When the memory cannot grow the runtime panics:
// libc's malloc, calloc and realloc trap the process rather than return
// NULL.
package main

import "unsafe"

//export __wasmos_app_malloc
func wasmosAppMalloc(size uintptr) unsafe.Pointer {
	return cBlockAlloc(size, heapAlign)
}

//export __wasmos_app_free
func wasmosAppFree(ptr unsafe.Pointer) {
	cBlockFree(ptr)
}

//export __wasmos_app_realloc
func wasmosAppRealloc(ptr unsafe.Pointer, size uintptr) unsafe.Pointer {
	return cBlockRealloc(ptr, size)
}

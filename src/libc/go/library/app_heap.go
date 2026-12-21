// The Go runtime's allocator, exported for libc.wlp (docs/architecture/
// 41-dynamic-libraries.md, "Consumers in Other Languages").
//
// wasmos-tinygo stages this file only into a main module that loads shared
// libraries. TinyGo's runtime owns the memory above __heap_base and grows it
// on demand, so libc.wlp allocates through these exports instead of keeping a
// heap of its own, which would grow the same memory. The leaking collector
// never frees, and never moves or reclaims a block a library holds. When the
// runtime cannot grow the memory it panics: libc's malloc, calloc and realloc
// trap the process rather than return NULL.
//
// TODO(#686): the runtime grows its heap through any pages the kernel
// committed for a transfer-buffer mapping (xfer_buffer_map), which libc's own
// heap skips; a library allocation after such a mapping can overlap it and
// corrupt the mapped data.
package main

import "unsafe"

//go:linkname runtimeAlloc runtime.alloc
func runtimeAlloc(size uintptr, layout unsafe.Pointer) unsafe.Pointer

//go:linkname runtimeRealloc runtime.realloc
func runtimeRealloc(ptr unsafe.Pointer, size uintptr) unsafe.Pointer

//export __wasmos_app_malloc
func wasmosAppMalloc(size uintptr) unsafe.Pointer {
	return runtimeAlloc(size, nil)
}

//export __wasmos_app_free
func wasmosAppFree(ptr unsafe.Pointer) {}

//export __wasmos_app_realloc
func wasmosAppRealloc(ptr unsafe.Pointer, size uintptr) unsafe.Pointer {
	return runtimeRealloc(ptr, size)
}

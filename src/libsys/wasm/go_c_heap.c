/* go_c_heap.c - the C heap of a Go module: malloc, calloc, realloc,
 * aligned_alloc and free for the C shims wasmos-tinygo links into a module
 * that does not load libc.wlp (the libsys fs layer and the channel client
 * allocate and free through them on every request).
 *
 * TinyGo's wasm_unknown target provides no C allocator, and the Go runtime's
 * heap (src/libc/go/heap.go) owns the memory above __heap_base, so these
 * allocate the heap's C blocks through its exports instead of growing the same
 * memory a second time. A C block is freed onto a free list of its size class
 * and reused by the next allocation of that class, so a caller that
 * allocates and frees per request holds a bounded amount of memory; no block
 * returns to the heap. Every block comes back zeroed and aligned to at least
 * 16 bytes (max_align_t on wasm32); malloc(0) returns a block of its own. When
 * the memory cannot grow the Go runtime panics, so an allocation never returns
 * NULL for a size it was asked for. A module that loads libc.wlp takes libc's
 * allocator instead, which allocates the same C blocks
 * (src/libc/go/library/app_heap.go). */
#include <stddef.h>
#include <stdint.h>

/* The Go heap's exports (heap.go, cBlockAlloc): a zeroed block of `size`
 * bytes aligned to `align` (a power of two), a block of `size` bytes that
 * starts with the bytes of `ptr`, and a block's free. */
void* wasmos_go_heap_alloc(size_t size, size_t align);
void* wasmos_go_heap_realloc(void* ptr, size_t size);
void wasmos_go_heap_free(void* ptr);

#define GO_C_HEAP_ALIGN 16u

void* malloc(size_t size) {
    return wasmos_go_heap_alloc(size, GO_C_HEAP_ALIGN);
}

void* calloc(size_t count, size_t size) {
    if (size != 0u && count > SIZE_MAX / size) {
        return NULL;
    }
    return wasmos_go_heap_alloc(count * size, GO_C_HEAP_ALIGN);
}

void* realloc(void* ptr, size_t size) {
    return wasmos_go_heap_realloc(ptr, size);
}

/* C11 7.22.3.1: `alignment` a power of two; any other is refused with NULL. */
void* aligned_alloc(size_t alignment, size_t size) {
    if (alignment == 0u || (alignment & (alignment - 1u)) != 0u) {
        return NULL;
    }
    return wasmos_go_heap_alloc(size, alignment < GO_C_HEAP_ALIGN ? GO_C_HEAP_ALIGN : alignment);
}

void free(void* ptr) {
    wasmos_go_heap_free(ptr);
}

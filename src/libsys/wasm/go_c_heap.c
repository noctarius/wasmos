/* go_c_heap.c - the C heap of a Go module: malloc, calloc, realloc and free
 * for the C shims wasmos-tinygo links into a module that does not load libc.wlp
 * (the libsys fs layer and the channel client allocate through them).
 *
 * TinyGo's wasm_unknown target provides no C allocator, and the Go runtime's
 * heap (src/libc/go/heap.go) owns the memory above __heap_base, so these
 * allocate from that heap through its exports instead of growing the same
 * memory a second time. That heap never frees: free is a no-op and a block
 * stays allocated for the life of the process, and every block comes back
 * zeroed. When the memory cannot grow the Go runtime panics, so malloc never
 * returns NULL for a size it was asked for. A module that loads libc.wlp
 * takes libc's allocator instead, which allocates through the same heap
 * (src/libc/go/library/app_heap.go). */
#include <stddef.h>
#include <stdint.h>

/* The Go heap's exports (heap.go): a zeroed block of `size` bytes, and a block
 * of `size` bytes that starts with the bytes of `ptr`. */
void* wasmos_go_heap_alloc(size_t size);
void* wasmos_go_heap_realloc(void* ptr, size_t size);

void* malloc(size_t size) {
    return wasmos_go_heap_alloc(size);
}

void* calloc(size_t count, size_t size) {
    if (size != 0u && count > SIZE_MAX / size) {
        return NULL;
    }
    return wasmos_go_heap_alloc(count * size);
}

void* realloc(void* ptr, size_t size) {
    return wasmos_go_heap_realloc(ptr, size);
}

void free(void* ptr) {
    (void)ptr;
}

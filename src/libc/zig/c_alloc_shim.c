/* c_alloc_shim.c - malloc, free, realloc and calloc for a Zig module that
 * compiles WASMOS C cores beside its Zig code (the completion-channel library
 * src/libsys/common/chan.c, src/drivers/fs/common/fs_backend_trust.c), and
 * links no libc.a allocator of its own.
 *
 * The bytes come from the module's Zig allocator, std.heap.wasm_allocator,
 * through two functions driver.zig exports (wasmos_zig_alloc, wasmos_zig_free),
 * so C and Zig share one heap grown with memory.grow and neither reserves a
 * static arena. Every such module imports driver.zig, which is what emits the
 * two exports. A module listing this file gets these definitions as objects of
 * its own, which the linker takes before any archive's.
 *
 * Each block carries a header holding its size, which free() and realloc()
 * need because the Zig allocator frees by length. Blocks are aligned to
 * C_ALLOC_ALIGN, the largest alignment any C type on wasm32 asks for.
 *
 * Include path (scripts/sdk/wasmos-zig): src/libc/zig/compat first, so
 * <stdlib.h> and <string.h> declare these definitions rather than libc's. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The header in front of every block: its payload size. Its own size is the
 * alignment, so the payload stays aligned. */
#define C_ALLOC_ALIGN 16u

/* driver.zig: `n` bytes aligned to C_ALLOC_ALIGN, or NULL; and their release
 * by the same length. */
extern void* wasmos_zig_alloc(size_t n);
extern void wasmos_zig_free(void* p, size_t n);

static size_t* block_header(void* payload) {
    return (size_t*)((uint8_t*)payload - C_ALLOC_ALIGN);
}

void* malloc(size_t size) {
    if (size == 0 || size > SIZE_MAX - C_ALLOC_ALIGN) {
        return NULL;
    }
    uint8_t* base = (uint8_t*)wasmos_zig_alloc(size + C_ALLOC_ALIGN);
    if (!base) {
        return NULL;
    }
    *(size_t*)base = size;
    return base + C_ALLOC_ALIGN;
}

void free(void* ptr) {
    if (!ptr) {
        return;
    }
    size_t* h = block_header(ptr);
    wasmos_zig_free(h, *h + C_ALLOC_ALIGN);
}

/* `n` zeroed elements of `size` bytes; NULL for none, as malloc(0) is. */
void* calloc(size_t n, size_t size) {
    if (n == 0 || size == 0 || size > SIZE_MAX / n) {
        return NULL;
    }
    size_t total = n * size;
    void* p = malloc(total);
    if (p) {
        memset(p, 0, total);
    }
    return p;
}

/* A new block holding the old one's bytes, up to the smaller of the two sizes;
 * the old block is freed. A NULL `old` is malloc; a size of 0 frees `old` and
 * returns NULL. On failure `old` is left as it is. */
void* realloc(void* old, size_t size) {
    if (!old) {
        return malloc(size);
    }
    if (size == 0) {
        free(old);
        return NULL;
    }
    size_t have = *block_header(old);
    if (size <= have) {
        return old;
    }
    void* p = malloc(size);
    if (!p) {
        return NULL;
    }
    memcpy(p, old, have);
    free(old);
    return p;
}

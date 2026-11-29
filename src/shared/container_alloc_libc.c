/* container_alloc_libc.c - container_alloc over the guest's libc heap.
 *
 * Linked into a guest module that uses the shared containers. The kernel links
 * its own definitions (kmem.c) instead; see container_alloc.h.
 */
#include "container_alloc.h"

#include <stdlib.h>

void* container_alloc(size_t size) {
    return malloc(size);
}

void container_free(void* ptr) {
    free(ptr);
}

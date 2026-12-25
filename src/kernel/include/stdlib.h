/* stdlib.h - Minimal kernel stdlib declarations: heap allocation and abort. */
#ifndef WASMOS_STDLIB_H
#define WASMOS_STDLIB_H

#include <stddef.h>

/* malloc and free forward to the global kernel slab (warp/linker_stubs.cpp):
 * malloc returns NULL when the request cannot be satisfied, including any request
 * above the slab's largest class; free ignores NULL.  There is no calloc, realloc
 * or string-to-number conversion: a kernel that references one fails to link.
 * Kernel-global container metadata comes from kmem_alloc (kmem.h). */
void* malloc(size_t size);
void free(void* ptr);

/* Logs and panics the kernel via kpanic(); does not return. */
void abort(void);

#endif

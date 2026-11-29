/* container_alloc.h - the allocator the shared containers (list, idtable) draw on.
 *
 * The containers under src/shared are compiled into the kernel and into guest
 * modules alike, so they name no allocator of their own. Each image that links
 * them defines these two once:
 *
 *   - the kernel forwards to kmem (src/kernel/kmem.c), whose storage is
 *     kernel-global and outlives any one process;
 *   - a guest forwards to its libc heap (container_alloc_libc.c), which is
 *     private to that instance.
 *
 * Contract: container_alloc returns a block of at least `size` bytes, aligned
 * for any member a container element holds, or NULL when none is available.
 * container_free accepts NULL and any pointer container_alloc returned.
 * Neither is thread-safe in a guest; the kernel's are as safe as kmem.
 */
#ifndef WASMOS_CONTAINER_ALLOC_H
#define WASMOS_CONTAINER_ALLOC_H

#include <stddef.h>

void* container_alloc(size_t size);
void container_free(void* ptr);

#endif

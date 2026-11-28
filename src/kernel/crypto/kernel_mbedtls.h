/* kernel_mbedtls.h - the kernel's mbedTLS platform layer (kernel_mbedtls.c). */
#ifndef WASMOS_KERNEL_MBEDTLS_H
#define WASMOS_KERNEL_MBEDTLS_H

#include <stdint.h>

/* What the allocator behind mbedTLS holds: `in_use` blocks of its own pool live
 * now, and `fallbacks` allocations it has handed to the page-backed kmem path
 * since boot because no pool block fitted or none was free. Either pointer may
 * be NULL. */
void kernel_mbedtls_pool_stats(uint32_t* in_use, uint32_t* fallbacks);

#endif /* WASMOS_KERNEL_MBEDTLS_H */

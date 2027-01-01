/* vm_layout.h - selects the target architecture's kernel virtual-address
 * layout. Each architecture defines KERNEL_HIGHER_HALF_BASE (the kernel
 * image), KERNEL_BOOTSTRAP_WINDOW_BYTES, the physmap (KERNEL_PHYSMAP_*), the
 * kernel MMIO window (KERNEL_MMIO_*), and the WARP linear-memory window
 * (WARP_LINMEM_*); their meaning is documented at the x86_64 definitions.
 * This header is the single selection point; x86_64 and aarch64 are the targets. */
#pragma once

#if defined(WASMOS_ARCH_AARCH64)
#include "arch/aarch64/vm_layout.h"
#else
#include "arch/x86_64/vm_layout.h"
#endif

/* Every address below this is a low one: user space, or the boot identity
 * alias of the kernel image that early code may still hold. The kernel half
 * starts here on both targets (48-bit VAs, x86_64 canonical form and aarch64
 * TTBR1 alike), so a pointer at or above it -- kernel image, physmap, MMIO and
 * linear-memory windows -- is never rebased onto KERNEL_HIGHER_HALF_BASE. */
#define KERNEL_LOW_ALIAS_LIMIT 0x0000800000000000ULL

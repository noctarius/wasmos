#ifndef WASMOS_ARCH_X86_64_PAGING_LEAF_H
#define WASMOS_ARCH_X86_64_PAGING_LEAF_H

/* x86_64 paging-structure entry bits (Intel SDM Vol. 3A 4.5, Tables 4-15 to
 * 4-20) and the decision a 4 KiB leaf entry gives a kernel access to user
 * memory. Used by arch/x86_64/paging.c; free of hardware access, so the host
 * unit tests exercise the decision on real entry encodings. */

#include <stdint.h>

#include "memory.h"
#include "paging.h"

#define PT_FLAG_PRESENT (1ULL << 0)
#define PT_FLAG_WRITE (1ULL << 1)
#define PT_FLAG_USER (1ULL << 2)
#define PT_FLAG_PWT (1ULL << 3)
#define PT_FLAG_PCD (1ULL << 4)
#define PT_FLAG_ACCESSED (1ULL << 5)
/* PS in a PDPTE or PDE. In a 4 KiB PTE bit 7 is PAT, not a size bit. */
#define PT_FLAG_LARGE_PAGE (1ULL << 7)
#define PT_FLAG_NX (1ULL << 63)
/* Physical-address field of a paging-structure entry, bits 51:12. NX (bit 63)
 * and the protection-key and ignored bits above 51 are not part of the
 * address. */
#define PT_ADDR_MASK 0x000FFFFFFFFFF000ULL
/* The same field of a 2 MiB leaf PDE, bits 51:21; bit 12 is PAT there. */
#define PT_ADDR_MASK_2M 0x000FFFFFFFE00000ULL

/* What the 4 KiB PTE `pte` of a user-slot page allows an access needing
 * `needed_flags` (MEM_REGION_FLAG_*):
 *   PAGING_PIN_UNMAPPED  the entry is not present;
 *   PAGING_PIN_DENIED    the page is supervisor-only, or the access writes and
 *                        the page is read-only;
 *   PAGING_PIN_OK        user code may make the access; *out_frame is the
 *                        frame the entry names.
 * The entry decides alone because the user slot's table entries all carry USER
 * and WRITE (paging_map_4k_in_root). Execute permission (NX) is not an access
 * the kernel makes and is not consulted. */
static inline paging_pin_result_t
paging_x86_64_user_leaf_access(uint64_t pte, uint32_t needed_flags, uint64_t* out_frame) {
    if (!(pte & PT_FLAG_PRESENT)) {
        return PAGING_PIN_UNMAPPED;
    }
    if (!(pte & PT_FLAG_USER) ||
        ((needed_flags & MEM_REGION_FLAG_WRITE) && !(pte & PT_FLAG_WRITE))) {
        return PAGING_PIN_DENIED;
    }
    *out_frame = pte & PT_ADDR_MASK;
    return PAGING_PIN_OK;
}

#endif

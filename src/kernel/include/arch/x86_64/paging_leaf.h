#ifndef WASMOS_ARCH_X86_64_PAGING_LEAF_H
#define WASMOS_ARCH_X86_64_PAGING_LEAF_H

/* x86_64 paging-structure entry bits (Intel SDM Vol. 3A 4.5, Tables 4-15 to
 * 4-20), the decision a 4 KiB leaf entry gives a kernel access to user
 * memory, and the walk that collects the present 4 KiB leaves of a range.
 * Used by arch/x86_64/paging.c; free of hardware access, so the host unit
 * tests exercise both on real entry encodings. */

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

/* paging_collect_4k_in_root (paging.h) over the four-level tree whose PML4
 * frame is root_frame; `table` turns a table frame's physical address into a
 * pointer to its 512 entries.  A PML4E, PDPTE or PDE that is not present, or a
 * PDPTE or PDE with PS set (a 1 GiB or 2 MiB page), skips the span it maps
 * (paging_span_next); a present PDE leads to its PT, whose entries are read in
 * order up to the end of the PT, the range, `max` or the budget.  A step is
 * one descent from the PML4, which ends at a PT or at the entry it skips, or
 * one PTE read; `table` is called at most four times per step, and the walk
 * returns after `budget` steps with *cursor where it stopped.  No lock is
 * taken here. */
static inline uint32_t paging_x86_64_collect_4k(volatile uint64_t* (*table)(uint64_t phys),
                                                uint64_t root_frame, uint64_t* cursor, uint64_t end,
                                                uint64_t* virts, uint64_t* frames, uint32_t max,
                                                uint32_t budget) {
    uint64_t va = *cursor & ~0xFFFULL;
    uint32_t n = 0;
    uint32_t steps = 0;
    while (va < end && n < max && steps < budget) {
        steps++;
        uint64_t e = table(root_frame)[(va >> 39) & 0x1FFu];
        if (!(e & PT_FLAG_PRESENT)) {
            va = paging_span_next(va, 39, end);
            continue;
        }
        e = table(e & PT_ADDR_MASK)[(va >> 30) & 0x1FFu];
        if ((e & (PT_FLAG_PRESENT | PT_FLAG_LARGE_PAGE)) != PT_FLAG_PRESENT) {
            va = paging_span_next(va, 30, end);
            continue;
        }
        e = table(e & PT_ADDR_MASK)[(va >> 21) & 0x1FFu];
        if ((e & (PT_FLAG_PRESENT | PT_FLAG_LARGE_PAGE)) != PT_FLAG_PRESENT) {
            va = paging_span_next(va, 21, end);
            continue;
        }
        volatile uint64_t* pt = table(e & PT_ADDR_MASK);
        uint64_t pt_end = paging_span_next(va, 21, end);
        while (va < pt_end && n < max && steps < budget) {
            steps++;
            uint64_t pte = pt[(va >> 12) & 0x1FFu];
            if (pte & PT_FLAG_PRESENT) {
                virts[n] = va;
                frames[n] = pte & PT_ADDR_MASK;
                n++;
            }
            va = paging_span_next(va, 12, end);
        }
    }
    *cursor = va;
    return n;
}

#endif

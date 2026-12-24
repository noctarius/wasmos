#ifndef WASMOS_ARCH_AARCH64_PAGING_LEAF_H
#define WASMOS_ARCH_AARCH64_PAGING_LEAF_H

/* AArch64 stage-1 translation descriptor bits, 4 KiB granule (Arm ARM
 * D8.3), the decision a level-3 descriptor gives a kernel access to user
 * memory, and the walk that collects the present 4 KiB pages of a range.
 * Used by arch/aarch64/paging.c; free of hardware access, so the host unit
 * tests exercise both on real descriptor encodings. */

#include <stdint.h>

#include "memory.h"
#include "paging.h"

#define DESC_VALID (1ULL << 0)
/* Bit 1: table (levels 0-2) or page (level 3). Clear, it means a block at
 * levels 1-2 and a reserved, invalid encoding at level 3. */
#define DESC_TABLE (1ULL << 1)
#define DESC_PAGE (1ULL << 1)
#define DESC_ATTR_DEVICE (0ULL << 2)
#define DESC_ATTR_NORMAL (1ULL << 2)
#define DESC_ATTR_MASK (7ULL << 2)
#define DESC_AP_EL0 (1ULL << 6)    /* AP[1]: EL0 may access */
#define DESC_AP_RDONLY (1ULL << 7) /* AP[2]: read-only at every level */
#define DESC_SH_INNER (3ULL << 8)
#define DESC_AF (1ULL << 10)
#define DESC_NG (1ULL << 11)
#define DESC_PXN (1ULL << 53)
#define DESC_UXN (1ULL << 54)
#define DESC_OA_MASK 0x0000FFFFFFFFF000ULL
/* Lower (bits 11:2) and upper (bits 63:50) attributes of a block or page. */
#define DESC_LEAF_ATTRS 0xFFFC000000000FFCULL

/* What the level-3 descriptor `desc` of a user-slot page allows an access
 * needing `needed_flags` (MEM_REGION_FLAG_*):
 *   PAGING_PIN_UNMAPPED  the descriptor is not a page descriptor (bits 1:0 are
 *                        not 0b11): invalid, or the reserved 0b01 encoding;
 *   PAGING_PIN_DENIED    EL0 has no access (AP[1] clear), or the access writes
 *                        and the page is read-only (AP[2] set);
 *   PAGING_PIN_OK        EL0 may make the access; *out_frame is the frame the
 *                        descriptor names.
 * The descriptor decides alone because the user slot's table descriptors set
 * no hierarchical APTable restriction. Execute permission (UXN/PXN) is not an
 * access the kernel makes and is not consulted. */
static inline paging_pin_result_t
paging_aarch64_user_leaf_access(uint64_t desc, uint32_t needed_flags, uint64_t* out_frame) {
    if ((desc & (DESC_VALID | DESC_PAGE)) != (DESC_VALID | DESC_PAGE)) {
        return PAGING_PIN_UNMAPPED;
    }
    if (!(desc & DESC_AP_EL0) ||
        ((needed_flags & MEM_REGION_FLAG_WRITE) && (desc & DESC_AP_RDONLY))) {
        return PAGING_PIN_DENIED;
    }
    *out_frame = desc & DESC_OA_MASK;
    return PAGING_PIN_OK;
}

/* paging_collect_4k_in_root (paging.h) over the four-level tree whose level-0
 * table frame is l0_frame; `table` turns a table frame's physical address into
 * a pointer to its 512 descriptors.  A level-0 to level-2 descriptor that is
 * not a table descriptor (bits 1:0 not 0b11: invalid, or a 1 GiB or 2 MiB
 * block) skips the span it maps (paging_span_next); a level-3 descriptor is
 * reported when it is a page descriptor (bits 1:0 0b11).  The level-3 table's
 * descriptors are read in order up to the end of the table, the range, `max`
 * or the budget.  A step is one descent from level 0, which ends at a level-3
 * table or at the descriptor it skips, or one level-3 descriptor read; `table`
 * is called at most four times per step, and the walk returns after `budget`
 * steps with *cursor where it stopped.  No lock is taken here. */
static inline uint32_t paging_aarch64_collect_4k(volatile uint64_t* (*table)(uint64_t phys),
                                                 uint64_t l0_frame, uint64_t* cursor, uint64_t end,
                                                 uint64_t* virts, uint64_t* frames, uint32_t max,
                                                 uint32_t budget) {
    const uint64_t is_table = DESC_VALID | DESC_TABLE;
    uint64_t va = *cursor & ~0xFFFULL;
    uint32_t n = 0;
    uint32_t steps = 0;
    while (va < end && n < max && steps < budget) {
        steps++;
        uint64_t d = table(l0_frame)[(va >> 39) & 0x1FFu];
        if ((d & is_table) != is_table) {
            va = paging_span_next(va, 39, end);
            continue;
        }
        d = table(d & DESC_OA_MASK)[(va >> 30) & 0x1FFu];
        if ((d & is_table) != is_table) {
            va = paging_span_next(va, 30, end);
            continue;
        }
        d = table(d & DESC_OA_MASK)[(va >> 21) & 0x1FFu];
        if ((d & is_table) != is_table) {
            va = paging_span_next(va, 21, end);
            continue;
        }
        volatile uint64_t* l3 = table(d & DESC_OA_MASK);
        uint64_t l3_end = paging_span_next(va, 21, end);
        while (va < l3_end && n < max && steps < budget) {
            steps++;
            uint64_t page = l3[(va >> 12) & 0x1FFu];
            if ((page & (DESC_VALID | DESC_PAGE)) == (DESC_VALID | DESC_PAGE)) {
                virts[n] = va;
                frames[n] = page & DESC_OA_MASK;
                n++;
            }
            va = paging_span_next(va, 12, end);
        }
    }
    *cursor = va;
    return n;
}

#endif

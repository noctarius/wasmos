#include "block_buffer.h"

#include "physmap.h"
#include "physmem.h"

#include <string.h>

/* An empty range is accepted anywhere up to and including the end of the buffer:
 * offset == buf_bytes with len == 0 passes, since the check is on the exclusive
 * end. */
wasmos_error_code_t block_buffer_check_range(uint64_t offset, uint64_t len, uint64_t buf_bytes) {
    /* 64-bit throughout, with the sum guarded against its own overflow.  With
     * the zero-extended 32-bit values callers are required to pass, `end` cannot
     * wrap; the guard holds the bound even if that contract is broken. */
    uint64_t end = offset + len;

    if (end < offset || end > buf_bytes) {
        return WASMOS_ERR_BLOCK_RANGE;
    }
    return WASMOS_OK;
}

/* Bounds the START address only.  A buffer that begins below
 * BLOCK_BUFFER_PHYS_LIMIT but extends past it still passes here; pair this with
 * block_buffer_check_range against the buffer's own length to bound the far
 * end. */
wasmos_error_code_t block_buffer_check_phys(uint64_t phys) {
    if (phys == 0 || phys >= BLOCK_BUFFER_PHYS_LIMIT) {
        return WASMOS_ERR_BLOCK_ABOVE_4G;
    }
    return WASMOS_OK;
}

uint64_t block_buffer_alloc(uint64_t pages) {
    uint64_t phys = pfa_alloc_pages_below(pages, BLOCK_BUFFER_PHYS_LIMIT);
    if (phys != 0) {
        memset(phys_to_virt(phys), 0, (size_t)(pages * 0x1000ULL));
    }
    return phys;
}

/* native_lib_map.c - see native_lib_map.h. */
#include "native_lib_map.h"

#include "memory.h"
#include "paging.h"
#include "physmap.h"
#include "physmem.h"
#include "../../abi/generated/c/wasmos_status.h"

#define NLM_PAGE 4096ull
/* The floor JIT code, trampoline pages and ring-3 stacks are allocated above
 * (WARP_JIT_PHYS_MIN, warp_ring3.h): executable user frames stay out of the
 * zones linear memory and transfer buffers are taken from
 * (docs/architecture/31-warp-ring3-implementation.md, "Physical zone
 * allocation"). */
#define NLM_PHYS_MIN (256ull * 1024ull * 1024ull)

int32_t native_lib_place(const uint8_t* elf, uint32_t size, uint16_t machine, uint64_t base,
                         native_lib_mapping_t* out) {
    native_lib_mapping_t m = {0};
    out->phys = 0;
    out->pages = 0;
    int32_t rc = native_lib_parse(elf, size, machine, &m.image);
    if (rc != 0) {
        return rc;
    }
    m.base = base;
    m.pages = m.image.image_size / NLM_PAGE;
    m.phys = pfa_alloc_pages_above(m.pages, NLM_PHYS_MIN);
    if (m.phys == 0u) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    native_lib_load(&m.image, (uint8_t*)phys_to_virt(m.phys), base);
    *out = m;
    return 0;
}

uint8_t* native_lib_bytes(const native_lib_mapping_t* m) {
    return (uint8_t*)phys_to_virt(m->phys);
}

int32_t native_lib_map(const native_lib_mapping_t* m, uint64_t root) {
    paging_sync_instruction_cache(native_lib_bytes(m), m->image.image_size);
    for (uint64_t page = 0; page < m->pages; ++page) {
        uint32_t pf = native_lib_page_flags(&m->image, page);
        if (pf == 0u) {
            continue;
        }
        uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER;
        flags |= (pf & NATIVE_LIB_PF_W) ? MEM_REGION_FLAG_WRITE : 0u;
        flags |= (pf & NATIVE_LIB_PF_X) ? MEM_REGION_FLAG_EXEC : 0u;
        if (paging_map_4k_in_root(
                root, m->base + page * NLM_PAGE, m->phys + page * NLM_PAGE, flags) != 0) {
            return WASMOS_ERR_DL_LAYOUT;
        }
    }
    return 0;
}

void native_lib_unmap(const native_lib_mapping_t* m, uint64_t root) {
    if (m->phys != 0u) {
        (void)paging_unmap_range_in_root(root, m->base, m->pages * NLM_PAGE);
    }
}

void native_lib_release(native_lib_mapping_t* m) {
    if (m->phys != 0u) {
        pfa_free_pages(m->phys, m->pages);
    }
    m->phys = 0;
    m->pages = 0;
}

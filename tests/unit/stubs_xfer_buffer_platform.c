/* stubs_xfer_buffer_platform.c - host stand-ins for the two platform services
 * the xfer-buffer object registry needs: the physical frame allocator and the
 * framebuffer geometry.
 *
 * pfa_alloc_pages is a bump allocator that never reuses a range and refuses
 * only a zero page count and requests past a suite's limit
 * (g_stub_pfa_grants). Every object therefore gets a
 * distinct, page-aligned backing address for as long as the process runs,
 * which is what the identity/distinctness checks in the suite rely on; the
 * address-reuse path is out of reach here.
 *
 * Every page the bump allocator handed out carries a reference count with the
 * real allocator's rules (physmem.h): an allocation sets it to 1, a pin adds
 * one, a free drops one, and a frame is free again at 0. A free of a frame at 0
 * and a pin of a free frame are violations: counted in g_stub_pfa_violations
 * and otherwise ignored, where the kernel would panic or kill. A suite reads a
 * frame's count with stub_pfa_refcount to tell whether the frame is still
 * allocated.
 *
 * The reported framebuffer is a fixed 1024x768x4 (3 MiB) at a page-aligned
 * base, so it is also the intrinsic capacity a BUFFER_KIND_FRAMEBUFFER
 * acquire is bounded by. */
#include <stdint.h>
#include <stdlib.h>

#include "framebuffer.h"

/* First address the bump allocator hands out. 1 MiB, so a returned base is
 * never 0, which is the allocator's failure value. */
#define STUB_PHYS_FIRST 0x00100000ULL

/* Next address the bump allocator hands out, in bytes, page-aligned and only
 * ever increasing. */
static uint64_t g_next_phys = STUB_PHYS_FIRST;

/* Reference count of every page in [STUB_PHYS_FIRST, g_next_phys), indexed by
 * page number from STUB_PHYS_FIRST; grown with the bump pointer. */
static uint32_t* g_refcounts;
static uint64_t g_refcount_pages;

/* Pages pinned so far, summed over every call; a suite reads it to tell
 * whether an entry point took a frame reference, and how many pages it
 * covered. */
uint64_t g_stub_pinned_pages;

/* Frees of a frame already at 0 and pins of a free frame, summed over the run. */
uint64_t g_stub_pfa_violations;

/* The most references a frame carries, as in the real allocator (PFA_REF_MAX). */
#define STUB_PFA_REF_MAX 254u

/* The count slot of the page holding phys, or NULL for an address the bump
 * allocator never handed out. */
static uint32_t* refcount_slot(uint64_t phys) {
    if (phys < STUB_PHYS_FIRST) {
        return 0;
    }
    uint64_t index = (phys - STUB_PHYS_FIRST) / 4096u;
    return index < g_refcount_pages ? &g_refcounts[index] : 0;
}

/* References held on the page holding phys: 0 for a free page and for an
 * address never handed out. */
uint32_t stub_pfa_refcount(uint64_t phys) {
    uint32_t* slot = refcount_slot(phys);
    return slot ? *slot : 0u;
}

/* Allocations pfa_alloc_pages still grants, or -1 for no limit (the default).
 * A suite that needs an out-of-memory path sets it: each granted allocation
 * counts it down, and at 0 every request is refused. */
int64_t g_stub_pfa_grants = -1;

/* Base of the last run pfa_alloc_pages handed out, 0 before the first. */
uint64_t g_stub_pfa_last_base;

/* Returns the base of a fresh run of `pages` 4 KiB pages, each holding one
 * reference, or 0 -- the failure value the real allocator uses -- for
 * pages == 0 and once g_stub_pfa_grants has run out. There is no free pool to
 * exhaust otherwise. The range is not zeroed and its contents are undefined;
 * nothing maps it, so the address is an identity token rather than memory a
 * test may dereference. A host allocation failure aborts the suite. */
uint64_t pfa_alloc_pages(uint64_t pages) {
    uint64_t base = g_next_phys;

    if (pages == 0 || g_stub_pfa_grants == 0) {
        return 0;
    }
    if (g_stub_pfa_grants > 0) {
        g_stub_pfa_grants--;
    }
    g_stub_pfa_last_base = base;
    uint64_t first = g_refcount_pages;
    uint32_t* grown = malloc((size_t)(first + pages) * sizeof(uint32_t));
    if (!grown) {
        abort();
    }
    for (uint64_t i = 0; i < first; i++) {
        grown[i] = g_refcounts[i];
    }
    free(g_refcounts);
    g_refcounts = grown;
    g_refcount_pages = first + pages;
    for (uint64_t i = 0; i < pages; i++) {
        g_refcounts[first + i] = 1u;
    }
    g_next_phys += pages * 4096u;
    return base;
}

/* Pages handed out through pfa_alloc_pages_zeroed, summed over the run; a suite
 * reads it to tell whether an entry point asked for zeroed frames, and how
 * many. */
uint64_t g_stub_zeroed_pages;

/* pfa_alloc_pages for a caller that needs the frames zeroed. Nothing maps the
 * stub's addresses, so the zeroing itself is not performed here; the request is
 * counted in g_stub_zeroed_pages (the real zeroing is test_physmem's). */
uint64_t pfa_alloc_pages_zeroed(uint64_t pages) {
    uint64_t base = pfa_alloc_pages(pages);
    if (base != 0) {
        g_stub_zeroed_pages += pages;
    }
    return base;
}

/* Drops one reference on each page; a page at 0 is free. A page already at 0 is
 * a double free: counted in g_stub_pfa_violations and left at 0. An address the
 * bump allocator never handed out passes through, like a frame outside the real
 * allocator's tracked window. */
void pfa_free_pages(uint64_t base, uint64_t pages) {
    for (uint64_t i = 0; i < pages; i++) {
        uint32_t* slot = refcount_slot(base + i * 4096u);
        if (!slot) {
            continue;
        }
        if (*slot == 0u) {
            g_stub_pfa_violations++;
            continue;
        }
        (*slot)--;
    }
}

/* Takes one reference on the page holding phys when it can carry one: 1, or 0
 * for a free page, a page at STUB_PFA_REF_MAX and an address never handed out,
 * like the real pfa_try_pin_page. A refusal is not a violation. */
int pfa_try_pin_page(uint64_t phys) {
    uint32_t* slot = refcount_slot(phys);
    if (!slot || *slot == 0u || *slot >= STUB_PFA_REF_MAX) {
        return 0;
    }
    (*slot)++;
    g_stub_pinned_pages++;
    return 1;
}

/* Sets the reference count of the page holding phys, for a case that needs a
 * frame the allocator would refuse another reference on. */
void stub_pfa_set_refcount(uint64_t phys, uint32_t count) {
    uint32_t* slot = refcount_slot(phys);
    if (slot) {
        *slot = count;
    }
}

/* Takes one reference on each page. A free page and a page at STUB_PFA_REF_MAX
 * are violations: counted in g_stub_pfa_violations, and the call ends there,
 * leaving the pages after it alone -- as the real pfa_pin_pages does. */
void pfa_pin_pages(uint64_t base, uint64_t pages) {
    g_stub_pinned_pages += pages;
    for (uint64_t i = 0; i < pages; i++) {
        uint32_t* slot = refcount_slot(base + i * 4096u);
        if (!slot) {
            continue;
        }
        if (*slot == 0u || *slot >= STUB_PFA_REF_MAX) {
            g_stub_pfa_violations++;
            return;
        }
        (*slot)++;
    }
}

/* Fills *out with the fixed geometry above and returns WASMOS_OK (0), or
 * WASMOS_INVAL (-1) for a NULL out. A framebuffer is always reported, so the
 * real function's WASMOS_ERR_FRAMEBUFFER_NOT_PRESENT arm -- and any caller
 * fallback behind it -- is unreachable in these suites. The base address names
 * no mapped memory: it bounds a framebuffer-kind acquire and must not be
 * dereferenced. */
int framebuffer_get_info(framebuffer_info_t* out) {
    if (!out) {
        return -1;
    }
    out->framebuffer_base = 0x04000000ULL;
    out->framebuffer_size = 1024u * 768u * 4u;
    out->framebuffer_width = 1024u;
    out->framebuffer_height = 768u;
    out->framebuffer_stride = 1024u * 4u;
    out->framebuffer_gop_pixel_format = 0u;
    return 0;
}

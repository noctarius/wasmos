/* native_image.h - the checks a native ELF image passes before the ring-3
 * loader (native_driver_load_ring3, native_driver.c) maps any of it, and the
 * plan of what it maps. Pure functions over the image's bytes: no allocation,
 * no address space, so the host tests run them as the kernel does
 * (tests/unit/test_native_image.c).
 * docs/architecture/11-ring3-isolation-and-separation.md, "Native Service
 * Isolation", owns the rules. */
#ifndef WASMOS_KERNEL_NATIVE_IMAGE_H
#define WASMOS_KERNEL_NATIVE_IMAGE_H

#include <stdint.h>

/* The most program headers a ring-3 image may carry; the page-sharing check
 * compares every pair of loadable segments. */
#define NATIVE_IMAGE_MAX_PHDRS 32u

/* ELF p_flags bits (ELF-64 Object File Format, "Segment Permissions"). */
#define NATIVE_IMAGE_PF_X 1u
#define NATIVE_IMAGE_PF_W 2u
#define NATIVE_IMAGE_PF_R 4u

/* One run of whole pages of a segment that shares its permissions: what the
 * loader backs with frames of its own and records as one user region. */
typedef struct {
    uint64_t page_va;    /* first page, page-aligned */
    uint64_t pages;      /* number of pages, > 0 */
    uint64_t file_va;    /* user VA of the first file byte inside the run */
    uint64_t file_off;   /* offset of that byte in the image */
    uint64_t file_bytes; /* file bytes inside the run, 0 for a run of zeros */
    uint32_t pf_flags;   /* NATIVE_IMAGE_PF_*; W is dropped from RELRO pages */
} native_image_piece_t;

/* Checks the ELF image elf/size as a ring-3 executable for ELF machine
 * `machine` whose segments must lie in [window_base, window_base +
 * window_size). Returns 0 and stores the entry point in *out_entry, or -1 with
 * *why (when `why` is not NULL) naming the first rule it breaks:
 *   - not an ELF64 executable (ET_EXEC) of `machine`, or a program-header
 *     table that is not inside the image or has more than
 *     NATIVE_IMAGE_MAX_PHDRS entries;
 *   - a PT_LOAD segment whose file bytes are not inside the image, whose file
 *     size exceeds its memory size, that lies outside the window, that is
 *     both writable and executable, that is not readable (no PF_R: neither
 *     page-table format can map a user page present but unreadable), or that
 *     shares a page with another;
 *   - a second PT_GNU_RELRO, or one that is not inside one writable PT_LOAD
 *     segment or that starts inside a page after bytes of that segment (a
 *     start inside a page is accepted where the segment starts too, as lld
 *     lays it out);
 *   - an entry point outside every executable segment;
 *   - no loadable segment at all. */
int native_image_check_ring3(const uint8_t* elf, uint32_t size, uint16_t machine,
                             uint64_t window_base, uint64_t window_size, uint64_t* out_entry,
                             const char** why);

/* The runs of pages the image checked by native_image_check_ring3 maps, in
 * program-header order: each PT_LOAD segment is one run, or up to three where
 * the PT_GNU_RELRO range covers some of its pages -- those are a run of their
 * own without W, as a dynamic loader's mprotect would leave them (from the
 * page the range starts in to its end rounded down to a page). Calls `emit` once per
 * run and stops at the first non-zero return, which it returns; 0 when every
 * run was emitted. The image must have passed the check. */
int native_image_plan_ring3(const uint8_t* elf, uint32_t size,
                            int (*emit)(const native_image_piece_t* piece, void* ctx), void* ctx);

#endif

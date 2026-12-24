/* native_image.c - ring-3 native image checks and load plan. Contract:
 * native_image.h. Layouts: ELF-64 Object File Format, "ELF Header" and
 * "Program Header". */
#include "native_image.h"

#include <stddef.h>

#define NI_ELFCLASS64 2u
#define NI_ET_EXEC 2u
#define NI_PT_LOAD 1u
#define NI_PT_GNU_RELRO 0x6474e552u
#define NI_PAGE 0x1000ULL

typedef struct {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} ni_ehdr_t;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} ni_phdr_t;

_Static_assert(sizeof(ni_ehdr_t) == 64, "ELF64 header is 64 bytes");
_Static_assert(sizeof(ni_phdr_t) == 56, "ELF64 program header is 56 bytes");

static const ni_phdr_t* ni_phdr(const uint8_t* elf, uint16_t i) {
    const ni_ehdr_t* hdr = (const ni_ehdr_t*)(const void*)elf;
    return (const ni_phdr_t*)(const void*)(elf + hdr->e_phoff + (uint64_t)i * sizeof(ni_phdr_t));
}

static uint64_t ni_page_down(uint64_t va) {
    return va & ~(NI_PAGE - 1ULL);
}

static int ni_refuse(const char** why, const char* reason) {
    if (why) {
        *why = reason;
    }
    return -1;
}

/* The PT_GNU_RELRO header, or NULL when there is none. The check refuses a
 * second one. */
static const ni_phdr_t* ni_relro(const uint8_t* elf) {
    const ni_ehdr_t* hdr = (const ni_ehdr_t*)(const void*)elf;
    for (uint16_t i = 0; i < hdr->e_phnum; ++i) {
        const ni_phdr_t* ph = ni_phdr(elf, i);
        if (ph->p_type == NI_PT_GNU_RELRO) {
            return ph;
        }
    }
    return NULL;
}

/* Contract on the declaration in native_image.h. */
int native_image_check_ring3(const uint8_t* elf, uint32_t size, uint16_t machine,
                             uint64_t window_base, uint64_t window_size, uint64_t* out_entry,
                             const char** why) {
    if (!elf || !out_entry || size < sizeof(ni_ehdr_t)) {
        return ni_refuse(why, "not an ELF image");
    }
    const ni_ehdr_t* hdr = (const ni_ehdr_t*)(const void*)elf;
    if (hdr->e_ident[0] != 0x7fu || hdr->e_ident[1] != 'E' || hdr->e_ident[2] != 'L' ||
        hdr->e_ident[3] != 'F' || hdr->e_ident[4] != NI_ELFCLASS64) {
        return ni_refuse(why, "not an ELF64 image");
    }
    if (hdr->e_type != NI_ET_EXEC || hdr->e_machine != machine) {
        return ni_refuse(why, "not an executable for this machine");
    }
    if (hdr->e_phentsize != sizeof(ni_phdr_t) || hdr->e_phnum == 0 ||
        hdr->e_phnum > NATIVE_IMAGE_MAX_PHDRS || hdr->e_phoff > (uint64_t)size ||
        (uint64_t)hdr->e_phnum * sizeof(ni_phdr_t) > (uint64_t)size - hdr->e_phoff) {
        return ni_refuse(why, "program-header table outside the image");
    }
    if (window_size == 0 || window_base > UINT64_MAX - window_size) {
        return ni_refuse(why, "no image window");
    }
    const uint64_t window_end = window_base + window_size;
    uint32_t loads = 0;
    int entry_found = 0;
    const ni_phdr_t* relro = NULL;
    for (uint16_t i = 0; i < hdr->e_phnum; ++i) {
        const ni_phdr_t* ph = ni_phdr(elf, i);
        if (ph->p_type == NI_PT_GNU_RELRO) {
            if (relro) {
                return ni_refuse(why, "two RELRO ranges");
            }
            relro = ph;
            continue;
        }
        if (ph->p_type != NI_PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz) {
            return ni_refuse(why, "segment file size exceeds its memory size");
        }
        if (ph->p_offset > (uint64_t)size || ph->p_filesz > (uint64_t)size - ph->p_offset) {
            return ni_refuse(why, "segment outside the file");
        }
        if (ph->p_vaddr < window_base || ph->p_vaddr >= window_end ||
            ph->p_memsz > window_end - ph->p_vaddr) {
            return ni_refuse(why, "segment outside the image window");
        }
        if ((ph->p_flags & NATIVE_IMAGE_PF_W) && (ph->p_flags & NATIVE_IMAGE_PF_X)) {
            return ni_refuse(why, "segment writable and executable");
        }
        /* Neither page-table format has a present user page that cannot be
         * read, so a segment without PF_R could not be mapped as it asks. */
        if ((ph->p_flags & NATIVE_IMAGE_PF_R) == 0) {
            return ni_refuse(why, "segment not readable");
        }
        const uint64_t lo = ni_page_down(ph->p_vaddr);
        const uint64_t hi = ni_page_down(ph->p_vaddr + ph->p_memsz - 1u) + NI_PAGE;
        for (uint16_t j = 0; j < i; ++j) {
            const ni_phdr_t* other = ni_phdr(elf, j);
            if (other->p_type != NI_PT_LOAD || other->p_memsz == 0) {
                continue;
            }
            const uint64_t olo = ni_page_down(other->p_vaddr);
            const uint64_t ohi = ni_page_down(other->p_vaddr + other->p_memsz - 1u) + NI_PAGE;
            if (lo < ohi && olo < hi) {
                return ni_refuse(why, "segments share a page");
            }
        }
        if ((ph->p_flags & NATIVE_IMAGE_PF_X) && hdr->e_entry >= ph->p_vaddr &&
            hdr->e_entry - ph->p_vaddr < ph->p_memsz) {
            entry_found = 1;
        }
        ++loads;
    }
    if (loads == 0) {
        return ni_refuse(why, "no loadable segment");
    }
    if (relro && relro->p_memsz != 0) {
        const ni_phdr_t* seg = NULL;
        for (uint16_t i = 0; i < hdr->e_phnum; ++i) {
            const ni_phdr_t* ph = ni_phdr(elf, i);
            if (ph->p_type == NI_PT_LOAD && (ph->p_flags & NATIVE_IMAGE_PF_W) &&
                relro->p_vaddr >= ph->p_vaddr && relro->p_memsz <= ph->p_memsz &&
                relro->p_vaddr - ph->p_vaddr <= ph->p_memsz - relro->p_memsz) {
                seg = ph;
                break;
            }
        }
        if (!seg) {
            return ni_refuse(why, "RELRO range outside a writable segment");
        }
        /* Write is dropped from the whole page the range starts in. That
         * takes it from no other byte when the range starts on a page (GNU
         * ld) or where its segment starts (lld, which page-aligns only the
         * end): no other segment shares that page. */
        if ((relro->p_vaddr & (NI_PAGE - 1ULL)) != 0 && relro->p_vaddr != seg->p_vaddr) {
            return ni_refuse(why, "RELRO range starts inside a page after bytes of its segment");
        }
    }
    if (!entry_found) {
        return ni_refuse(why, "entry point outside every executable segment");
    }
    *out_entry = hdr->e_entry;
    return 0;
}

/* Emits the run [lo, hi) of segment `ph` with `pf_flags`, when it is not
 * empty. */
static int ni_emit(const ni_phdr_t* ph, uint64_t lo, uint64_t hi, uint32_t pf_flags,
                   int (*emit)(const native_image_piece_t* piece, void* ctx), void* ctx) {
    if (hi <= lo) {
        return 0;
    }
    native_image_piece_t piece = {lo, (hi - lo) / NI_PAGE, 0, 0, 0, pf_flags};
    const uint64_t file_lo = ph->p_vaddr > lo ? ph->p_vaddr : lo;
    const uint64_t file_end = ph->p_vaddr + ph->p_filesz;
    const uint64_t file_hi = file_end < hi ? file_end : hi;
    if (file_hi > file_lo) {
        piece.file_va = file_lo;
        piece.file_off = ph->p_offset + (file_lo - ph->p_vaddr);
        piece.file_bytes = file_hi - file_lo;
    }
    return emit(&piece, ctx);
}

/* Contract on the declaration in native_image.h. */
int native_image_plan_ring3(const uint8_t* elf, uint32_t size,
                            int (*emit)(const native_image_piece_t* piece, void* ctx), void* ctx) {
    (void)size;
    const ni_ehdr_t* hdr = (const ni_ehdr_t*)(const void*)elf;
    const ni_phdr_t* relro = ni_relro(elf);
    for (uint16_t i = 0; i < hdr->e_phnum; ++i) {
        const ni_phdr_t* ph = ni_phdr(elf, i);
        if (ph->p_type != NI_PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        const uint64_t lo = ni_page_down(ph->p_vaddr);
        const uint64_t hi = ni_page_down(ph->p_vaddr + ph->p_memsz - 1u) + NI_PAGE;
        uint64_t ro_lo = hi;
        uint64_t ro_hi = hi;
        if (relro && relro->p_memsz != 0 && (ph->p_flags & NATIVE_IMAGE_PF_W) &&
            relro->p_vaddr >= ph->p_vaddr && relro->p_vaddr < ph->p_vaddr + ph->p_memsz) {
            ro_lo = ni_page_down(relro->p_vaddr);
            ro_hi = ni_page_down(relro->p_vaddr + relro->p_memsz);
            if (ro_hi <= ro_lo) {
                ro_lo = hi;
                ro_hi = hi;
            }
        }
        int rc = ni_emit(ph, lo, ro_lo, ph->p_flags, emit, ctx);
        if (rc == 0) {
            rc = ni_emit(ph, ro_lo, ro_hi, ph->p_flags & ~NATIVE_IMAGE_PF_W, emit, ctx);
        }
        if (rc == 0) {
            rc = ni_emit(ph, ro_hi, hi, ph->p_flags, emit, ctx);
        }
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

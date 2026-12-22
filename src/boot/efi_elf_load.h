/* efi_elf_load.h - copies the kernel ELF's PT_LOAD segments to their physical
 * load addresses (p_paddr) in pages allocated from the firmware.
 *
 * Every segment's pages are allocated with the EFI_MEMORY_TYPE that matches
 * its permissions: EfiLoaderCode for an executable segment (PF_X), and
 * EfiLoaderData otherwise. The jump to e_entry is fetched through the
 * firmware's page tables, which stay installed after ExitBootServices until
 * the kernel replaces them. A firmware that applies a DXE NX memory-protection
 * policy maps EfiLoaderData execute-never in those tables (edk2
 * PcdDxeNxMemoryProtectionPolicy), so kernel code in EfiLoaderData pages takes an instruction abort
 * at entry. The kernel keeps both loader types reserved for its lifetime (physmem.c).
 *
 * Header-only and reached through EFI_BOOT_SERVICES alone, so a host test can
 * stand in for the firmware (tests/unit/test_efi_elf_load.c). */
#ifndef WASMOS_BOOT_EFI_ELF_LOAD_H
#define WASMOS_BOOT_EFI_ELF_LOAD_H

#include "elf.h"
#include "uefi.h"

/* Most distinct page runs efi_load_elf_segments tracks for one image. */
#define EFI_ELF_LOAD_MAX_RUNS 16u

/* Called once per segment after its bytes are written, with the segment's
 * destination and p_memsz, to make them visible to instruction fetch. */
typedef void (*efi_elf_segment_sync_fn)(const void* addr, UINTN len);

/* Loads every PT_LOAD segment of the ELF image at `image` (`size` bytes):
 * allocates its pages at p_paddr rounded down to 4 KiB (anywhere when that is
 * 0), copies p_filesz bytes, zero-fills up to p_memsz and calls `sync`.
 *
 * Two segments can share a page once their bases are rounded down, and
 * AllocatePages(EFI_ALLOCATE_ADDRESS) fails on pages already taken, so a
 * segment whose base falls inside a run an earlier segment allocated is
 * copied into that run without a new allocation. Only the base is tested: a
 * segment that starts inside a prior run and extends past its end leaves that
 * tail unallocated. An executable segment that starts inside an EfiLoaderData
 * run would execute from pages the firmware may map execute-never, and is
 * refused.
 *
 * Returns EFI_SUCCESS, EFI_LOAD_ERROR for a program-header table or segment
 * outside the image, a segment with p_filesz > p_memsz (its pages are sized by
 * p_memsz) or an executable segment in an EfiLoaderData run,
 * EFI_INVALID_PARAMETER for more than EFI_ELF_LOAD_MAX_RUNS runs, or the
 * status of a failed AllocatePages. Runs allocated before a failure stay
 * allocated.
 *
 * TODO(#732): free the runs this call allocated when it fails; they stay held
 * as loader memory until the firmware resets. */
static inline EFI_STATUS efi_load_elf_segments(EFI_BOOT_SERVICES* bs, const void* image, UINTN size,
                                               efi_elf_segment_sync_fn sync) {
    const Elf64_Ehdr* ehdr = (const Elf64_Ehdr*)image;
    UINTN phdrs_end = (UINTN)ehdr->e_phoff + (UINTN)ehdr->e_phnum * sizeof(Elf64_Phdr);
    if (ehdr->e_phoff >= size || phdrs_end > size) {
        return EFI_LOAD_ERROR;
    }
    const Elf64_Phdr* phdrs = (const Elf64_Phdr*)((const UINT8*)image + ehdr->e_phoff);
    UINT64 run_base[EFI_ELF_LOAD_MAX_RUNS];
    UINT64 run_pages[EFI_ELF_LOAD_MAX_RUNS];
    UINTN run_type[EFI_ELF_LOAD_MAX_RUNS];
    UINTN run_count = 0;
    for (UINT16 i = 0; i < ehdr->e_phnum; ++i) {
        const Elf64_Phdr* ph = &phdrs[i];
        if (ph->p_type != PT_LOAD) {
            continue;
        }
        if (ph->p_offset > size || ph->p_filesz > size - ph->p_offset ||
            ph->p_filesz > ph->p_memsz) {
            return EFI_LOAD_ERROR;
        }
        UINTN memory_type = (ph->p_flags & PF_X) ? EFI_LOADER_CODE : EFI_LOADER_DATA;
        UINT64 page_offset = ph->p_paddr & 0xFFFu;
        UINT64 dest = ph->p_paddr - page_offset;
        UINT64 pages = (ph->p_memsz + page_offset + 0xFFFu) / 0x1000u;

        UINTN run = run_count;
        for (UINTN j = 0; j < run_count; ++j) {
            if (dest >= run_base[j] && dest < run_base[j] + run_pages[j] * 0x1000u) {
                run = j;
                break;
            }
        }
        /* TODO(#732): a segment that starts inside run `run` but extends past
         * its end is copied without its tail pages allocated, so the copy
         * writes into memory the firmware still considers free. */
        if (run < run_count) {
            if (memory_type == EFI_LOADER_CODE && run_type[run] != EFI_LOADER_CODE) {
                return EFI_LOAD_ERROR;
            }
        } else {
            if (run_count >= EFI_ELF_LOAD_MAX_RUNS) {
                return EFI_INVALID_PARAMETER;
            }
            UINTN alloc_type = dest ? EFI_ALLOCATE_ADDRESS : EFI_ALLOCATE_ANY_PAGES;
            EFI_STATUS status = bs->AllocatePages(alloc_type, memory_type, (UINTN)pages, &dest);
            if (EFI_ERROR(status)) {
                return status;
            }
            run_base[run_count] = dest;
            run_pages[run_count] = pages;
            run_type[run_count] = memory_type;
            run_count++;
        }

        UINT8* dst = (UINT8*)(UINTN)dest + page_offset;
        const UINT8* src = (const UINT8*)image + ph->p_offset;
        for (UINT64 b = 0; b < ph->p_filesz; ++b) {
            dst[b] = src[b];
        }
        for (UINT64 b = ph->p_filesz; b < ph->p_memsz; ++b) {
            dst[b] = 0;
        }
        sync(dst, (UINTN)ph->p_memsz);
    }
    return EFI_SUCCESS;
}

#endif

/* The kernel ELF segment loader (src/boot/efi_elf_load.h), run against a fake
 * firmware that records each AllocatePages call's EFI memory type and backs
 * "physical" addresses with a host arena.
 *
 * Regression: #702 -- the loader allocated every PT_LOAD segment as
 * EfiLoaderData, kernel code included. edk2 2025.02 (Debian trixie AAVMF)
 * maps EfiLoaderData execute-never in the page tables still live at the jump
 * to e_entry, so the kernel took an instruction abort at its first
 * instruction (ESR 0x8600000e, FAR = e_entry). Executable segments belong in
 * EfiLoaderCode pages. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "efi_elf_load.h"

#define PAGE ((UINT64)0x1000)
#define ARENA_PAGES 32u
#define PF_W 0x2u
#define PF_R 0x4u

typedef struct {
    UINT64 base;
    UINTN pages;
    UINTN type;
} run_t;

static UINT8* g_arena;
static run_t g_runs[32];
static int g_run_count;
static int g_sync_calls;
static const void* g_sync_addr[32];
static UINTN g_sync_len[32];

static UINT64 phys(UINT64 offset) {
    return (UINT64)(UINTN)g_arena + offset;
}

/* EFI_ALLOCATE_ADDRESS inside the arena, refusing pages already allocated, as
 * the firmware's AllocatePages does (EFI_NOT_FOUND). */
static EFI_STATUS EFIAPI fake_allocate_pages(UINTN alloc_type, UINTN memory_type, UINTN pages,
                                             UINT64* memory) {
    assert(alloc_type == EFI_ALLOCATE_ADDRESS);
    UINT64 base = *memory;
    UINT64 end = base + pages * PAGE;
    assert(base % PAGE == 0);
    assert(base >= phys(0) && end <= phys(ARENA_PAGES * PAGE));
    for (int i = 0; i < g_run_count; ++i) {
        UINT64 run_end = g_runs[i].base + g_runs[i].pages * PAGE;
        if (base < run_end && g_runs[i].base < end) {
            return EFI_NOT_FOUND;
        }
    }
    g_runs[g_run_count++] = (run_t){base, pages, memory_type};
    return EFI_SUCCESS;
}

static void fake_sync(const void* addr, UINTN len) {
    g_sync_addr[g_sync_calls] = addr;
    g_sync_len[g_sync_calls] = len;
    ++g_sync_calls;
}

static EFI_BOOT_SERVICES g_bs;

static void firmware_reset(void) {
    if (!g_arena) {
        g_arena = aligned_alloc(PAGE, ARENA_PAGES * PAGE);
        assert(g_arena);
    }
    memset(g_arena, 0xA5, ARENA_PAGES * PAGE);
    memset(&g_bs, 0, sizeof(g_bs));
    g_bs.AllocatePages = fake_allocate_pages;
    g_run_count = 0;
    g_sync_calls = 0;
}

/* The EFI memory type of the run holding physical address `addr`, or -1. */
static long type_at(UINT64 addr) {
    for (int i = 0; i < g_run_count; ++i) {
        if (addr >= g_runs[i].base && addr < g_runs[i].base + g_runs[i].pages * PAGE) {
            return (long)g_runs[i].type;
        }
    }
    return -1;
}

typedef struct {
    UINT64 paddr_offset; /* into the arena */
    UINT64 filesz;
    UINT64 memsz;
    UINT32 flags;
    UINT8 fill; /* every file byte of the segment */
} seg_t;

/* An ELF image: header, program headers, then each segment's file bytes. */
typedef struct {
    UINT8 bytes[4096];
    UINTN size;
} image_t;

static void build_image(image_t* img, const seg_t* segs, int count, UINT64 entry_offset) {
    memset(img, 0, sizeof(*img));
    Elf64_Ehdr* ehdr = (Elf64_Ehdr*)img->bytes;
    memcpy(ehdr->e_ident, "\177ELF", 4);
    ehdr->e_entry = phys(entry_offset);
    ehdr->e_phoff = sizeof(Elf64_Ehdr);
    ehdr->e_phnum = (UINT16)count;
    Elf64_Phdr* ph = (Elf64_Phdr*)(img->bytes + ehdr->e_phoff);
    UINTN cursor = sizeof(Elf64_Ehdr) + (UINTN)count * sizeof(Elf64_Phdr);
    for (int i = 0; i < count; ++i) {
        ph[i].p_type = PT_LOAD;
        ph[i].p_flags = segs[i].flags;
        ph[i].p_offset = cursor;
        ph[i].p_paddr = phys(segs[i].paddr_offset);
        ph[i].p_vaddr = ph[i].p_paddr;
        ph[i].p_filesz = segs[i].filesz;
        ph[i].p_memsz = segs[i].memsz;
        assert(cursor + segs[i].filesz <= sizeof(img->bytes));
        memset(img->bytes + cursor, segs[i].fill, (size_t)segs[i].filesz);
        cursor += (UINTN)segs[i].filesz;
    }
    img->size = cursor;
}

/* The aarch64 kernel's layout: a bootstrap text segment with its init_array
 * in the same page, a bootstrap bss, then text, rodata, data and bss. */
static const seg_t k_kernel_like[] = {
    {0x0000, 0x2e8, 0x2e8, PF_R | PF_X, 0x11},
    {0x02e8, 0x18, 0x18, PF_R | PF_W, 0x22},
    {0x1000, 0, 0x3000, PF_R | PF_W, 0},
    {0x4000, 0x300, 0x1800, PF_R | PF_X, 0x33},
    {0x6000, 0x100, 0x100, PF_R, 0x44},
    {0x7000, 0x80, 0x80, PF_R | PF_W, 0x55},
    {0x8000, 0, 0x2000, PF_R | PF_W, 0},
};

static void test_the_entry_point_is_in_loader_code_pages(void) {
    firmware_reset();
    image_t img;
    build_image(&img, k_kernel_like, 7, 0);
    assert(efi_load_elf_segments(&g_bs, img.bytes, img.size, fake_sync) == EFI_SUCCESS);
    const Elf64_Ehdr* ehdr = (const Elf64_Ehdr*)img.bytes;
    assert(type_at(ehdr->e_entry) == EFI_LOADER_CODE);
}

static void test_each_run_takes_the_type_of_the_segment_that_starts_it(void) {
    firmware_reset();
    image_t img;
    build_image(&img, k_kernel_like, 7, 0);
    assert(efi_load_elf_segments(&g_bs, img.bytes, img.size, fake_sync) == EFI_SUCCESS);
    /* The init_array shares the bootstrap text's page, so six runs. */
    assert(g_run_count == 6);
    assert(type_at(phys(0x0000)) == EFI_LOADER_CODE);
    assert(type_at(phys(0x1000)) == EFI_LOADER_DATA);
    assert(type_at(phys(0x4000)) == EFI_LOADER_CODE);
    assert(type_at(phys(0x5000)) == EFI_LOADER_CODE);
    assert(type_at(phys(0x6000)) == EFI_LOADER_DATA);
    assert(type_at(phys(0x7000)) == EFI_LOADER_DATA);
    assert(type_at(phys(0x9000)) == EFI_LOADER_DATA);
}

static void test_file_bytes_are_copied_and_the_rest_zeroed(void) {
    firmware_reset();
    image_t img;
    build_image(&img, k_kernel_like, 7, 0);
    assert(efi_load_elf_segments(&g_bs, img.bytes, img.size, fake_sync) == EFI_SUCCESS);
    for (int i = 0; i < 7; ++i) {
        const seg_t* s = &k_kernel_like[i];
        const UINT8* p = g_arena + s->paddr_offset;
        for (UINT64 b = 0; b < s->memsz; ++b) {
            assert(p[b] == (b < s->filesz ? s->fill : 0));
        }
    }
    assert(g_sync_calls == 7);
    for (int i = 0; i < 7; ++i) {
        assert(g_sync_addr[i] == g_arena + k_kernel_like[i].paddr_offset);
        assert(g_sync_len[i] == k_kernel_like[i].memsz);
    }
}

static void test_code_starting_in_a_data_run_is_refused(void) {
    firmware_reset();
    static const seg_t segs[] = {
        {0x0000, 0x100, 0x100, PF_R | PF_W, 0x22},
        {0x0100, 0x100, 0x100, PF_R | PF_X, 0x11},
    };
    image_t img;
    build_image(&img, segs, 2, 0x100);
    assert(efi_load_elf_segments(&g_bs, img.bytes, img.size, fake_sync) == EFI_LOAD_ERROR);
}

static void test_a_segment_outside_the_image_is_refused(void) {
    firmware_reset();
    static const seg_t segs[] = {{0x0000, 0x100, 0x100, PF_R | PF_X, 0x11}};
    image_t img;
    build_image(&img, segs, 1, 0);
    assert(efi_load_elf_segments(&g_bs, img.bytes, img.size - 1, fake_sync) == EFI_LOAD_ERROR);
    assert(efi_load_elf_segments(&g_bs, img.bytes, sizeof(Elf64_Ehdr), fake_sync) ==
           EFI_LOAD_ERROR);
    assert(g_run_count == 0);
}

/* p_memsz sizes the allocation, so file bytes past it would be written beyond
 * the segment's pages. */
static void test_file_bytes_beyond_memsz_are_refused(void) {
    firmware_reset();
    static const seg_t segs[] = {{0x0F00, 0x200, 0x100, PF_R | PF_X, 0x11}};
    image_t img;
    build_image(&img, segs, 1, 0x0F00);
    assert(efi_load_elf_segments(&g_bs, img.bytes, img.size, fake_sync) == EFI_LOAD_ERROR);
    assert(g_run_count == 0);
    assert(g_arena[0x1000] == 0xA5);
}

static void test_more_runs_than_the_limit_are_refused_before_allocating(void) {
    firmware_reset();
    seg_t segs[EFI_ELF_LOAD_MAX_RUNS + 1];
    for (UINT64 i = 0; i < EFI_ELF_LOAD_MAX_RUNS + 1; ++i) {
        segs[i] = (seg_t){i * PAGE, 0x10, 0x10, PF_R | PF_W, 0x22};
    }
    image_t img;
    build_image(&img, segs, (int)(EFI_ELF_LOAD_MAX_RUNS + 1), 0);
    assert(efi_load_elf_segments(&g_bs, img.bytes, img.size, fake_sync) == EFI_INVALID_PARAMETER);
    assert(g_run_count == (int)EFI_ELF_LOAD_MAX_RUNS);
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_the_entry_point_is_in_loader_code_pages),
        WASMOS_TEST_CASE(test_each_run_takes_the_type_of_the_segment_that_starts_it),
        WASMOS_TEST_CASE(test_file_bytes_are_copied_and_the_rest_zeroed),
        WASMOS_TEST_CASE(test_code_starting_in_a_data_run_is_refused),
        WASMOS_TEST_CASE(test_a_segment_outside_the_image_is_refused),
        WASMOS_TEST_CASE(test_file_bytes_beyond_memsz_are_refused),
        WASMOS_TEST_CASE(test_more_runs_than_the_limit_are_refused_before_allocating),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    free(g_arena);
    printf("test_efi_elf_load: ok\n");
    return 0;
}

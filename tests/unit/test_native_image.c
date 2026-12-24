/* Host unit test for the ring-3 native image checks and load plan
 * (src/kernel/native_image.c, native_image.h) -- the rules an image passes
 * before native_driver_load_ring3 maps any of it.
 *
 * The fixture is an ET_EXEC image built byte by byte, laid out as the linker
 * lays out a ring-3 image at MM_USER_IMAGE_BASE: three PT_LOAD segments, the
 * headers R, code R+X and data R+W, each on pages of its own. Each refusal
 * case alters one field of it, so every case fails if the check it names is
 * taken out. Each case returns 0 to pass or __LINE__ to fail
 * (test_shuffle.h). */

#include "native_image.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#define EM_TEST 183u
#define WINDOW 0x8800000000ull
#define WINDOW_SIZE 0x100000000ull
#define PAGE 0x1000u
#define PHOFF 0x40u
#define PHDR_SIZE 56u
#define PT_LOAD 1u
#define PT_GNU_RELRO 0x6474e552u
#define FILE_SIZE (3u * PAGE)
/* Segment layout: [0] headers at WINDOW, [1] code at WINDOW + 0x10000,
 * [2] data at WINDOW + 0x20000 with 0x100 file bytes and 0x1800 of memory. */
#define CODE_VA (WINDOW + 0x10000u)
#define DATA_VA (WINDOW + 0x20000u)
#define ENTRY (CODE_VA + 0x20u)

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
} t_ehdr_t;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} t_phdr_t;

static uint8_t g_elf[FILE_SIZE];

static t_ehdr_t* ehdr(void) {
    return (t_ehdr_t*)(void*)g_elf;
}

static t_phdr_t* phdr(uint32_t i) {
    return (t_phdr_t*)(void*)(g_elf + PHOFF + i * PHDR_SIZE);
}

static void set_phdr(uint32_t i, uint32_t type, uint32_t flags, uint64_t off, uint64_t va,
                     uint64_t filesz, uint64_t memsz) {
    t_phdr_t ph = {type, flags, off, va, va, filesz, memsz, PAGE};
    memcpy(phdr(i), &ph, sizeof(ph));
}

/* The valid fixture: three loadable segments, a byte pattern in each. */
static void build(void) {
    memset(g_elf, 0, sizeof(g_elf));
    t_ehdr_t h;
    memset(&h, 0, sizeof(h));
    h.e_ident[0] = 0x7f;
    h.e_ident[1] = 'E';
    h.e_ident[2] = 'L';
    h.e_ident[3] = 'F';
    h.e_ident[4] = 2;
    h.e_type = 2;
    h.e_machine = EM_TEST;
    h.e_entry = ENTRY;
    h.e_phoff = PHOFF;
    h.e_ehsize = sizeof(t_ehdr_t);
    h.e_phentsize = PHDR_SIZE;
    h.e_phnum = 3;
    memcpy(g_elf, &h, sizeof(h));
    set_phdr(0, PT_LOAD, NATIVE_IMAGE_PF_R, 0, WINDOW, 0x200, 0x200);
    set_phdr(1, PT_LOAD, NATIVE_IMAGE_PF_R | NATIVE_IMAGE_PF_X, PAGE, CODE_VA, 0x100, 0x100);
    set_phdr(2, PT_LOAD, NATIVE_IMAGE_PF_R | NATIVE_IMAGE_PF_W, 2u * PAGE, DATA_VA, 0x100, 0x1800);
    memset(g_elf + PAGE, 0xC3, 0x100);
    memset(g_elf + 2u * PAGE, 0x5A, 0x100);
}

static int check(const char** why) {
    uint64_t entry = 0;
    const char* reason = "";
    int rc =
        native_image_check_ring3(g_elf, FILE_SIZE, EM_TEST, WINDOW, WINDOW_SIZE, &entry, &reason);
    if (why) {
        *why = reason;
    }
    if (rc == 0 && entry != ENTRY) {
        return -2;
    }
    return rc;
}

/* 0 when the image is refused for `reason`. */
static int refused_for(const char* reason) {
    const char* why = "";
    if (check(&why) != -1) {
        return -1;
    }
    return strcmp(why, reason) == 0 ? 0 : -1;
}

#define MAX_PIECES 8u
static native_image_piece_t g_pieces[MAX_PIECES];
static uint32_t g_piece_count;

static int collect(const native_image_piece_t* piece, void* ctx) {
    (void)ctx;
    if (g_piece_count == MAX_PIECES) {
        return 1;
    }
    g_pieces[g_piece_count++] = *piece;
    return 0;
}

static int plan(void) {
    g_piece_count = 0;
    return native_image_plan_ring3(g_elf, FILE_SIZE, collect, NULL);
}

static int test_the_fixture_is_accepted_and_planned_one_run_per_segment(void) {
    build();
    if (check(NULL) != 0 || plan() != 0 || g_piece_count != 3u) {
        return __LINE__;
    }
    const native_image_piece_t* data = &g_pieces[2];
    if (g_pieces[0].page_va != WINDOW || g_pieces[0].pages != 1u ||
        g_pieces[0].pf_flags != NATIVE_IMAGE_PF_R || g_pieces[1].page_va != CODE_VA ||
        g_pieces[1].file_off != PAGE || g_pieces[1].file_bytes != 0x100u ||
        data->page_va != DATA_VA || data->pages != 2u || data->file_va != DATA_VA ||
        data->file_off != 2u * PAGE || data->file_bytes != 0x100u ||
        data->pf_flags != (NATIVE_IMAGE_PF_R | NATIVE_IMAGE_PF_W)) {
        return __LINE__;
    }
    return 0;
}

static int test_a_shared_object_is_refused(void) {
    build();
    ehdr()->e_type = 3;
    return refused_for("not an executable for this machine") == 0 ? 0 : __LINE__;
}

static int test_another_machine_is_refused(void) {
    build();
    ehdr()->e_machine = 62u;
    return refused_for("not an executable for this machine") == 0 ? 0 : __LINE__;
}

static int test_a_writable_executable_segment_is_refused(void) {
    build();
    phdr(1)->p_flags |= NATIVE_IMAGE_PF_W;
    return refused_for("segment writable and executable") == 0 ? 0 : __LINE__;
}

static int test_a_segment_outside_the_window_is_refused(void) {
    build();
    phdr(0)->p_vaddr = WINDOW - PAGE; /* below */
    if (refused_for("segment outside the image window") != 0) {
        return __LINE__;
    }
    build();
    phdr(2)->p_vaddr = WINDOW + WINDOW_SIZE - 0x800u; /* runs past the end */
    if (refused_for("segment outside the image window") != 0) {
        return __LINE__;
    }
    build();
    phdr(2)->p_vaddr = 0x400000u; /* a low, ring-0 style link address */
    return refused_for("segment outside the image window") == 0 ? 0 : __LINE__;
}

static int test_file_bytes_beyond_the_memory_size_are_refused(void) {
    build();
    phdr(1)->p_filesz = 0x200u;
    return refused_for("segment file size exceeds its memory size") == 0 ? 0 : __LINE__;
}

static int test_file_bytes_outside_the_file_are_refused(void) {
    build();
    phdr(2)->p_offset = FILE_SIZE - 0x80u; /* 0x100 bytes from there run past the end */
    if (refused_for("segment outside the file") != 0) {
        return __LINE__;
    }
    build();
    phdr(2)->p_offset = UINT64_MAX - 0x10u; /* offset + size would wrap */
    return refused_for("segment outside the file") == 0 ? 0 : __LINE__;
}

static int test_segments_sharing_a_page_are_refused(void) {
    build();
    /* The data segment starts on the code segment's page. */
    phdr(2)->p_vaddr = CODE_VA + 0x800u;
    return refused_for("segments share a page") == 0 ? 0 : __LINE__;
}

static int test_an_entry_outside_executable_code_is_refused(void) {
    build();
    ehdr()->e_entry = DATA_VA; /* writable data */
    if (refused_for("entry point outside every executable segment") != 0) {
        return __LINE__;
    }
    build();
    ehdr()->e_entry = CODE_VA + 0x100u; /* one past the code */
    return refused_for("entry point outside every executable segment") == 0 ? 0 : __LINE__;
}

/* A program-header offset near 2^64 makes e_phoff + i * 56 wrap to an address
 * before the image; the table check refuses it without reading a header. */
static int test_a_wrapping_program_header_offset_is_refused(void) {
    build();
    ehdr()->e_phoff = UINT64_MAX - 0x10u;
    if (refused_for("program-header table outside the image") != 0) {
        return __LINE__;
    }
    build();
    ehdr()->e_phoff = FILE_SIZE - PHDR_SIZE; /* room for one header of three */
    if (refused_for("program-header table outside the image") != 0) {
        return __LINE__;
    }
    build();
    ehdr()->e_phnum = NATIVE_IMAGE_MAX_PHDRS + 1u;
    return refused_for("program-header table outside the image") == 0 ? 0 : __LINE__;
}

/* RELRO pages of the writable segment are their own run, without W; the rest
 * of the segment keeps W. A RELRO range outside a writable segment is
 * refused. */
static int test_relro_pages_lose_write(void) {
    build();
    ehdr()->e_phnum = 4;
    phdr(2)->p_memsz = 0x3000u;
    set_phdr(3, PT_GNU_RELRO, NATIVE_IMAGE_PF_R, 2u * PAGE, DATA_VA, 0x100, 0x1000);
    if (check(NULL) != 0 || plan() != 0 || g_piece_count != 4u) {
        return __LINE__;
    }
    const native_image_piece_t* ro = &g_pieces[2];
    const native_image_piece_t* rw = &g_pieces[3];
    if (ro->page_va != DATA_VA || ro->pages != 1u || ro->pf_flags != NATIVE_IMAGE_PF_R ||
        ro->file_bytes != 0x100u || rw->page_va != DATA_VA + PAGE || rw->pages != 2u ||
        rw->pf_flags != (NATIVE_IMAGE_PF_R | NATIVE_IMAGE_PF_W) || rw->file_bytes != 0u) {
        return __LINE__;
    }
    phdr(3)->p_vaddr = CODE_VA;
    return refused_for("RELRO range outside a writable segment") == 0 ? 0 : __LINE__;
}

/* A loadable segment without PF_R is refused: no page-table format maps a
 * present user page that cannot be read. */
static int test_a_segment_without_read_is_refused(void) {
    build();
    phdr(1)->p_flags = NATIVE_IMAGE_PF_X;
    if (refused_for("segment not readable") != 0) {
        return __LINE__;
    }
    build();
    phdr(0)->p_flags = 0;
    return refused_for("segment not readable") == 0 ? 0 : __LINE__;
}

/* Adds a PT_GNU_RELRO header after the three loads, over a data segment of
 * three pages. */
static void build_relro(uint64_t va, uint64_t memsz) {
    build();
    ehdr()->e_phnum = 4;
    phdr(2)->p_memsz = 0x3000u;
    set_phdr(3, PT_GNU_RELRO, NATIVE_IMAGE_PF_R, 2u * PAGE, va, 0x100, memsz);
}

static int test_a_relro_range_running_past_its_segment_is_refused(void) {
    build_relro(DATA_VA + PAGE, 0x3000u); /* starts inside, ends a page past */
    return refused_for("RELRO range outside a writable segment") == 0 ? 0 : __LINE__;
}

/* An unaligned RELRO end is rounded down: its last partial page keeps W. */
static int test_an_unaligned_relro_end_leaves_its_last_page_writable(void) {
    build_relro(DATA_VA, 0x1800u);
    if (check(NULL) != 0 || plan() != 0 || g_piece_count != 4u) {
        return __LINE__;
    }
    const native_image_piece_t* ro = &g_pieces[2];
    const native_image_piece_t* rw = &g_pieces[3];
    if (ro->page_va != DATA_VA || ro->pages != 1u || ro->pf_flags != NATIVE_IMAGE_PF_R ||
        rw->page_va != DATA_VA + PAGE || rw->pages != 2u ||
        rw->pf_flags != (NATIVE_IMAGE_PF_R | NATIVE_IMAGE_PF_W)) {
        return __LINE__;
    }
    return 0;
}

/* A RELRO start inside a page would take write from the bytes before it. */
static int test_an_unaligned_relro_start_is_refused(void) {
    build_relro(DATA_VA + 0x10u, 0x1000u);
    return refused_for("RELRO range starts inside a page after bytes of its segment") == 0
               ? 0
               : __LINE__;
}

/* Regression: #818 -- lld's layout: the RELRO range and its writable segment
 * start together inside a page and RELRO ends on a page. That first page holds
 * no byte of any segment before the range, so it is read-only as a whole; the
 * page after RELRO keeps W. */
static int test_a_relro_range_starting_with_its_segment_inside_a_page_is_accepted(void) {
    build();
    ehdr()->e_phnum = 4;
    phdr(2)->p_vaddr = DATA_VA + 0x2a8u;
    phdr(2)->p_offset = 2u * PAGE + 0x2a8u;
    phdr(2)->p_filesz = 0xa0u;
    phdr(2)->p_memsz = 0x1d58u; /* ends at DATA_VA + 2 pages */
    set_phdr(
        3, PT_GNU_RELRO, NATIVE_IMAGE_PF_R, 2u * PAGE + 0x2a8u, DATA_VA + 0x2a8u, 0xa0u, 0xd58u);
    if (check(NULL) != 0 || plan() != 0 || g_piece_count != 4u) {
        return __LINE__;
    }
    const native_image_piece_t* ro = &g_pieces[2];
    const native_image_piece_t* rw = &g_pieces[3];
    if (ro->page_va != DATA_VA || ro->pages != 1u || ro->pf_flags != NATIVE_IMAGE_PF_R ||
        ro->file_va != DATA_VA + 0x2a8u || ro->file_off != 2u * PAGE + 0x2a8u ||
        ro->file_bytes != 0xa0u || rw->page_va != DATA_VA + PAGE || rw->pages != 1u ||
        rw->pf_flags != (NATIVE_IMAGE_PF_R | NATIVE_IMAGE_PF_W) || rw->file_bytes != 0u) {
        return __LINE__;
    }
    return 0;
}

static int test_two_relro_ranges_are_refused(void) {
    build_relro(DATA_VA, 0x1000u);
    ehdr()->e_phnum = 5;
    set_phdr(4, PT_GNU_RELRO, NATIVE_IMAGE_PF_R, 2u * PAGE, DATA_VA, 0x100, 0x1000);
    return refused_for("two RELRO ranges") == 0 ? 0 : __LINE__;
}

static int test_an_image_without_loadable_segments_is_refused(void) {
    build();
    phdr(0)->p_type = 0;
    phdr(1)->p_type = 0;
    phdr(2)->p_type = 0;
    return refused_for("no loadable segment") == 0 ? 0 : __LINE__;
}

static int test_a_32_bit_elf_is_refused(void) {
    build();
    ehdr()->e_ident[4] = 1;
    return refused_for("not an ELF64 image") == 0 ? 0 : __LINE__;
}

static int test_a_malformed_program_header_table_is_refused(void) {
    build();
    ehdr()->e_phentsize = 32u;
    if (refused_for("program-header table outside the image") != 0) {
        return __LINE__;
    }
    build();
    ehdr()->e_phnum = 0;
    return refused_for("program-header table outside the image") == 0 ? 0 : __LINE__;
}

/* NATIVE_IMAGE_MAX_PHDRS headers are accepted; the extra ones are PT_NULL. */
static int test_the_largest_program_header_table_is_accepted(void) {
    build();
    ehdr()->e_phnum = NATIVE_IMAGE_MAX_PHDRS;
    return check(NULL) == 0 ? 0 : __LINE__;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_the_fixture_is_accepted_and_planned_one_run_per_segment),
        WASMOS_TEST_CASE(test_a_shared_object_is_refused),
        WASMOS_TEST_CASE(test_another_machine_is_refused),
        WASMOS_TEST_CASE(test_a_writable_executable_segment_is_refused),
        WASMOS_TEST_CASE(test_a_segment_outside_the_window_is_refused),
        WASMOS_TEST_CASE(test_file_bytes_beyond_the_memory_size_are_refused),
        WASMOS_TEST_CASE(test_file_bytes_outside_the_file_are_refused),
        WASMOS_TEST_CASE(test_segments_sharing_a_page_are_refused),
        WASMOS_TEST_CASE(test_an_entry_outside_executable_code_is_refused),
        WASMOS_TEST_CASE(test_a_wrapping_program_header_offset_is_refused),
        WASMOS_TEST_CASE(test_relro_pages_lose_write),
        WASMOS_TEST_CASE(test_a_segment_without_read_is_refused),
        WASMOS_TEST_CASE(test_a_relro_range_running_past_its_segment_is_refused),
        WASMOS_TEST_CASE(test_an_unaligned_relro_end_leaves_its_last_page_writable),
        WASMOS_TEST_CASE(test_an_unaligned_relro_start_is_refused),
        WASMOS_TEST_CASE(test_a_relro_range_starting_with_its_segment_inside_a_page_is_accepted),
        WASMOS_TEST_CASE(test_two_relro_ranges_are_refused),
        WASMOS_TEST_CASE(test_an_image_without_loadable_segments_is_refused),
        WASMOS_TEST_CASE(test_a_32_bit_elf_is_refused),
        WASMOS_TEST_CASE(test_a_malformed_program_header_table_is_refused),
        WASMOS_TEST_CASE(test_the_largest_program_header_table_is_accepted),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_native_image: %d groups passed\n", groups);
    return 0;
}

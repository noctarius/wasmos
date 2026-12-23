/* Host unit test for the native payload loader (src/kernel/native_lib.c):
 * validation of a self-contained ELF64 shared object, its layout and relative
 * relocation for a load address, the dynamic symbol lookup, and the facade's
 * view of it -- the descriptor and its export table (wasmos_native_lib.h).
 *
 * The fixture is an image built byte by byte: three PT_LOAD segments of one
 * page each (headers and tables R, code R+X, data R+W) and a PT_DYNAMIC. Each
 * refusal case alters one field of it. Each case returns 0 to pass or
 * __LINE__ to fail (test_shuffle.h). */

#include "native_lib.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../abi/generated/c/wasmos_status.h"
#include "test_shuffle.h"

#define EM_X86_64 62u
#define EM_AARCH64 183u
#define R_X86_64_RELATIVE 8u
#define R_AARCH64_RELATIVE 1027u

#define PAGE 0x1000u
#define FILE_SIZE (3u * PAGE)
/* The data segment has 0x800 file bytes and 0x1800 bytes of memory: its tail
 * is zero-filled and reaches into a fourth page. */
#define DATA_FILESZ 0x800u
#define DATA_MEMSZ 0x1800u
#define IMAGE_SIZE (4u * PAGE)

/* Where the fixture keeps its parts (file offset == image offset). */
#define PHDRS 0x40u
#define DYNSYM 0x200u
#define HASH 0x280u
#define DYNSTR 0x2A0u
#define RELA 0x300u
#define STRINGS 0x500u
#define CODE 0x1000u
#define FN_ADD (CODE + 0x10u)
#define FN_API (CODE + 0x40u)
#define DYNAMIC 0x2000u
#define DESCRIPTOR 0x2100u
#define EXPORTS 0x2140u
#define NAME_ADD STRINGS
#define SIG_ADD (STRINGS + 0x10u)
#define NAME_RESUME (STRINGS + 0x20u)
#define SIG_RESUME (STRINGS + 0x40u)

static const char k_dynstr[] = "\0wasmos_nlib_descriptor\0api_fn\0local_fn";
#define STR_DESCRIPTOR 1u
#define STR_API 24u
#define STR_LOCAL 31u

static uint8_t g_elf[FILE_SIZE];
static uint8_t g_image[IMAGE_SIZE];

static void w16(uint32_t at, uint16_t v) {
    memcpy(&g_elf[at], &v, 2);
}

static void w32(uint32_t at, uint32_t v) {
    memcpy(&g_elf[at], &v, 4);
}

static void w64(uint32_t at, uint64_t v) {
    memcpy(&g_elf[at], &v, 8);
}

static uint64_t image64(uint32_t at) {
    uint64_t v;
    memcpy(&v, &g_image[at], 8);
    return v;
}

static void phdr(uint32_t i, uint32_t type, uint32_t flags, uint64_t off, uint64_t filesz,
                 uint64_t memsz) {
    uint32_t at = PHDRS + i * 56u;
    w32(at, type);
    w32(at + 4u, flags);
    w64(at + 8u, off);
    w64(at + 16u, off);
    w64(at + 24u, off);
    w64(at + 32u, filesz);
    w64(at + 40u, memsz);
    w64(at + 48u, PAGE);
}

static void sym(uint32_t i, uint32_t name, uint8_t info, uint16_t shndx, uint64_t value,
                uint64_t size) {
    uint32_t at = DYNSYM + i * 24u;
    w32(at, name);
    g_elf[at + 4u] = info;
    w16(at + 6u, shndx);
    w64(at + 8u, value);
    w64(at + 16u, size);
}

static uint32_t g_rela_count;

static void rela(uint64_t offset, uint32_t type, uint64_t addend) {
    uint32_t at = RELA + g_rela_count++ * 24u;
    w64(at, offset);
    w64(at + 8u, type);
    w64(at + 16u, addend);
}

/* Build the fixture for `machine`: two exports, "nb_add" with signature
 * "(iIi)i" and "__wasmos_nlib_resume" with "(iIi)i", and three dynamic
 * symbols: the descriptor, a global function and a local one. */
static void build(uint16_t machine) {
    uint32_t relative = machine == EM_X86_64 ? R_X86_64_RELATIVE : R_AARCH64_RELATIVE;
    memset(g_elf, 0, sizeof(g_elf));
    memcpy(g_elf,
           "\x7F"
           "ELF\x02\x01\x01",
           7);
    w16(16, 3u); /* ET_DYN */
    w16(18, machine);
    w32(20, 1u);
    w64(32, PHDRS);
    w16(52, 64u);
    w16(54, 56u);
    w16(56, 4u);
    phdr(0, 1u, NATIVE_LIB_PF_R, 0u, PAGE, PAGE);
    phdr(1, 1u, NATIVE_LIB_PF_R | NATIVE_LIB_PF_X, CODE, PAGE, PAGE);
    phdr(2, 1u, NATIVE_LIB_PF_R | NATIVE_LIB_PF_W, DYNAMIC, DATA_FILESZ, DATA_MEMSZ);
    phdr(3, 2u, NATIVE_LIB_PF_R | NATIVE_LIB_PF_W, DYNAMIC, 0x90u, 0x90u);

    sym(1, STR_DESCRIPTOR, 0x11u /* GLOBAL OBJECT */, 3u, DESCRIPTOR, 40u);
    sym(2, STR_API, 0x12u /* GLOBAL FUNC */, 2u, FN_API, 8u);
    sym(3, STR_LOCAL, 0x02u /* LOCAL FUNC */, 2u, FN_ADD, 8u);
    w32(HASH, 1u);
    w32(HASH + 4u, 4u); /* nchain: the symbol count */
    memcpy(&g_elf[DYNSTR], k_dynstr, sizeof(k_dynstr));

    memcpy(&g_elf[NAME_ADD], "nb_add", sizeof("nb_add"));
    memcpy(&g_elf[SIG_ADD], "(iIi)i", sizeof("(iIi)i"));
    memcpy(&g_elf[NAME_RESUME], WASMOS_NLIB_RESUME_NAME, sizeof(WASMOS_NLIB_RESUME_NAME));
    memcpy(&g_elf[SIG_RESUME], WASMOS_NLIB_RESUME_SIGNATURE, sizeof(WASMOS_NLIB_RESUME_SIGNATURE));
    memset(&g_elf[CODE], 0xCC, 0x80);

    /* The descriptor: 3 fibers of 64 KiB. Its address fields are 0 in the
     * file and come from the relocations. */
    w32(DESCRIPTOR, WASMOS_NLIB_MAGIC);
    w32(DESCRIPTOR + 4u, WASMOS_NLIB_ABI_VERSION);
    w32(DESCRIPTOR + 8u, 3u);
    w32(DESCRIPTOR + 12u, 0x10000u);
    w32(DESCRIPTOR + 32u, 2u);
    g_rela_count = 0;
    rela(DESCRIPTOR + 24u, relative, EXPORTS);
    rela(EXPORTS, relative, NAME_ADD);
    rela(EXPORTS + 8u, relative, SIG_ADD);
    rela(EXPORTS + 16u, relative, FN_ADD);
    rela(EXPORTS + 24u, relative, NAME_RESUME);
    rela(EXPORTS + 32u, relative, SIG_RESUME);
    rela(EXPORTS + 40u, relative, FN_API);

    const uint64_t dyn[][2] = {
        {4u, HASH},
        {5u, DYNSTR},
        {6u, DYNSYM},
        {10u, sizeof(k_dynstr)},
        {11u, 24u},
        {7u, RELA},
        {8u, g_rela_count * 24u},
        {9u, 24u},
        {0u, 0u},
    };
    for (uint32_t i = 0; i < sizeof(dyn) / sizeof(dyn[0]); ++i) {
        w64(DYNAMIC + i * 16u, dyn[i][0]);
        w64(DYNAMIC + i * 16u + 8u, dyn[i][1]);
    }
}

/* Rewrite dynamic entry `tag`'s value, or its tag when `new_tag` is not 0. */
static void dyn_set(uint64_t tag, uint64_t new_tag, uint64_t value) {
    for (uint32_t at = DYNAMIC; at < DYNAMIC + 0x90u; at += 16u) {
        uint64_t have;
        memcpy(&have, &g_elf[at], 8);
        if (have == tag) {
            w64(at, new_tag ? new_tag : tag);
            w64(at + 8u, value);
            return;
        }
    }
}

static int32_t parse(uint16_t machine, native_lib_image_t* img) {
    return native_lib_parse(g_elf, FILE_SIZE, machine, img);
}

/* Parse the fixture as built, load it at `base` and read its descriptor. */
static int32_t loaded(uint16_t machine, uint64_t base, native_lib_image_t* img,
                      native_lib_bridge_t* bridge) {
    int32_t rc = parse(machine, img);
    if (rc != 0) {
        return rc;
    }
    memset(g_image, 0x5A, sizeof(g_image));
    native_lib_load(img, g_image, base);
    return native_lib_bridge(img, g_image, base, bridge);
}

static int test_an_image_of_either_architecture_is_described(void) {
    const uint16_t machines[] = {EM_X86_64, EM_AARCH64};
    for (uint32_t m = 0; m < 2; ++m) {
        native_lib_image_t img;
        build(machines[m]);
        if (parse(machines[m], &img) != 0) {
            return __LINE__;
        }
        if (img.image_size != IMAGE_SIZE || img.segment_count != 3u || img.sym_count != 4u ||
            img.rela_count != 7u) {
            return __LINE__;
        }
        if (img.segments[2].vaddr != DYNAMIC || img.segments[2].filesz != DATA_FILESZ ||
            img.segments[2].memsz != DATA_MEMSZ) {
            return __LINE__;
        }
    }
    return 0;
}

static int test_page_permissions_follow_the_segments(void) {
    native_lib_image_t img;
    build(EM_AARCH64);
    if (parse(EM_AARCH64, &img) != 0) {
        return __LINE__;
    }
    if (native_lib_page_flags(&img, 0) != NATIVE_LIB_PF_R ||
        native_lib_page_flags(&img, 1) != (NATIVE_LIB_PF_R | NATIVE_LIB_PF_X) ||
        native_lib_page_flags(&img, 2) != (NATIVE_LIB_PF_R | NATIVE_LIB_PF_W) ||
        native_lib_page_flags(&img, 3) != (NATIVE_LIB_PF_R | NATIVE_LIB_PF_W) ||
        native_lib_page_flags(&img, 4) != 0u) {
        return __LINE__;
    }
    return 0;
}

/* The loaded image holds the file bytes, zeros beyond them, and every
 * relocated word as base + addend -- for a base above 4 GiB as for base 0. */
static int test_load_copies_zero_fills_and_relocates(void) {
    const uint64_t bases[] = {0u, 0xC080000000ull};
    for (uint32_t i = 0; i < 2; ++i) {
        native_lib_image_t img;
        native_lib_bridge_t bridge;
        build(EM_X86_64);
        if (loaded(EM_X86_64, bases[i], &img, &bridge) != 0) {
            return __LINE__;
        }
        if (memcmp(g_image, g_elf, 2u * PAGE) != 0 || g_image[CODE] != 0xCC) {
            return __LINE__;
        }
        for (uint32_t at = DYNAMIC + DATA_FILESZ; at < IMAGE_SIZE; ++at) {
            if (g_image[at] != 0u) {
                return __LINE__;
            }
        }
        if (image64(DESCRIPTOR + 24u) != bases[i] + EXPORTS ||
            image64(EXPORTS) != bases[i] + NAME_ADD ||
            image64(EXPORTS + 16u) != bases[i] + FN_ADD ||
            image64(EXPORTS + 40u) != bases[i] + FN_API) {
            return __LINE__;
        }
        /* Unrelocated data is the file's. */
        if (image64(DESCRIPTOR) !=
            (((uint64_t)WASMOS_NLIB_ABI_VERSION << 32) | WASMOS_NLIB_MAGIC)) {
            return __LINE__;
        }
    }
    return 0;
}

static int test_dynamic_symbols_are_the_export_table(void) {
    native_lib_image_t img;
    native_lib_bridge_t bridge;
    uint64_t at = 1;
    uint64_t size = 1;
    build(EM_AARCH64);
    if (loaded(EM_AARCH64, 0x40000000u, &img, &bridge) != 0) {
        return __LINE__;
    }
    if (!native_lib_find_symbol(&img, g_image, "api_fn", 6, &at, &size) || at != FN_API ||
        size != 8u) {
        return __LINE__;
    }
    if (!native_lib_find_symbol(&img, g_image, WASMOS_NLIB_DESCRIPTOR_SYMBOL, 22, &at, &size) ||
        at != DESCRIPTOR || size != 40u) {
        return __LINE__;
    }
    /* A prefix, a longer name, an absent name and a local symbol. */
    if (native_lib_find_symbol(&img, g_image, "api_f", 5, &at, &size) ||
        native_lib_find_symbol(&img, g_image, "api_fn2", 7, &at, &size) ||
        native_lib_find_symbol(&img, g_image, "missing", 7, &at, &size) ||
        native_lib_find_symbol(&img, g_image, "local_fn", 8, &at, &size)) {
        return __LINE__;
    }
    return 0;
}

static int test_the_descriptor_names_fibers_and_exports(void) {
    const uint64_t base = 0xC080000000ull;
    native_lib_image_t img;
    native_lib_bridge_t bridge;
    uint64_t fn = 0;
    build(EM_AARCH64);
    if (loaded(EM_AARCH64, base, &img, &bridge) != 0) {
        return __LINE__;
    }
    if (bridge.descriptor != DESCRIPTOR || bridge.fiber_count != 3u ||
        bridge.fiber_stack_bytes != 0x10000u || bridge.exports != EXPORTS ||
        bridge.export_count != 2u) {
        return __LINE__;
    }
    if (native_lib_fiber_region(&bridge) != 3u * (0x10000u + PAGE)) {
        return __LINE__;
    }
    if (native_lib_find_export(&bridge, g_image, base, "nb_add", 6, "(iIi)i", 6, &fn) != 0 ||
        fn != base + FN_ADD) {
        return __LINE__;
    }
    if (native_lib_find_export(&bridge,
                               g_image,
                               base,
                               WASMOS_NLIB_RESUME_NAME,
                               (uint32_t)strlen(WASMOS_NLIB_RESUME_NAME),
                               WASMOS_NLIB_RESUME_SIGNATURE,
                               (uint32_t)strlen(WASMOS_NLIB_RESUME_SIGNATURE),
                               &fn) != 0 ||
        fn != base + FN_API) {
        return __LINE__;
    }
    fn = 7;
    if (native_lib_find_export(&bridge, g_image, base, "nb_add", 6, "(ii)i", 5, &fn) !=
            WASMOS_ERR_DL_SIGNATURE ||
        native_lib_find_export(&bridge, g_image, base, "nb_add", 6, "(iIi)", 5, &fn) !=
            WASMOS_ERR_DL_SIGNATURE ||
        native_lib_find_export(&bridge, g_image, base, "nb_ad", 5, "(iIi)i", 6, &fn) !=
            WASMOS_ERR_DL_UNRESOLVED ||
        native_lib_find_export(&bridge, g_image, base, "nb_add2", 7, "(iIi)i", 6, &fn) !=
            WASMOS_ERR_DL_UNRESOLVED ||
        fn != 7u) {
        return __LINE__;
    }
    native_lib_set_fiber_base(&bridge, g_image, 0xA100000000ull);
    if (image64(DESCRIPTOR + 16u) != 0xA100000000ull) {
        return __LINE__;
    }
    return 0;
}

/* One alteration of the fixture that native_lib_parse refuses. */
typedef void (*alter_fn)(void);

static void alter_class(void) {
    g_elf[4] = 1; /* ELFCLASS32 */
}
static void alter_type(void) {
    w16(16, 2u); /* ET_EXEC */
}
static void alter_machine(void) {
    w16(18, EM_X86_64);
}
static void alter_phdrs_outside(void) {
    w64(32, FILE_SIZE - 56u);
}
static void alter_segment_past_file(void) {
    w64(PHDRS + 56u + 32u, 2u * PAGE + 1u);
    w64(PHDRS + 56u + 40u, 2u * PAGE + 1u);
}
static void alter_segment_overlap(void) {
    w64(PHDRS + 56u + 16u, PAGE - 0x800u);
    w64(PHDRS + 56u + 8u, PAGE - 0x800u);
}
static void alter_segment_wx(void) {
    w32(PHDRS + 56u + 4u, NATIVE_LIB_PF_R | NATIVE_LIB_PF_W | NATIVE_LIB_PF_X);
}
static void alter_segment_unreadable(void) {
    w32(PHDRS + 56u + 4u, NATIVE_LIB_PF_X);
}
static void alter_segment_misaligned(void) {
    w64(PHDRS + 2u * 56u + 16u, DYNAMIC + PAGE + 0x10u);
}
static void alter_image_too_large(void) {
    w64(PHDRS + 2u * 56u + 40u, WASMOS_NLIB_MAX_IMAGE);
}
static void alter_not_linked_at_zero(void) {
    for (uint32_t i = 0; i < 3; ++i) {
        uint64_t v;
        memcpy(&v, &g_elf[PHDRS + i * 56u + 16u], 8);
        w64(PHDRS + i * 56u + 16u, v + 0x10000u);
    }
}
static void alter_no_dynamic(void) {
    w32(PHDRS + 3u * 56u, 4u); /* PT_NOTE */
}
static void alter_no_hash(void) {
    dyn_set(4u, 0x6ffffef5u /* DT_GNU_HASH */, HASH);
}
static void alter_no_symtab(void) {
    dyn_set(6u, 0x6ffffef5u, DYNSYM);
}
static void alter_symtab_outside(void) {
    dyn_set(6u, 0, DYNAMIC + DATA_FILESZ - 24u);
}
static void alter_strtab_unterminated(void) {
    dyn_set(10u, 0, sizeof(k_dynstr) - 1u);
}
static void alter_undefined_symbol(void) {
    w16(DYNSYM + 2u * 24u + 6u, 0u);
}
static void alter_symbol_outside(void) {
    w64(DYNSYM + 2u * 24u + 8u, IMAGE_SIZE);
}
static void alter_symbol_name_outside(void) {
    w32(DYNSYM + 2u * 24u, sizeof(k_dynstr));
}
static void alter_rel(void) {
    dyn_set(9u, 17u /* DT_REL */, RELA);
}
static void alter_jmprel(void) {
    dyn_set(9u, 23u /* DT_JMPREL */, RELA);
}
static void alter_rela_type(void) {
    w64(RELA + 3u * 24u + 8u, 6u | (1ull << 32)); /* GLOB_DAT of symbol 1 */
}
static void alter_rela_into_code(void) {
    w64(RELA + 3u * 24u, CODE + 8u);
}
static void alter_rela_outside(void) {
    w64(RELA + 3u * 24u, IMAGE_SIZE - 4u);
}
static void alter_rela_unaligned(void) {
    w64(RELA + 3u * 24u, EXPORTS + 4u);
}
static void alter_rela_size(void) {
    dyn_set(8u, 0, 7u * 24u + 8u);
}

static int test_malformed_images_are_refused(void) {
    static const alter_fn alters[] = {
        alter_class,
        alter_type,
        alter_machine,
        alter_phdrs_outside,
        alter_segment_past_file,
        alter_segment_overlap,
        alter_segment_wx,
        alter_segment_unreadable,
        alter_segment_misaligned,
        alter_image_too_large,
        alter_not_linked_at_zero,
        alter_no_dynamic,
        alter_no_hash,
        alter_no_symtab,
        alter_symtab_outside,
        alter_strtab_unterminated,
        alter_undefined_symbol,
        alter_symbol_outside,
        alter_symbol_name_outside,
        alter_rel,
        alter_jmprel,
        alter_rela_type,
        alter_rela_into_code,
        alter_rela_outside,
        alter_rela_unaligned,
        alter_rela_size,
    };
    native_lib_image_t img;
    for (uint32_t i = 0; i < sizeof(alters) / sizeof(alters[0]); ++i) {
        build(EM_AARCH64);
        if (parse(EM_AARCH64, &img) != 0) {
            return __LINE__;
        }
        alters[i]();
        if (parse(EM_AARCH64, &img) != WASMOS_ERR_DL_NATIVE_IMAGE) {
            printf("alteration %u was accepted\n", i);
            return __LINE__;
        }
    }
    /* Every truncation of the file is refused or leaves every table inside
     * what remains: no length reads past the buffer (run under ASan by
     * test_native_lib_asan). */
    build(EM_AARCH64);
    for (uint32_t size = 64u; size < FILE_SIZE; size += 8u) {
        uint8_t* exact = malloc(size);
        if (!exact) {
            return __LINE__;
        }
        memcpy(exact, g_elf, size);
        (void)native_lib_parse(exact, size, EM_AARCH64, &img);
        free(exact);
    }
    if (native_lib_parse(g_elf, DYNAMIC + 0x80u, EM_AARCH64, &img) != WASMOS_ERR_DL_NATIVE_IMAGE ||
        native_lib_parse(g_elf, 63u, EM_AARCH64, &img) != WASMOS_ERR_DL_NATIVE_IMAGE ||
        native_lib_parse(g_elf, FILE_SIZE, 40u /* EM_ARM */, &img) != WASMOS_ERR_DL_NATIVE_IMAGE) {
        return __LINE__;
    }
    return 0;
}

static void desc_magic(void) {
    w32(DESCRIPTOR, WASMOS_NLIB_MAGIC + 1u);
}
static void desc_abi(void) {
    w32(DESCRIPTOR + 4u, WASMOS_NLIB_ABI_VERSION + 1u);
}
static void desc_no_fibers(void) {
    w32(DESCRIPTOR + 8u, 0u);
}
static void desc_too_many_fibers(void) {
    w32(DESCRIPTOR + 8u, WASMOS_NLIB_MAX_FIBERS + 1u);
}
static void desc_small_stack(void) {
    w32(DESCRIPTOR + 12u, WASMOS_NLIB_MIN_FIBER_STACK - PAGE);
}
static void desc_large_stack(void) {
    w32(DESCRIPTOR + 12u, WASMOS_NLIB_MAX_FIBER_STACK + PAGE);
}
static void desc_ragged_stack(void) {
    w32(DESCRIPTOR + 12u, 0x10800u);
}
static void desc_too_many_exports(void) {
    w32(DESCRIPTOR + 32u, WASMOS_NLIB_MAX_EXPORTS + 1u);
}
static void desc_exports_outside(void) {
    w64(RELA + 16u, IMAGE_SIZE - 24u);
}
static void desc_not_exported(void) {
    g_elf[DYNSYM + 24u + 4u] = 0x01u; /* LOCAL OBJECT */
}
static void desc_in_read_only_segment(void) {
    w64(DYNSYM + 24u + 8u, STRINGS + 0x100u);
}
static void desc_export_fn_in_data(void) {
    w64(RELA + 3u * 24u + 16u, DESCRIPTOR);
}
static void desc_export_fn_outside(void) {
    w64(RELA + 3u * 24u + 16u, IMAGE_SIZE);
}
static void desc_export_name_empty(void) {
    g_elf[NAME_ADD] = 0;
}
static void desc_export_name_unterminated(void) {
    /* The last WASMOS_NLIB_NAME_MAX + 1 bytes of the code page, none of them
     * 0, then a longer run. */
    w64(RELA + 24u + 16u, CODE);
    memset(&g_elf[CODE], 'a', WASMOS_NLIB_NAME_MAX + 1u);
}
static void desc_export_signature_outside(void) {
    w64(RELA + 2u * 24u + 16u, IMAGE_SIZE + 8u);
}

static int test_malformed_descriptors_are_refused(void) {
    static const alter_fn alters[] = {
        desc_magic,
        desc_abi,
        desc_no_fibers,
        desc_too_many_fibers,
        desc_small_stack,
        desc_large_stack,
        desc_ragged_stack,
        desc_too_many_exports,
        desc_exports_outside,
        desc_not_exported,
        desc_in_read_only_segment,
        desc_export_fn_in_data,
        desc_export_fn_outside,
        desc_export_name_empty,
        desc_export_name_unterminated,
        desc_export_signature_outside,
    };
    const uint64_t base = 0xC080000000ull;
    native_lib_image_t img;
    native_lib_bridge_t bridge;
    for (uint32_t i = 0; i < sizeof(alters) / sizeof(alters[0]); ++i) {
        build(EM_X86_64);
        alters[i]();
        /* The image itself stays well formed: only its descriptor is not. */
        if (parse(EM_X86_64, &img) != 0) {
            printf("descriptor alteration %u broke the image\n", i);
            return __LINE__;
        }
        native_lib_load(&img, g_image, base);
        if (native_lib_bridge(&img, g_image, base, &bridge) != WASMOS_ERR_DL_NATIVE_IMAGE) {
            printf("descriptor alteration %u was accepted\n", i);
            return __LINE__;
        }
    }
    /* The bounds themselves are accepted. */
    build(EM_X86_64);
    w32(DESCRIPTOR + 8u, WASMOS_NLIB_MAX_FIBERS);
    w32(DESCRIPTOR + 12u, WASMOS_NLIB_MAX_FIBER_STACK);
    if (loaded(EM_X86_64, base, &img, &bridge) != 0 ||
        native_lib_fiber_region(&bridge) !=
            (uint64_t)WASMOS_NLIB_MAX_FIBERS * (WASMOS_NLIB_MAX_FIBER_STACK + PAGE)) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_an_image_of_either_architecture_is_described),
        WASMOS_TEST_CASE(test_page_permissions_follow_the_segments),
        WASMOS_TEST_CASE(test_load_copies_zero_fills_and_relocates),
        WASMOS_TEST_CASE(test_dynamic_symbols_are_the_export_table),
        WASMOS_TEST_CASE(test_the_descriptor_names_fibers_and_exports),
        WASMOS_TEST_CASE(test_malformed_images_are_refused),
        WASMOS_TEST_CASE(test_malformed_descriptors_are_refused),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_native_lib: %d groups passed\n", groups);
    return 0;
}

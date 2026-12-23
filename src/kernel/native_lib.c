/* native_lib.c - see native_lib.h. ELF64 layouts are those of the System V
 * ABI (gABI chapters 4 and 5); only the fields read here are named. */
#include "native_lib.h"

#include "../../abi/generated/c/wasmos_status.h"

#define NL_PAGE 4096ull

#define NL_ET_DYN 3u
#define NL_EM_X86_64 62u
#define NL_EM_AARCH64 183u
#define NL_PT_LOAD 1u
#define NL_PT_DYNAMIC 2u
#define NL_R_X86_64_RELATIVE 8u
#define NL_R_AARCH64_RELATIVE 1027u

#define NL_DT_NULL 0u
#define NL_DT_PLTRELSZ 2u
#define NL_DT_HASH 4u
#define NL_DT_STRTAB 5u
#define NL_DT_SYMTAB 6u
#define NL_DT_RELA 7u
#define NL_DT_RELASZ 8u
#define NL_DT_RELAENT 9u
#define NL_DT_STRSZ 10u
#define NL_DT_SYMENT 11u
#define NL_DT_REL 17u
#define NL_DT_RELSZ 18u
#define NL_DT_JMPREL 23u
#define NL_DT_RELRSZ 35u
#define NL_DT_RELR 36u

#define NL_EHDR_SIZE 64u
#define NL_PHDR_SIZE 56u
#define NL_DYN_SIZE 16u
#define NL_SYM_SIZE 24u
#define NL_RELA_SIZE 24u

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr64(uint8_t* p, uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i) {
        p[i] = (uint8_t)(v >> (8u * i));
    }
}

/* Whether [at, at + len) lies inside [0, limit). */
static int in_range(uint64_t at, uint64_t len, uint64_t limit) {
    return at <= limit && len <= limit - at;
}

/* The file bytes of image range [vaddr, vaddr + len): a pointer into the ELF
 * when one segment's file bytes hold all of it, else NULL. */
static const uint8_t* file_at(const native_lib_image_t* img, uint64_t vaddr, uint64_t len) {
    for (uint32_t i = 0; i < img->segment_count; ++i) {
        const native_lib_segment_t* s = &img->segments[i];
        if (vaddr >= s->vaddr && in_range(vaddr - s->vaddr, len, s->filesz)) {
            return img->elf + s->offset + (vaddr - s->vaddr);
        }
    }
    return 0;
}

/* The segment that holds all of image range [vaddr, vaddr + len), or NULL. */
static const native_lib_segment_t* segment_of(const native_lib_image_t* img, uint64_t vaddr,
                                              uint64_t len) {
    for (uint32_t i = 0; i < img->segment_count; ++i) {
        const native_lib_segment_t* s = &img->segments[i];
        if (vaddr >= s->vaddr && in_range(vaddr - s->vaddr, len, s->memsz)) {
            return s;
        }
    }
    return 0;
}

int32_t native_lib_parse(const uint8_t* elf, uint32_t size, uint16_t machine,
                         native_lib_image_t* out) {
    static const uint8_t k_ident[7] = {0x7F, 'E', 'L', 'F', 2 /* ELFCLASS64 */, 1 /* LSB */, 1};
    if (!elf || !out || size < NL_EHDR_SIZE) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    for (uint32_t i = 0; i < sizeof(k_ident); ++i) {
        if (elf[i] != k_ident[i]) {
            return WASMOS_ERR_DL_NATIVE_IMAGE;
        }
    }
    uint32_t relative = 0;
    if (machine == NL_EM_X86_64) {
        relative = NL_R_X86_64_RELATIVE;
    } else if (machine == NL_EM_AARCH64) {
        relative = NL_R_AARCH64_RELATIVE;
    } else {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    uint64_t phoff = rd64(elf + 32);
    uint16_t phentsize = rd16(elf + 54);
    uint16_t phnum = rd16(elf + 56);
    if (rd16(elf + 16) != NL_ET_DYN || rd16(elf + 18) != machine || phentsize != NL_PHDR_SIZE ||
        !in_range(phoff, (uint64_t)phnum * NL_PHDR_SIZE, size)) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }

    native_lib_image_t img = {0};
    img.elf = elf;
    img.elf_size = size;
    uint64_t dyn_off = 0;
    uint64_t dyn_size = 0;
    uint64_t end = 0;
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint8_t* ph = elf + phoff + (uint64_t)i * NL_PHDR_SIZE;
        uint32_t type = rd32(ph);
        uint32_t flags = rd32(ph + 4);
        uint64_t offset = rd64(ph + 8);
        uint64_t vaddr = rd64(ph + 16);
        uint64_t filesz = rd64(ph + 32);
        uint64_t memsz = rd64(ph + 40);
        if (type == NL_PT_DYNAMIC) {
            if (dyn_size != 0u || !in_range(offset, filesz, size)) {
                return WASMOS_ERR_DL_NATIVE_IMAGE;
            }
            dyn_off = offset;
            dyn_size = filesz;
            continue;
        }
        if (type != NL_PT_LOAD || memsz == 0u) {
            continue;
        }
        /* Ascending, and on a page of its own: two segments on one page
         * would share one page's permissions. */
        if (img.segment_count >= NATIVE_LIB_MAX_SEGMENTS || filesz > memsz ||
            !in_range(offset, filesz, size) || !in_range(vaddr, memsz, WASMOS_NLIB_MAX_IMAGE) ||
            vaddr < end || (vaddr % NL_PAGE) != (offset % NL_PAGE) ||
            (flags & NATIVE_LIB_PF_R) == 0u ||
            (flags & (NATIVE_LIB_PF_W | NATIVE_LIB_PF_X)) == (NATIVE_LIB_PF_W | NATIVE_LIB_PF_X)) {
            return WASMOS_ERR_DL_NATIVE_IMAGE;
        }
        native_lib_segment_t* s = &img.segments[img.segment_count++];
        s->vaddr = vaddr;
        s->memsz = memsz;
        s->filesz = filesz;
        s->offset = offset;
        s->flags = flags & (NATIVE_LIB_PF_R | NATIVE_LIB_PF_W | NATIVE_LIB_PF_X);
        end = (vaddr + memsz + NL_PAGE - 1u) & ~(NL_PAGE - 1u);
    }
    if (img.segment_count == 0u || dyn_size == 0u || img.segments[0].vaddr >= NL_PAGE) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    img.image_size = end;

    uint64_t hash = 0;
    uint64_t relasz = 0;
    uint64_t relaent = NL_RELA_SIZE;
    uint64_t syment = NL_SYM_SIZE;
    int has_symtab = 0;
    int has_strtab = 0;
    int has_hash = 0;
    for (uint64_t at = 0; at + NL_DYN_SIZE <= dyn_size; at += NL_DYN_SIZE) {
        uint64_t tag = rd64(elf + dyn_off + at);
        uint64_t val = rd64(elf + dyn_off + at + 8);
        if (tag == NL_DT_NULL) {
            break;
        }
        switch (tag) {
        case NL_DT_HASH:
            hash = val;
            has_hash = 1;
            break;
        case NL_DT_STRTAB:
            img.strtab = val;
            has_strtab = 1;
            break;
        case NL_DT_SYMTAB:
            img.symtab = val;
            has_symtab = 1;
            break;
        case NL_DT_STRSZ:
            img.strsz = val;
            break;
        case NL_DT_RELA:
            img.rela = val;
            break;
        case NL_DT_RELASZ:
            relasz = val;
            break;
        case NL_DT_RELAENT:
            relaent = val;
            break;
        case NL_DT_SYMENT:
            syment = val;
            break;
        case NL_DT_PLTRELSZ:
        case NL_DT_RELSZ:
        case NL_DT_RELRSZ:
            if (val != 0u) {
                return WASMOS_ERR_DL_NATIVE_IMAGE;
            }
            break;
        case NL_DT_REL:
        case NL_DT_JMPREL:
        case NL_DT_RELR:
            return WASMOS_ERR_DL_NATIVE_IMAGE;
        default:
            break;
        }
    }
    if (!has_symtab || !has_strtab || !has_hash || relaent != NL_RELA_SIZE ||
        syment != NL_SYM_SIZE || (relasz % NL_RELA_SIZE) != 0u) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    /* DT_HASH: nbucket, nchain, ...; nchain is the symbol count. */
    const uint8_t* hash_bytes = file_at(&img, hash, 8u);
    if (!hash_bytes) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    img.sym_count = rd32(hash_bytes + 4);
    img.rela_count = relasz / NL_RELA_SIZE;
    const uint8_t* syms = file_at(&img, img.symtab, img.sym_count * NL_SYM_SIZE);
    const uint8_t* strs = file_at(&img, img.strtab, img.strsz);
    const uint8_t* relas =
        img.rela_count ? file_at(&img, img.rela, img.rela_count * NL_RELA_SIZE) : elf;
    if (img.sym_count == 0u || img.sym_count > 0x100000u || img.rela_count > 0x4000000u || !syms ||
        !strs || !relas || img.strsz == 0u || strs[img.strsz - 1u] != 0u) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    for (uint64_t i = 1; i < img.sym_count; ++i) {
        const uint8_t* sym = syms + i * NL_SYM_SIZE;
        uint16_t shndx = rd16(sym + 6);
        uint64_t value = rd64(sym + 8);
        /* st_name inside the string table; defined (not SHN_UNDEF), and not
         * SHN_ABS or SHN_COMMON, whose value is no image offset. */
        if (rd32(sym) >= img.strsz || shndx == 0u || shndx >= 0xFF00u || value >= img.image_size) {
            return WASMOS_ERR_DL_NATIVE_IMAGE;
        }
    }
    for (uint64_t i = 0; i < img.rela_count; ++i) {
        const uint8_t* r = relas + i * NL_RELA_SIZE;
        uint64_t offset = rd64(r);
        uint64_t info = rd64(r + 8);
        const native_lib_segment_t* s = segment_of(&img, offset, 8u);
        if (info != relative || (offset & 7u) != 0u || !s || (s->flags & NATIVE_LIB_PF_W) == 0u) {
            return WASMOS_ERR_DL_NATIVE_IMAGE;
        }
    }
    *out = img;
    return 0;
}

void native_lib_load(const native_lib_image_t* img, uint8_t* image, uint64_t base) {
    for (uint64_t i = 0; i < img->image_size; ++i) {
        image[i] = 0;
    }
    for (uint32_t i = 0; i < img->segment_count; ++i) {
        const native_lib_segment_t* s = &img->segments[i];
        for (uint64_t b = 0; b < s->filesz; ++b) {
            image[s->vaddr + b] = img->elf[s->offset + b];
        }
    }
    const uint8_t* relas = file_at(img, img->rela, img->rela_count * NL_RELA_SIZE);
    for (uint64_t i = 0; relas && i < img->rela_count; ++i) {
        const uint8_t* r = relas + i * NL_RELA_SIZE;
        wr64(image + rd64(r), base + rd64(r + 16));
    }
}

uint32_t native_lib_page_flags(const native_lib_image_t* img, uint64_t page) {
    uint64_t lo = page * NL_PAGE;
    uint64_t hi = lo + NL_PAGE;
    uint32_t flags = 0;
    for (uint32_t i = 0; i < img->segment_count; ++i) {
        const native_lib_segment_t* s = &img->segments[i];
        if (s->vaddr < hi && s->vaddr + s->memsz > lo) {
            flags |= s->flags;
        }
    }
    return flags;
}

int native_lib_find_symbol(const native_lib_image_t* img, const uint8_t* image, const char* name,
                           uint32_t name_len, uint64_t* offset, uint64_t* size) {
    const uint8_t* syms = image + img->symtab;
    const uint8_t* strs = image + img->strtab;
    for (uint64_t i = 1; i < img->sym_count; ++i) {
        const uint8_t* sym = syms + i * NL_SYM_SIZE;
        uint32_t st_name = rd32(sym);
        uint8_t bind = (uint8_t)(sym[4] >> 4);
        /* STB_GLOBAL or STB_WEAK: what the image exports. */
        if ((bind != 1u && bind != 2u) || !in_range(st_name, (uint64_t)name_len + 1u, img->strsz)) {
            continue;
        }
        uint32_t k = 0;
        while (k < name_len && strs[st_name + k] == (uint8_t)name[k]) {
            ++k;
        }
        if (k == name_len && strs[st_name + k] == 0u) {
            *offset = rd64(sym + 8);
            *size = rd64(sym + 16);
            return 1;
        }
    }
    return 0;
}

/* The length of the NUL-terminated string at image offset `at`, at most
 * `max`; -1 when it is longer, empty, or runs out of the image. */
static int32_t image_strlen(const native_lib_image_t* img, const uint8_t* image, uint64_t at,
                            uint32_t max) {
    for (uint32_t n = 0; n <= max; ++n) {
        if (at + n >= img->image_size) {
            return -1;
        }
        if (image[at + n] == 0u) {
            return n == 0u ? -1 : (int32_t)n;
        }
    }
    return -1;
}

int32_t native_lib_bridge(const native_lib_image_t* img, const uint8_t* image, uint64_t base,
                          native_lib_bridge_t* out) {
    static const char k_symbol[] = WASMOS_NLIB_DESCRIPTOR_SYMBOL;
    uint64_t at = 0;
    uint64_t size = 0;
    if (!native_lib_find_symbol(img, image, k_symbol, sizeof(k_symbol) - 1u, &at, &size)) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    const native_lib_segment_t* seg = segment_of(img, at, sizeof(wasmos_nlib_descriptor_t));
    if (!seg || (seg->flags & NATIVE_LIB_PF_W) == 0u || (at & 7u) != 0u) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    const uint8_t* d = image + at;
    native_lib_bridge_t b;
    b.descriptor = at;
    b.fiber_count = rd32(d + 8);
    b.fiber_stack_bytes = rd32(d + 12);
    uint64_t exports = rd64(d + 24);
    b.export_count = rd32(d + 32);
    if (rd32(d) != WASMOS_NLIB_MAGIC || rd32(d + 4) != WASMOS_NLIB_ABI_VERSION ||
        b.fiber_count == 0u || b.fiber_count > WASMOS_NLIB_MAX_FIBERS ||
        b.fiber_stack_bytes < WASMOS_NLIB_MIN_FIBER_STACK ||
        b.fiber_stack_bytes > WASMOS_NLIB_MAX_FIBER_STACK ||
        (b.fiber_stack_bytes % NL_PAGE) != 0u || b.export_count > WASMOS_NLIB_MAX_EXPORTS ||
        exports < base ||
        !in_range(exports - base,
                  (uint64_t)b.export_count * sizeof(wasmos_nlib_export_t),
                  img->image_size)) {
        return WASMOS_ERR_DL_NATIVE_IMAGE;
    }
    b.exports = exports - base;
    for (uint32_t i = 0; i < b.export_count; ++i) {
        const uint8_t* e = image + b.exports + (uint64_t)i * sizeof(wasmos_nlib_export_t);
        uint64_t name = rd64(e);
        uint64_t sig = rd64(e + 8);
        uint64_t fn = rd64(e + 16);
        const native_lib_segment_t* code = fn >= base ? segment_of(img, fn - base, 1u) : 0;
        if (name < base || sig < base || !code || (code->flags & NATIVE_LIB_PF_X) == 0u ||
            image_strlen(img, image, name - base, WASMOS_NLIB_NAME_MAX) < 0 ||
            image_strlen(img, image, sig - base, WASMOS_NLIB_NAME_MAX) < 0) {
            return WASMOS_ERR_DL_NATIVE_IMAGE;
        }
    }
    *out = b;
    return 0;
}

/* Whether the NUL-terminated string at `s` is the `len` bytes at `want`. */
static int str_is(const uint8_t* s, const char* want, uint32_t len) {
    uint32_t k = 0;
    while (k < len && s[k] == (uint8_t)want[k]) {
        ++k;
    }
    return k == len && s[k] == 0u;
}

int32_t native_lib_find_export(const native_lib_bridge_t* bridge, const uint8_t* image,
                               uint64_t base, const char* name, uint32_t name_len, const char* sig,
                               uint32_t sig_len, uint64_t* fn) {
    for (uint32_t i = 0; i < bridge->export_count; ++i) {
        const uint8_t* e = image + bridge->exports + (uint64_t)i * sizeof(wasmos_nlib_export_t);
        if (!str_is(image + (rd64(e) - base), name, name_len)) {
            continue;
        }
        if (!str_is(image + (rd64(e + 8) - base), sig, sig_len)) {
            return WASMOS_ERR_DL_SIGNATURE;
        }
        *fn = rd64(e + 16);
        return 0;
    }
    return WASMOS_ERR_DL_UNRESOLVED;
}

void native_lib_set_fiber_base(const native_lib_bridge_t* bridge, uint8_t* image,
                               uint64_t fiber_base) {
    wr64(image + bridge->descriptor + 16u, fiber_base);
}

uint64_t native_lib_fiber_region(const native_lib_bridge_t* bridge) {
    return (uint64_t)bridge->fiber_count * ((uint64_t)bridge->fiber_stack_bytes + NL_PAGE);
}

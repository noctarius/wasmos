/* native_lib.h - Loading a self-contained native shared object: the native
 * payload of a native-backed library (wasmos_native_lib.h;
 * docs/architecture/41-dynamic-libraries.md).
 *
 * The module validates an ELF64 ET_DYN image, lays its PT_LOAD segments out in
 * a caller-supplied buffer, applies its relative relocations for a load
 * address, and looks symbols up in its dynamic symbol table. It knows nothing
 * of the runtime that calls the image or of the address space it is mapped
 * into: the caller owns the buffer and the mappings (native_lib_map.h maps one
 * into a page-table root). Nothing here allocates, and every read of the file
 * and of the image is bounds-checked. Failures are packed codes of the dl
 * domain (abi/errors.yaml). */
#ifndef NATIVE_LIB_H
#define NATIVE_LIB_H

#include <stdint.h>

#include "wasmos_native_lib.h"

/* PT_LOAD segments one image may have. */
#define NATIVE_LIB_MAX_SEGMENTS 8u

/* Segment permissions, the ELF p_flags bits. */
#define NATIVE_LIB_PF_X 1u
#define NATIVE_LIB_PF_W 2u
#define NATIVE_LIB_PF_R 4u

/* One PT_LOAD segment: memsz bytes at image offset vaddr, the first filesz of
 * them file bytes from `offset`, the rest zero. */
typedef struct {
    uint64_t vaddr;
    uint64_t memsz;
    uint64_t filesz;
    uint64_t offset;
    uint32_t flags; /* NATIVE_LIB_PF_* */
} native_lib_segment_t;

/* A validated image, as native_lib_parse describes it. `elf` is borrowed and
 * outlives the view. Addresses are offsets from the image's base: the image is
 * linked at 0 and spans [0, image_size), a multiple of 4096. */
typedef struct {
    const uint8_t* elf;
    uint32_t elf_size;
    uint64_t image_size;
    uint32_t segment_count;
    native_lib_segment_t segments[NATIVE_LIB_MAX_SEGMENTS];
    /* DT_RELA: rela_count Elf64_Rela entries at image offset rela. */
    uint64_t rela;
    uint64_t rela_count;
    /* DT_SYMTAB with the symbol count DT_HASH gives, and DT_STRTAB/DT_STRSZ. */
    uint64_t symtab;
    uint64_t sym_count;
    uint64_t strtab;
    uint64_t strsz;
} native_lib_image_t;

/* Validates `elf` (`size` bytes) as a native payload for ELF machine `machine`
 * and describes it in *out: little-endian ELF64 ET_DYN of that machine; 1 to
 * NATIVE_LIB_MAX_SEGMENTS PT_LOAD segments, page-aligned, in ascending
 * non-overlapping order from address 0, inside the file, none writable and
 * executable, spanning at most WASMOS_NLIB_MAX_IMAGE; a PT_DYNAMIC with
 * DT_SYMTAB, DT_STRTAB, DT_STRSZ and DT_HASH, each table inside a segment's
 * file bytes; every dynamic symbol defined (no SHN_UNDEF beyond entry 0);
 * every relocation of DT_RELA the machine's relative one at an 8-aligned
 * offset inside a writable segment, and no DT_REL, DT_JMPREL or DT_RELR.
 * Returns 0 or WASMOS_ERR_DL_NATIVE_IMAGE. */
int32_t native_lib_parse(const uint8_t* elf, uint32_t size, uint16_t machine,
                         native_lib_image_t* out);

/* Writes the image into `image` (img->image_size bytes): zero, then each
 * segment's file bytes, then every relative relocation resolved for the load
 * address `base`. `image` and the bytes `base` names later hold the same
 * content; the caller maps one onto the other. */
void native_lib_load(const native_lib_image_t* img, uint8_t* image, uint64_t base);

/* The union of the permissions (NATIVE_LIB_PF_*) of the segments that cover
 * any byte of image page `page`; 0 for a page no segment covers, which the
 * caller leaves unmapped. A page two segments share is refused by
 * native_lib_parse, so the union is one segment's flags. */
uint32_t native_lib_page_flags(const native_lib_image_t* img, uint64_t page);

/* Looks the defined dynamic symbol `name` (`name_len` bytes) up in the loaded
 * image. Returns 1 with its image offset in *offset and its st_size in *size,
 * 0 when the image exports no such symbol. */
int native_lib_find_symbol(const native_lib_image_t* img, const uint8_t* image, const char* name,
                           uint32_t name_len, uint64_t* offset, uint64_t* size);

/* The facade's side of a loaded image: the descriptor's values and where its
 * export table lies. */
typedef struct {
    uint64_t descriptor; /* image offset of the wasmos_nlib_descriptor_t */
    uint32_t fiber_count;
    uint32_t fiber_stack_bytes;
    uint64_t exports; /* image offset of the wasmos_nlib_export_t table */
    uint32_t export_count;
} native_lib_bridge_t;

/* Reads and validates the descriptor (WASMOS_NLIB_DESCRIPTOR_SYMBOL) of the
 * image loaded at `base`: its magic and ABI version, the fiber bounds of
 * wasmos_native_lib.h, a descriptor inside a writable segment, an export table
 * inside the image, and every export's name and signature NUL-terminated
 * inside the image and its function inside an executable segment. Returns 0
 * or WASMOS_ERR_DL_NATIVE_IMAGE. */
int32_t native_lib_bridge(const native_lib_image_t* img, const uint8_t* image, uint64_t base,
                          native_lib_bridge_t* out);

/* The bridged export `name` (`name_len` bytes) of the image loaded at `base`,
 * which must have signature `sig` (`sig_len` bytes, WARP's signature string).
 * Returns 0 with the function's address (base included) in *fn,
 * WASMOS_ERR_DL_UNRESOLVED when the descriptor names no such export, or
 * WASMOS_ERR_DL_SIGNATURE when its signature differs. */
int32_t native_lib_find_export(const native_lib_bridge_t* bridge, const uint8_t* image,
                               uint64_t base, const char* name, uint32_t name_len, const char* sig,
                               uint32_t sig_len, uint64_t* fn);

/* Writes `fiber_base` into the descriptor's fiber_base field. */
void native_lib_set_fiber_base(const native_lib_bridge_t* bridge, uint8_t* image,
                               uint64_t fiber_base);

/* Bytes of fiber region the descriptor asks for: fiber_count slots of one
 * guard page and fiber_stack_bytes of stack. */
uint64_t native_lib_fiber_region(const native_lib_bridge_t* bridge);

#endif

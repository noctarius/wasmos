/* native_lib_map.h - A native shared object (native_lib.h) in physical frames
 * and in a page-table root.
 *
 * The image lives in one contiguous run of frames the kernel reaches through
 * the physmap, loaded and relocated for one fixed user base, and is mapped
 * into a root page by page with each segment's permissions. The module is
 * independent of the runtime that calls the image: WARP's link-set loader
 * places a native-backed library's payload with it
 * (docs/architecture/41-dynamic-libraries.md). */
#ifndef NATIVE_LIB_MAP_H
#define NATIVE_LIB_MAP_H

#include <stdint.h>

#include "native_lib.h"

/* One loaded image. `phys` is 0 for an empty record. */
typedef struct {
    native_lib_image_t image;
    uint64_t base;  /* user virtual address of image offset 0, page-aligned */
    uint64_t phys;  /* first frame of the image, image.image_size bytes */
    uint64_t pages; /* image.image_size / 4096 */
} native_lib_mapping_t;

#ifdef __cplusplus
extern "C" {
#endif

/* Validates `elf` (`size` bytes, borrowed until native_lib_release) for
 * `machine`, allocates the image's frames and loads the image relocated for
 * `base` (native_lib_parse, native_lib_load). Nothing is mapped. Returns 0
 * with *out filled, WASMOS_ERR_DL_NATIVE_IMAGE for an image that does not
 * validate, or WASMOS_ERR_DL_LAYOUT when no run of frames is free; *out is
 * empty on failure. */
int32_t native_lib_place(const uint8_t* elf, uint32_t size, uint16_t machine, uint64_t base,
                         native_lib_mapping_t* out);

/* The kernel's alias of the loaded image, image.image_size bytes. */
uint8_t* native_lib_bytes(const native_lib_mapping_t* m);

/* Maps the image at m->base in `root`: every page a segment covers, user,
 * with that segment's permissions (never writable and executable), after
 * synchronising the instruction cache for the image. Returns 0, or
 * WASMOS_ERR_DL_LAYOUT with the pages mapped so far left in place for
 * native_lib_unmap. */
int32_t native_lib_map(const native_lib_mapping_t* m, uint64_t root);

/* Removes the image's pages from `root` on every CPU. The frames stay the
 * mapping's. */
void native_lib_unmap(const native_lib_mapping_t* m, uint64_t root);

/* Frees the image's frames and empties the record. No root may still map
 * them: the caller unmapped the image or is destroying every root it was
 * mapped in. */
void native_lib_release(native_lib_mapping_t* m);

#ifdef __cplusplus
}
#endif

#endif

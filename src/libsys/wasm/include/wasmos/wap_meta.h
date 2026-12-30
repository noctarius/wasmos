/* wap_meta.h - reading a .wap package's metadata: its header, its asset table
 * and the app manifest (CBOR) among the assets.
 *
 * Pure functions over bytes the caller has already read; nothing here does I/O or
 * allocates. The CBOR is parsed and validated by TinyCBOR (libs/tinycbor). The
 * functions and the TinyCBOR they use are in libcbor: a module calling them links
 * -lcbor, or names libcbor.wlp in its [libraries] needed list; TinyCBOR's own API
 * (cbor.h) is in the SDK too. A reader fetches the header first (sizeof(wasmos_app_header_t)
 * bytes), asks wasmos_wap_read_header where the asset table is, reads exactly
 * that range, and looks assets up in it. The layout is wasmos_wap_format.h; the
 * contract -- the asset rules and the manifest's keys -- is
 * docs/architecture/13-runtime-and-packaging.md.
 *
 * Every function returns WASMOS_ERR_NONE (0) or a negative packed code of the
 * `package` domain (abi/errors.yaml). The bytes are untrusted: every function
 * bounds-checks what it reads, and a pointer it hands back points into the
 * caller's buffer and is valid as long as that buffer is.
 *
 * Guest-side only: the native libsys has no counterpart, because nothing native
 * reads packages (the kernel frames the asset table itself and never decodes a
 * manifest). */
#ifndef WASMOS_WAP_META_H
#define WASMOS_WAP_META_H

#include <stdint.h>
#include "wasmos_driver_abi.h"
#include "wasmos_wap_format.h"

/* What a package header says about the package and where its assets are. */
typedef struct {
    uint32_t flags; /* WASMOS_APP_FLAG_* */
    uint32_t asset_count;
    uint32_t asset_offset; /* absolute byte offset of the asset table */
    uint32_t asset_size;   /* 0 when the package has no assets */
} wasmos_wap_info_t;

/* Validates the package header in the first `len` bytes of `head` (magic,
 * version, header size, asset bounds, an asset range that ends within 32 bits)
 * and fills *out.
 * WASMOS_ERR_PACKAGE_BAD_HEADER when it is not a header of this version. */
int32_t wasmos_wap_read_header(const uint8_t* head, uint32_t len, wasmos_wap_info_t* out);

/* The capability kinds the package whose first `len` bytes are `head` declares,
 * as a mask of 1 << WASMOS_CAP_* (ipc.basic, which every process holds, has
 * no bit). The capability records follow the header, the name, the entry and
 * the dependency records (wasmos_wap_format.h): WASMOS_ERR_PACKAGE_SHORT with
 * *needed set to how many bytes they end at when `len` stops short of that --
 * read that far and ask again. WASMOS_ERR_PACKAGE_BAD_HEADER for a header this
 * reader does not know, WASMOS_ERR_PACKAGE_BAD_CAPS for a record running past
 * the header's bounds or a name that is no capability (wasmos_cap_names.h).
 * `needed` may be NULL. */
/* Bound the capability walk keeps to: a longer package name, entry or
 * capability name is not a package the packer makes. The number of capability
 * records is the header's cap_count, bounded only by the package's bytes. */
#define WASMOS_APP_MAX_HEAD_NAME 255u
/* How far past a cut-short record a SHORT answer asks to read. */
#define WASMOS_APP_CAPS_READ_SLACK 512u
int32_t wasmos_wap_cap_mask(const uint8_t* head, uint32_t len, uint32_t* out_mask,
                            uint32_t* needed);

/* One asset, pointing into the table it was found in. `name` is not
 * NUL-terminated. */
typedef struct {
    uint16_t format; /* WASMOS_APP_ASSET_FORMAT_*; skip formats you do not know */
    const char* name;
    uint32_t name_len;
    const uint8_t* data;
    uint32_t size;
} wasmos_wap_asset_t;

/* The asset at position `index` of the table (`size` bytes holding `count`
 * records, as wasmos_wap_read_header reported). Validates every record up to and
 * including that one. WASMOS_ERR_PACKAGE_NO_ASSET past the end,
 * WASMOS_ERR_PACKAGE_BAD_ASSETS on broken framing. */
int32_t wasmos_wap_asset_at(const uint8_t* table, uint32_t size, uint32_t count, uint32_t index,
                            wasmos_wap_asset_t* out);

/* The asset named `name` (NUL-terminated). Validates the whole table, so a
 * repeated name is BAD_ASSETS rather than whichever copy comes first.
 * WASMOS_ERR_PACKAGE_NO_ASSET when there is none. */
int32_t wasmos_wap_asset_find(const uint8_t* table, uint32_t size, uint32_t count, const char* name,
                              wasmos_wap_asset_t* out);

/* The package's app manifest: the asset WASMOS_APP_MANIFEST_ASSET, which must be
 * CBOR, at most WASMOS_APP_MANIFEST_MAX bytes, and valid in the subset below
 * (wasmos_cbor_validate). *root is the manifest's top-level item.
 * WASMOS_ERR_PACKAGE_NO_ASSET when the package has none (it is not an app the
 * desktop lists), _MANIFEST_NOT_CBOR / _MANIFEST_TOO_LARGE, or what
 * wasmos_wap_asset_find and wasmos_cbor_validate return. */
struct wasmos_cbor_item;
int32_t wasmos_wap_manifest(const uint8_t* table, uint32_t size, uint32_t count,
                            struct wasmos_cbor_item* root);

/* ---- the app manifest's CBOR ----------------------------------------------------
 * A restricted, deterministic subset of RFC 8949: maps with text keys, text
 * strings (UTF-8), unsigned and negative integers, false/true, arrays; heads in
 * their shortest form; map keys strictly ascending by encoded bytes (so no
 * duplicates); nesting at most WASMOS_CBOR_MAX_DEPTH. Validate a buffer once,
 * then navigate it with the accessors, which assume a validated buffer but still
 * never read outside the item they are given. */

#define WASMOS_CBOR_MAX_DEPTH 8u

/* One encoded item: its first byte and its whole encoded length. */
typedef struct wasmos_cbor_item {
    const uint8_t* p;
    uint32_t len;
} wasmos_cbor_item_t;

/* Validates that `buf` is exactly one item of the subset and returns it as
 * *root. WASMOS_ERR_PACKAGE_CBOR_MALFORMED / _UNSUPPORTED / _NOT_DETERMINISTIC /
 * _TOO_DEEP name what is wrong. */
int32_t wasmos_cbor_validate(const uint8_t* buf, uint32_t len, wasmos_cbor_item_t* root);

/* The value under text key `key` (NUL-terminated) of map *map.
 * WASMOS_ERR_PACKAGE_CBOR_TYPE when *map is not a map, _CBOR_NO_KEY when the key
 * is absent. */
int32_t wasmos_cbor_map_get(const wasmos_cbor_item_t* map, const char* key,
                            wasmos_cbor_item_t* out);

/* The text of a text-string item, not NUL-terminated. */
int32_t wasmos_cbor_text(const wasmos_cbor_item_t* item, const char** s, uint32_t* len);

/* An unsigned integer item's value. */
int32_t wasmos_cbor_uint(const wasmos_cbor_item_t* item, uint64_t* value);

/* A false/true item, as 0 or 1. */
int32_t wasmos_cbor_bool(const wasmos_cbor_item_t* item, int* value);

/* An array item's element count. */
int32_t wasmos_cbor_array_len(const wasmos_cbor_item_t* array, uint32_t* count);

/* Element `index` of an array item. _CBOR_NO_KEY past the end. */
int32_t wasmos_cbor_array_at(const wasmos_cbor_item_t* array, uint32_t index,
                             wasmos_cbor_item_t* out);

#endif

#ifndef APPREG_CATALOG_H
#define APPREG_CATALOG_H

/* appreg_catalog.h - the build's app catalog as the registry reads it: the
 * payload of /wasmos/system/apps.catalog (WASMOS_SIGNED_FILE_KIND_APP_CATALOG,
 * src/drivers/include/wasmos_signed_file_format.h), handed over by the process
 * manager once the file verified (PROC_IPC_SIGNED_FILE_READ).
 *
 * Pure: the caller hands over the payload's bytes; nothing here does I/O. The
 * parse checks every length against the payload and every count and prefix
 * against the format's limits, so a lookup never reads past it. The registry
 * decides whether to trust the payload (docs/architecture/23-cli-and-user-
 * space.md, "App Registry"). */

#include <stdint.h>

/* One package the catalog describes. `path` (path_len bytes, not
 * NUL-terminated) and `prefix` point into the catalog's payload. */
typedef struct {
    const char* path;
    uint32_t path_len;
    uint32_t size;  /* the package's size when the build made it */
    uint32_t trust; /* APP_TRUST_SYSTEM, _PUBLISHER, _UNSIGNED or _INVALID */
    uint8_t key_id[16];
    const uint8_t* prefix; /* through the end of the asset table; empty without assets */
    uint32_t prefix_len;
} appreg_catalog_entry_t;

typedef struct {
    uint8_t* payload; /* owned */
    uint32_t payload_size;
    /* The directories it covers, each `dir_lens[i]` bytes into the payload,
     * absolute and without a trailing '/'. */
    const char** dirs;
    uint32_t* dir_lens;
    uint32_t dir_count;
    appreg_catalog_entry_t* entries; /* sorted bytewise by path, no path twice */
    uint32_t entry_count;
} appreg_catalog_t;

/* Parse the `size`-byte catalog payload at `payload` into `c`, which takes the
 * bytes over on success (freed by appreg_catalog_clear) and leaves them the
 * caller's on failure. Refused as WASMOS_ERR_APPREG_BAD_CATALOG: a version
 * other than WASMOS_APP_CATALOG_VERSION, a reserved field not 0, more
 * directories or entries than WASMOS_APP_CATALOG_MAX_DIRS / _MAX_ENTRIES, a
 * directory or path that is not absolute, ends in '/', holds a NUL or is
 * longer than WASMOS_APP_CATALOG_MAX_PATH, a path that does not lie directly
 * in one of the directories, paths out of order or repeated, a trust level
 * outside SYSTEM, PUBLISHER, UNSIGNED and INVALID, a prefix over
 * WASMOS_APP_CATALOG_MAX_PREFIX, any length that runs past the payload, or
 * bytes after the last entry. WASMOS_NOMEM when the index cannot be
 * allocated. */
int32_t appreg_catalog_parse(appreg_catalog_t* c, uint8_t* payload, uint32_t size);

/* The entry for the package at absolute `path` (NUL-terminated), NULL when
 * the catalog has none. */
const appreg_catalog_entry_t* appreg_catalog_find(const appreg_catalog_t* c, const char* path);

/* Free what the catalog holds; it is empty and reusable afterwards. */
void appreg_catalog_clear(appreg_catalog_t* c);

#endif /* APPREG_CATALOG_H */

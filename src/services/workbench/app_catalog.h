#ifndef WORKBENCH_APP_CATALOG_H
#define WORKBENCH_APP_CATALOG_H

/* app_catalog.h - the installed applications the workbench's Applications
 * menu lists: one entry per launcher of every package whose app manifest has
 * launchers (docs/architecture/13-runtime-and-packaging.md, "App Manifest").
 *
 * Pure: the caller reads each package's asset table and hands it over; nothing
 * here does I/O. Every string and icon is the catalog's own copy, so the
 * table's buffer may be reused as soon as app_catalog_add_package returns.
 * Entries live until app_catalog_clear. */

#include <stdint.h>

/* One start-menu entry: a launcher of one package. */
typedef struct {
    char* name;     /* the launcher's `name`, else the app's `display_name` */
    char* category; /* the launcher's `category`, else the app's, else "Other" */
    char* path;     /* the package's path */
    /* The launcher's `args` as a spawn argument list: each argument followed
     * by a NUL, `args_len` bytes in all, 0 for none (PROC_IPC_SPAWN_PATH,
     * abi/opcodes.yaml). The process gets them unchanged as its argv. */
    char* args;
    uint32_t args_len;
    /* The icon asset's bytes (the launcher's `icon`, else the app's), NULL
     * when there is none or the package does not carry the asset it names. */
    uint8_t* icon;
    uint32_t icon_size;
    uint16_t icon_format; /* WASMOS_APP_ASSET_FORMAT_* */
    /* The capability kinds the package declares (wasmos_wap_cap_mask; 1 <<
     * WASMOS_CAP_*), meaningful iff caps_known: set by the scan, which reads
     * the capability records with the rest of the header. */
    uint32_t cap_mask;
    uint8_t caps_known;
} app_entry_t;

typedef struct {
    app_entry_t* items;
    uint32_t count;
    uint32_t capacity;
} app_catalog_t;

/* Add every launcher of the package at `path`, whose asset table is the `size`
 * bytes at `table` holding `count` records (wasmos_wap_read_header). A package
 * with no app manifest, or a manifest without launchers, adds nothing and is
 * WASMOS_ERR_NONE. Returns a negative `package` code when the table or the
 * manifest is malformed (nothing is added then), and WASMOS_NOMEM. */
int32_t app_catalog_add_package(app_catalog_t* catalog, const char* path, const uint8_t* table,
                                uint32_t size, uint32_t count);

/* Order the entries by category, then name (bytewise). */
void app_catalog_sort(app_catalog_t* catalog);

/* The first entry named `name` (bytewise), NULL when there is none. */
const app_entry_t* app_catalog_find(const app_catalog_t* catalog, const char* name);

/* Free every entry; the catalog is empty and reusable afterwards. */
void app_catalog_clear(app_catalog_t* catalog);

#endif /* WORKBENCH_APP_CATALOG_H */

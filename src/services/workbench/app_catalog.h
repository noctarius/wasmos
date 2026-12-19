#ifndef WORKBENCH_APP_CATALOG_H
#define WORKBENCH_APP_CATALOG_H

/* app_catalog.h - the installed applications the workbench's Applications
 * menu lists: one entry per launcher of every package whose app manifest has
 * launchers (docs/architecture/13-runtime-and-packaging.md, "App Manifest");
 * and the document types they open: one record per extension each package's
 * `documents` claims, launchers or not.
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
    /* The package's trust as the app registry verified it (APP_TRUST_*, with
     * WASMOS_APPREG_ENTRY_* flags and the key its signature names); set only
     * in the registry's catalog (src/services/appreg) and in one built from
     * its records (app_catalog_add_record), zero elsewhere. */
    uint8_t trust;
    uint8_t trust_flags;
    uint8_t key_id[16];
    /* `trust` is the registry's answer: set by app_catalog_add_record. A scan's
     * entry says nothing about trust. */
    uint8_t trust_known;
} app_entry_t;

/* The roles of a document type (the manifest's `role`), in the order the
 * openers of a document are offered. */
#define APP_DOC_EDITOR 0u
#define APP_DOC_VIEWER 1u

/* One extension a package opens. */
typedef struct {
    char* extension; /* as the manifest has it: no dot */
    char* app;       /* the app's display_name */
    char* path;      /* the package's path */
    uint32_t role;   /* APP_DOC_* */
    /* As app_entry_t's: set only in the registry's catalog. */
    uint8_t trust;
    uint8_t trust_flags;
} app_doc_t;

typedef struct {
    app_entry_t* items;
    uint32_t count;
    uint32_t capacity;
    app_doc_t* docs;
    uint32_t doc_count;
    uint32_t doc_capacity;
} app_catalog_t;

/* Add every launcher and every document extension of the package at `path`,
 * whose asset table is the `size` bytes at `table` holding `count` records
 * (wasmos_wap_read_header). A package with no app manifest adds nothing and is
 * WASMOS_ERR_NONE. A document whose `role` is neither "editor" nor "viewer",
 * or whose `extensions` is not an array of text, is left out. Returns a
 * negative `package` code when the table or the manifest is malformed
 * (nothing is added then), and WASMOS_NOMEM. */
int32_t app_catalog_add_package(app_catalog_t* catalog, const char* path, const uint8_t* table,
                                uint32_t size, uint32_t count);

/* Add the entry of the app registry's LIST record (wasmos_appreg_entry_t,
 * wasmos_driver_abi.h) at `data`, of which `avail` bytes were written, as
 * the registry sent it: its name, category, path, arguments, icon,
 * capability kinds (caps_known), and trust (trust_known). *used gets the
 * record's size. WASMOS_ERR_NONE; WASMOS_INVAL for a record that does not fit
 * `avail` or whose lengths do not fit its size; WASMOS_NOMEM. */
int32_t app_catalog_add_record(app_catalog_t* catalog, const uint8_t* data, uint32_t avail,
                               uint32_t* used);

/* Order the entries by category, then name, then path (bytewise), then
 * arguments, so a catalog's order never depends on its listing order; and the document
 * records by extension (ASCII case ignored), role, app name, then path. */
void app_catalog_sort(app_catalog_t* catalog);

/* The apps that open the file named `name` (a path or a bare name): the
 * records whose extension equals the name's last suffix after a dot, ASCII
 * case ignored, one per package (a package's editor record before its viewer
 * one), editors first, then by app name and path -- the order a sorted
 * catalog has them in. Writes at most `max` record pointers to `out` and
 * returns how many there are in all; 0 when the name has no extension (a
 * name whose only dot is its first byte has none) or nothing claims it. */
uint32_t app_catalog_openers(const app_catalog_t* catalog, const char* name, const app_doc_t** out,
                             uint32_t max);

/* The first entry named `name` (bytewise), NULL when there is none. */
const app_entry_t* app_catalog_find(const app_catalog_t* catalog, const char* name);

/* Free every entry; the catalog is empty and reusable afterwards. */
void app_catalog_clear(app_catalog_t* catalog);

#endif /* WORKBENCH_APP_CATALOG_H */

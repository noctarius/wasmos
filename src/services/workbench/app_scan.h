#ifndef WORKBENCH_APP_SCAN_H
#define WORKBENCH_APP_SCAN_H

/* app_scan.h - fills an app catalog from the packages in a search path, and
 * lists the desktop directory, asynchronously, on an event loop.
 *
 * The search path is a ':'-separated list of directories (APP_PATH). For each
 * directory the scan moves this process's working directory there and lists
 * it (FS_IPC_CHDIR_REQ, FS_IPC_READDIR_REQ in chunks); for each `*.wap` entry it
 * opens the package and reads its header and then up to the end of its asset
 * table (FS_IPC_OPEN_REQ, FS_IPC_READ_REQ, FS_IPC_CLOSE_REQ; no SEEK, which not
 * every backend has), and hands the table to app_catalog_add_package. Last it
 * moves the working directory back to the VFS root, which the apps this
 * process starts inherit. docs/architecture/18-filesystem-stack.md is the
 * protocol.
 *
 * The desktop directory is listed the same way, after the search path, when
 * the scan is asked for it: every entry whose name does not start with '.',
 * each marked a directory or not, and the `*.wap` files among them read like
 * the search path's into a catalog of their own. Each symbolic link among them
 * is then STATed, following it (FS_IPC_STAT_REQ without FS_PATH_NOFOLLOW): a
 * link to a directory is marked one; any other, one that leads nowhere
 * included, is a file. One scan does both because
 * both move the one working directory this process has. A desktop directory
 * that is not there is an empty listing (`found` 0), not a failure.
 *
 * One request is in flight at a time, as an intent on `loop`, from
 * `reply_endpoint`. The scan owns one transfer buffer, lent fs-manager
 * READ|WRITE once and reused by every request, and releases it at the end. A
 * directory that is not there and a package that cannot be read or parsed are
 * skipped. A request fs-manager refuses as WASMOS_ERR_FS_CLIENT_INFLIGHT (its
 * cap on this process's plain-IPC requests in flight,
 * docs/architecture/33-completion-ports.md, "Plain IPC") is sent again after a
 * pause (app_scan_tick), a bounded number of times; past that, and on any
 * other failure of the filesystem, WASMOS_ERR_FS_BUSY included, the scan
 * fails. A failing scan still
 * moves the working directory back to the root when the filesystem answers.
 *
 * A scan with a lookup (app_scan_set_lookup) asks it about every `*.wap` entry
 * of the search path, by absolute path, before opening the package: a package
 * the lookup knows is cataloged from the prefix it supplies, and never opened
 * (the app registry's boot pass, docs/architecture/23-cli-and-user-space.md,
 * "App Registry"). The desktop directory is always read. */

#include <stdint.h>

#include "app_catalog.h"
#include "wasmos/libsys.h"

/* What a scan reads: one or both. */
#define APP_SCAN_APPS 1u    /* the packages of the search path */
#define APP_SCAN_DESKTOP 2u /* the entries of the desktop directory */

/* One entry of the desktop directory. A symbolic link (`is_link`) is a
 * directory when the STAT that follows it found one. */
typedef struct {
    char* name;
    uint8_t is_dir;
    uint8_t is_link;
} desktop_entry_t;

/* The desktop directory as one scan found it, in listing order. */
typedef struct {
    desktop_entry_t* items;
    uint32_t count, capacity;
    /* The launchers of its `*.wap` entries, each with the package's path
     * (sorted, as the search path's). */
    app_catalog_t packages;
    int32_t found; /* the directory is there */
} desktop_listing_t;

/* Free every entry and package; the listing is empty and reusable. */
void desktop_listing_clear(desktop_listing_t* listing);

/* What a scan built: `what` is the APP_SCAN_* it was asked for; a part it was
 * not asked for is empty. */
typedef struct {
    uint32_t what;
    app_catalog_t catalog;     /* APP_SCAN_APPS: the search path's launchers, sorted */
    desktop_listing_t desktop; /* APP_SCAN_DESKTOP */
} app_scan_result_t;

/* Called once per scan with what it built and WASMOS_ERR_NONE, or with empty
 * parts and the code that ended the scan. The callee takes both parts over
 * and must app_catalog_clear / desktop_listing_clear them. */
typedef void (*app_scan_done_fn)(void* user, app_scan_result_t* result, int32_t status);

typedef struct app_scan app_scan_t;

/* A new scan record, not started; NULL when memory is short. */
app_scan_t* app_scan_create(void);

/* Start a scan of `what` (APP_SCAN_*): the search path `app_path` and the
 * absolute directory `desktop_dir` (each copied; either may be NULL when
 * `what` does not ask for it). WASMOS_ERR_NONE when the scan has begun:
 * `done` reports its outcome, possibly before this returns. Otherwise `done`
 * is not called and the code says why: WASMOS_AGAIN while a scan is in flight,
 * WASMOS_INVAL for bad arguments, or the transfer buffer's acquire/borrow code. */
int32_t app_scan_start(app_scan_t* scan, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                       int32_t fs_endpoint, uint32_t what, const char* app_path,
                       const char* desktop_dir, app_scan_done_fn done, void* user);

/* What a scan knows of the package at absolute `path` without reading it:
 * 1 with `*prefix` and `*prefix_len` set to the package's bytes from its start
 * through the end of its asset table (0 bytes for a package without assets,
 * which is not listed), or 0 to read the package. The prefix must stay valid
 * until the lookup is next asked or the scan ends. */
typedef int (*app_scan_lookup_fn)(void* user, const char* path, const uint8_t** prefix,
                                  uint32_t* prefix_len);

/* Set the lookup the scans of `scan` from now on ask (NULL for none, the
 * default). Not while a scan is in flight: WASMOS_AGAIN then. */
int32_t app_scan_set_lookup(app_scan_t* scan, app_scan_lookup_fn lookup, void* user);

/* Whether a scan is in flight. */
int app_scan_busy(const app_scan_t* scan);

/* The search path is no longer wanted from the scan in flight (the app
 * registry's listing names its apps): no further directory or package of it is
 * asked about, and a request of it waiting to be sent again after an
 * FS_CLIENT_INFLIGHT refusal is not sent. Once the request in flight is
 * answered -- a package it opened is closed first -- the scan lists the
 * desktop directory when asked for it, moves the working directory back to the
 * root and ends as before, with APP_SCAN_APPS cleared from its result's `what`
 * and an empty catalog. That holds also for a drop while the scan moves back to
 * the root after a search path it read to its end and no desktop directory:
 * the catalog it had built is discarded. Nothing happens when no scan is in
 * flight, the scan was not asked for the search path, or it has moved on to
 * the desktop directory, whose listing it then ends with the catalog whole. */
void app_scan_drop_apps(app_scan_t* scan);

/* The filesystem answers the scan record has taken since app_scan_create,
 * over all its scans: a count that only grows (wrapping at 2^32), for an owner
 * that reports how far a scan has come. */
uint32_t app_scan_steps(const app_scan_t* scan);

/* Drive the scan's timers; call it from the owner's loop on every pass. A
 * request refused FS_CLIENT_INFLIGHT is sent again once its pause is over, and
 * a request that has waited more than `stall_ticks` scheduler ticks (the
 * filesystem stopped answering) is given up: its intent is cancelled and `done`
 * is called with WASMOS_TIMEOUT. */
void app_scan_tick(app_scan_t* scan, int32_t now_ticks, int32_t stall_ticks);

#endif /* WORKBENCH_APP_SCAN_H */

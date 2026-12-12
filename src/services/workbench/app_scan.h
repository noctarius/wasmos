#ifndef WORKBENCH_APP_SCAN_H
#define WORKBENCH_APP_SCAN_H

/* app_scan.h - fills an app catalog from the packages in a search path,
 * asynchronously, on an event loop.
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
 * One request is in flight at a time, as an intent on `loop`, from
 * `reply_endpoint`. The scan owns one transfer buffer, lent fs-manager
 * READ|WRITE once and reused by every request, and releases it at the end. A
 * directory that is not there and a package that cannot be read or parsed are
 * skipped. A request a backend refuses as WASMOS_ERR_FS_BUSY is sent again
 * after a pause (app_scan_tick), a bounded number of times; past that, and on
 * any other failure of the filesystem, the scan fails. A failing scan still
 * moves the working directory back to the root when the filesystem answers. */

#include <stdint.h>

#include "app_catalog.h"
#include "wasmos/libsys.h"

/* Called once per scan with the catalog it built (sorted; the callee takes it
 * over and must app_catalog_clear it) and WASMOS_ERR_NONE, or with an empty
 * catalog and the code that ended the scan. */
typedef void (*app_scan_done_fn)(void* user, app_catalog_t* catalog, int32_t status);

typedef struct app_scan app_scan_t;

/* A new scan record, not started; NULL when memory is short. */
app_scan_t* app_scan_create(void);

/* Start scanning `app_path` (copied). WASMOS_ERR_NONE when the scan has begun:
 * `done` reports its outcome, possibly before this returns. Otherwise `done`
 * is not called and the code says why: WASMOS_AGAIN while a scan is in flight,
 * WASMOS_INVAL for bad arguments, or the transfer buffer's acquire/borrow code. */
int32_t app_scan_start(app_scan_t* scan, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                       int32_t fs_endpoint, const char* app_path, app_scan_done_fn done,
                       void* user);

/* Whether a scan is in flight. */
int app_scan_busy(const app_scan_t* scan);

/* Drive the scan's timers; call it from the owner's loop on every pass. A
 * request refused as busy is sent again once its pause is over, and a request
 * that has waited more than `stall_ticks` scheduler ticks (the filesystem
 * stopped answering) is given up: its intent is cancelled and `done` is called
 * with WASMOS_TIMEOUT. */
void app_scan_tick(app_scan_t* scan, int32_t now_ticks, int32_t stall_ticks);

#endif /* WORKBENCH_APP_SCAN_H */

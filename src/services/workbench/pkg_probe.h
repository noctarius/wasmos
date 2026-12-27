#ifndef WORKBENCH_PKG_PROBE_H
#define WORKBENCH_PKG_PROBE_H
/* pkg_probe.h - what one package declares: the capability kinds of the package
 * at an absolute path, or its start through the asset table, read
 * asynchronously on an event loop.
 *
 * The probe opens the file (FS_IPC_OPEN_REQ), reads from its start
 * (FS_IPC_READ_REQ) until wasmos_wap_cap_mask has every capability record --
 * the header, name, entry and dependency records come first -- and closes it.
 * One request is in flight at a time, as an intent on `loop`, from
 * `reply_endpoint`, through a transfer buffer the probe owns and lends
 * fs-manager READ|WRITE; everything is released when it ends.
 * docs/architecture/18-filesystem-stack.md is the protocol. */
#include <stdint.h>
#include "wasmos/libsys.h"

/* Runs once: WASMOS_ERR_NONE and the mask (1 << WASMOS_CAP_*), or
 * WASMOS_ERR_WORKBENCH_BAD_PACKAGE when the path cannot be opened or read or is
 * not a package whose capability records parse, WASMOS_TIMEOUT when the
 * filesystem stopped answering (pkg_probe_tick), or the transport's failure. */
typedef void (*pkg_probe_done_fn)(void* user, int32_t status, uint32_t cap_mask);

/* Start probing `path` (copied). WASMOS_ERR_NONE when it has begun (`done`
 * reports, never before this returns), else the code it could not start with
 * (`done` is not called). */
int32_t pkg_probe_start(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint, int32_t fs_endpoint,
                        const char* path, pkg_probe_done_fn done, void* user);

/* An assets probe reads from the package's start through the end of its asset
 * table (wasmos_wap_read_header; just the header when it has no assets) and
 * its capability records, at most WASMOS_APP_MAX_ASSET_BYTES of table starting
 * no farther than that, as the app scan does. Runs once: WASMOS_ERR_NONE, the
 * capability mask and the `len` bytes read -- valid only during the call -- or
 * the codes pkg_probe_done_fn has and NULL (a package whose capability records
 * do not parse is a bad package). */
typedef void (*pkg_probe_assets_fn)(void* user, int32_t status, uint32_t cap_mask,
                                    const uint8_t* bytes, uint32_t len);

/* Start an assets probe of `path` (copied); returns as pkg_probe_start. */
int32_t pkg_probe_assets_start(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                               int32_t fs_endpoint, const char* path, pkg_probe_assets_fn done,
                               void* user);

/* Drive the probes' timers; call it from the owner's loop on every pass. A
 * request refused FS_CLIENT_INFLIGHT is sent again once its pause is over, and
 * one that has waited more than `stall_ticks` scheduler ticks is given up: its
 * probe ends with WASMOS_TIMEOUT. */
void pkg_probe_tick(int32_t now_ticks, int32_t stall_ticks);

#endif /* WORKBENCH_PKG_PROBE_H */

/* fs_manager_sysfs.h - fs-manager as the owner of /sys/mounts
 * (docs/architecture/40-sysfs.md, "Layout"): one directory per mount, named by
 * its mount_id, holding path, type, source and backend_pid, rendered from the
 * backend record when read (fsmgr_backend_render). The registration and render
 * protocol is libsys's sysfs owner helper (wasmos/libsys.h, "sysfs owners"),
 * on an endpoint of its own.
 *
 * Reading /sys/mounts/<n>/path is a request fs-manager routes to sysfs, which
 * asks fs-manager to render it: the render is served from fs-manager's main
 * loop while the read is a pending record (40-sysfs.md, "Never Blocking"). */
#ifndef WASMOS_FS_MANAGER_SYSFS_H
#define WASMOS_FS_MANAGER_SYSFS_H

#include <stdint.h>

#include "fs_manager_types.h"

/* Create the owner endpoint and start finding sysfs. `backends` is the table
 * of `count` records renders read; it must outlive the service. The endpoint
 * joins the select set `select_id`, so the main loop's park wakes for a
 * render. A failure leaves /sys/mounts empty and is logged; fs-manager runs on
 * without it. */
void fsmgr_sysfs_init(const fs_backend_t* backends, uint32_t count, int32_t proc_endpoint,
                      int32_t select_id);

/* Serve what has arrived on the owner endpoint: renders, sysfs's answers and
 * class events. Never blocks. */
void fsmgr_sysfs_poll(void);

/* The owner endpoint fsmgr_sysfs_poll serves, a member of the select set given to
 * fsmgr_sysfs_init; -1 when init failed and nothing is served. */
int32_t fsmgr_sysfs_endpoint(void);

/* A backend's mount was registered or updated in the table: register its
 * directory. Idempotent for a mount already registered. */
void fsmgr_sysfs_publish(const fs_backend_t* backend);

/* A mount is about to leave the table: unregister its directory. Its mount_id
 * is never given again, so a render already on its way for it answers "node
 * gone". */
void fsmgr_sysfs_retire(const fs_backend_t* backend);

#endif

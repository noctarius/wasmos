/* device_manager_sysfs.h - device-manager as the owner of /sys/devices
 * (docs/architecture/40-sysfs.md, "Layout"): pci/, acpi/, block/ and volume/,
 * one directory per record with one value per file, rendered from the record
 * when read. The registration and render protocol is libsys's sysfs owner
 * helper (wasmos/libsys.h, "sysfs owners"), on an endpoint of its own. */
#ifndef DEVICE_MANAGER_SYSFS_H
#define DEVICE_MANAGER_SYSFS_H

#include <stdint.h>

#include "device_manager_records.h"

/* Create the owner endpoint and start finding sysfs. Renders read the record
 * table (device_manager_records.h). The endpoint joins every select set in
 * `select_ids` (count of them, -1 entries skipped), so each of those waits
 * wakes for a render. A failure leaves /sys/devices empty and is logged;
 * device-manager runs on without it. */
void dm_sysfs_init(int32_t proc_endpoint, const int32_t* select_ids, uint32_t count);

/* The owner endpoint, -1 before init or after a failed one. */
int32_t dm_sysfs_endpoint(void);

/* Serve what has arrived on the owner endpoint: renders, sysfs's answers and
 * class events. Never blocks. */
void dm_sysfs_poll(void);

/* A record was published (or republished): register its node. Idempotent for
 * a record already registered. */
void dm_sysfs_publish(const dm_record_t* record);

/* A record is about to be dropped: unregister its node. A render already on
 * its way for it answers "node gone", since its token names a generation no
 * live record holds. Call before dm_record_drop. */
void dm_sysfs_retire(const dm_record_t* record);

/* The token of a record's attribute `attr` (0: its directory). */
uint64_t dm_sysfs_token(const dm_record_t* record, uint32_t attr);

/* Render the node `token` names into `out` (cap bytes): the value's length, or
 * WASMOS_ERR_SYSFS_NODE_GONE when it names no live record's attribute, or
 * WASMOS_ERR_SYSFS_BAD_REQUEST when the value does not fit. */
int32_t dm_sysfs_render(uint64_t token, char* out, uint32_t cap);

#endif

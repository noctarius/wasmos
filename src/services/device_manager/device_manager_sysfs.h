/* device_manager_sysfs.h - device-manager as the owner of /sys/devices
 * (docs/architecture/40-sysfs.md, "Layout"): pci/, acpi/, block/ and volume/,
 * one directory per record with one value per file, rendered from the record
 * when read. The registration and render protocol is libsys's sysfs owner
 * helper (wasmos/libsys.h, "sysfs owners"), on an endpoint of its own. */
#ifndef DEVICE_MANAGER_SYSFS_H
#define DEVICE_MANAGER_SYSFS_H

#include <stdint.h>

#include "device_manager_types.h"

/* Create the owner endpoint and start finding sysfs. `dm` is the record
 * tables renders read; it must outlive the service. The endpoint joins every
 * select set in `select_ids` (count of them, -1 entries skipped), so each of
 * those waits wakes for a render. A failure leaves /sys/devices empty and is
 * logged; device-manager runs on without it. */
void dm_sysfs_init(const device_manager_state_t* dm, int32_t proc_endpoint,
                   const int32_t* select_ids, uint32_t count);

/* The owner endpoint, -1 before init or after a failed one. */
int32_t dm_sysfs_endpoint(void);

/* Serve what has arrived on the owner endpoint: renders, sysfs's answers and
 * class events. Never blocks. */
void dm_sysfs_poll(void);

/* A record was published (or republished) in its table: register its node.
 * Idempotent for a record already registered. */
void dm_sysfs_publish_device(uint32_t slot);
void dm_sysfs_publish_block(uint32_t slot);
void dm_sysfs_publish_volume(uint32_t slot);

/* A block or volume record is about to be retired: unregister its node, and
 * end the generation of its slot so a render already on its way for it answers
 * "node gone". Call before the record is cleared. */
void dm_sysfs_retire_block(uint32_t slot);
void dm_sysfs_retire_volume(uint32_t slot);

#endif

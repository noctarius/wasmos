/* supervisor_sysfs.h - the supervisor as the owner of /sys/units
 * (docs/architecture/40-sysfs.md, "Layout"): one directory per held unit,
 * named by sv_unit_sysfs_name, holding state, restart, pid and exit, rendered
 * from the unit when read (sv_unit_render). The registration and render
 * protocol is libsys's sysfs owner helper (wasmos/libsys.h, "sysfs owners"),
 * on an endpoint of its own. */
#ifndef WASMOS_SUPERVISOR_SYSFS_H
#define WASMOS_SUPERVISOR_SYSFS_H

#include <stdint.h>

#include "supervisor_unit.h"

/* Create the owner endpoint and start finding sysfs. `units` is the table
 * renders read; it must outlive the service. The endpoint joins the select
 * set `select_id`, so the supervisor's park wakes for a render. A failure
 * leaves /sys/units empty and is logged; the supervisor runs on without it. */
void sv_sysfs_init(sv_table_t* units, int32_t proc_endpoint, int32_t select_id);

/* Serve what has arrived on the owner endpoint: renders, sysfs's answers and
 * class events. Never blocks. */
void sv_sysfs_poll(void);

/* A unit was admitted: register its directory. */
void sv_sysfs_publish(const sv_unit_t* unit);

/* A unit is about to be released: unregister its directory. Its id is never
 * given again, so a render already on its way for it answers "node gone". */
void sv_sysfs_retire(const sv_unit_t* unit);

#endif

/* wasmos_app_meta.h - Boot module metadata helpers for .wap package scanning. */
#ifndef WASMOS_APP_META_H
#define WASMOS_APP_META_H

#include <stdint.h>
#include "boot.h"
#include "wasmos_app.h"

/* Translate the package's capability requests into the DEVMGR_CAP_* mask device-manager
 * uses, recognising "io.port", "mmio.map", "irq.route" and "dma.buffer".  Any other requested
 * capability contributes no bit, so the result is a device-manager view of the request
 * set and not a complete one.  A NULL descriptor yields 0. */
uint32_t wasmos_app_driver_cap_flags(const wasmos_app_desc_t* desc);

/* The DMA budget, in 4 KiB pages, the package's dma.buffer capability record
 * declares (its flags); 0 for a package without one or a NULL descriptor.  When
 * the package declares dma.buffer more than once, the first record's budget --
 * the one capability_grant_name grants (docs/architecture/10-capability-and-policy.md,
 * "Granting Capabilities"). */
uint32_t wasmos_app_dma_budget_pages(const wasmos_app_desc_t* desc);

/* Whether every capability record of `desc` can be granted to it, as admitted with
 * `trust`, at the request of a process holding `requester_cap_mask`
 * (capability_manifest_name_check, the decision wasmos_capability_grant makes at
 * start).  Returns CAPABILITY_GRANT_OK, or the first refused record's
 * CAPABILITY_GRANT_* code with that record in *refused. */
int wasmos_app_caps_grant_check(const wasmos_app_desc_t* desc, uint32_t trust,
                                uint32_t requester_cap_mask, wasmos_app_cap_request_t* refused);

/* Whether every capability record of `desc` lies within `cap_limit`, a mask of
 * 1 << WASMOS_CAP_* (capability_manifest_name_limit_check).  Returns
 * CAPABILITY_GRANT_OK, or the first refused record's CAPABILITY_GRANT_* code with
 * that record in *refused. */
int wasmos_app_caps_limit_check(const wasmos_app_desc_t* desc, uint32_t cap_limit,
                                wasmos_app_cap_request_t* refused);

/* Parse the boot module at `module_index` into *out_desc.  Returns 0 on success, -1 for a
 * NULL argument, an index past module_count, a module that is not a .wap payload, or an
 * empty or oversized module, and the packed code wasmos_app_parse returns for a package
 * it rejects.  The descriptor
 * aliases into the boot module's bytes, which live for the lifetime of the kernel. */
int wasmos_app_module_desc(const boot_info_t* boot_info, uint32_t module_index,
                           wasmos_app_desc_t* out_desc);

/* Parse the WASMOS_APP initfs entry whose path equals `path` into *out_desc, and report
 * the index of the boot module of the same name in *out_module_index.  The descriptor
 * aliases the initfs image, not the module copy.  Returns 0 on success and -1 for a NULL
 * argument, an absent or malformed initfs, a path that matches no WASMOS_APP entry, an
 * entry whose payload escapes the image, or a package that fails to parse.  On success
 * *out_module_index is 0xFFFFFFFF when no boot module carries that name, so the caller
 * must test it before using it as an index. */
int wasmos_app_module_desc_by_initfs_path(const boot_info_t* boot_info, const char* path,
                                          uint32_t* out_module_index, wasmos_app_desc_t* out_desc);

#endif

#ifndef APPREG_DESCRIBE_H
#define APPREG_DESCRIBE_H

/* appreg_describe.h - what the app registry tells of one package file at any
 * path (APPREG_IPC_DESCRIBE_REQ; docs/architecture/23-cli-and-user-space.md,
 * "App Registry").
 *
 * A job reads the package from its start through the end of its asset table
 * (pkg_probe_assets_start: FS_IPC_OPEN/READ/CLOSE on the loop's fs channel),
 * takes the app manifest's display_name and icon from it, and asks the process
 * manager how far it trusts the package (PROC_IPC_APP_VERIFY). Every step is a
 * request on the registry's event loop, never a blocking call; one job runs at a time
 * per appreg_describe_t. Nothing is kept: every job reads and verifies afresh.
 * TODO(#640): a verification cached by file identity (volume, file id, change
 * stamp, size, keyring generation) would spare re-reading an unchanged package. */
#include <stdint.h>

#include "app_catalog.h"
#include "wasmos/libsys.h"

typedef struct appreg_describe appreg_describe_t;

/* Called once per job: WASMOS_ERR_NONE and the package as one entry -- `name`
 * the app's display_name, or the file name without ".wap" when it has none;
 * `category` empty; its icon (UI asset format) when the manifest names one;
 * `cap_mask` and caps_known; `trust`, `key_id` and trust_known, with
 * APP_TRUST_INVALID and WASMOS_APPREG_ENTRY_UNCHECKED when the process
 * manager did not answer -- valid only during the call, which may change it.
 * Otherwise WASMOS_ERR_APPREG_NOT_A_PACKAGE (the path cannot be read, or is
 * not a package whose header and asset table parse), WASMOS_TIMEOUT (the
 * filesystem stopped answering) or WASMOS_NOMEM, and NULL. */
typedef void (*appreg_describe_fn)(void* user, int32_t status, app_entry_t* entry);

/* A job record, idle; NULL when memory is short. */
appreg_describe_t* appreg_describe_create(void);

/* Whether a job runs. */
int appreg_describe_busy(const appreg_describe_t* job);

/* Describe the package at the absolute path `path` (copied), reading it on
 * `loop`'s fs channel and asking the process manager from `endpoint` on
 * `loop`. WASMOS_ERR_NONE when it has begun (`done` is
 * called later, never before this returns), WASMOS_AGAIN while a job runs,
 * else the code it could not begin with. */
int32_t appreg_describe_start(appreg_describe_t* job, wasmos_sys_event_loop_t* loop,
                              int32_t endpoint, int32_t fs_endpoint, int32_t proc_endpoint,
                              const char* path, appreg_describe_fn done, void* user);

/* Drive the job's timers on each turn of the loop: a verify unanswered for
 * `stall_ticks` describes the package unchecked. The read's own timers are
 * pkg_probe_tick's. */
void appreg_describe_tick(appreg_describe_t* job, int32_t now_ticks, int32_t stall_ticks);

#endif /* APPREG_DESCRIBE_H */

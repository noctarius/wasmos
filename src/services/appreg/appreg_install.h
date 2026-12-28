#ifndef APPREG_INSTALL_H
#define APPREG_INSTALL_H

/* appreg_install.h - the app registry's changes to its install directory
 * (docs/architecture/23-cli-and-user-space.md, "App Registry"): installing a
 * package into it and removing one from it.
 *
 * A job is a chain of intents on the registry's event loop -- filesystem
 * requests to fs-manager and one PROC_IPC_APP_VERIFY to the process manager --
 * never a blocking call. One job runs at a time per appreg_job_t. Its transfer
 * buffer is the job's own (the registry is fs-manager's client): acquired and
 * granted to fs-manager once when the job starts, reused by every request,
 * released when it ends, which also ends the grant.
 *
 * Installing `source` as <dir>/<file name of source>:
 *   MKDIR <dir> (one that exists already is fine) -> OPEN source -> OPEN
 *   <target>.part (created, truncated) -> READ/WRITE until the source ends ->
 *   CLOSE both -> PROC_IPC_APP_VERIFY <target>.part -> RENAME it over <target>.
 * What is verified is the copy that is renamed into place, so the source
 * changing after it was read changes nothing installed. A copy no trusted key
 * verifies whose digest is not allowed (APP_TRUST_INVALID) is refused,
 * WASMOS_ERR_APPREG_ALTERED: the process manager would refuse to start it. A
 * job that fails after <target>.part was created closes what it opened and
 * unlinks <target>.part, so the directory holds either the old <target>, the
 * new one, or -- after a crash mid-copy -- a stray .part file no scan lists.
 *
 * Removing <dir>/<file>: UNLINK it; one that is not there fails
 * WASMOS_ERR_APPREG_NOT_INSTALLED.
 *
 * A file name -- the one a source ends in, or the one removed -- ends in
 * ".wap" and holds no '/' and no control character.
 *
 * A request unanswered for the stall limit given to appreg_job_tick fails the
 * job WASMOS_TIMEOUT; a filesystem request answered
 * WASMOS_ERR_FS_CLIENT_INFLIGHT (fs-manager's cap on this process's plain-IPC
 * requests in flight, docs/architecture/33-completion-ports.md, "Plain IPC") is
 * sent again after a pause, a bounded number of times. */

#include <stdint.h>

#include "wasmos/libsys.h"

typedef struct appreg_job appreg_job_t;

/* How a job ended. `trust` is the installed copy's APP_TRUST_* on a successful
 * install, 0 otherwise. Called from an intent's callback or from
 * appreg_job_tick, never from a start function; the job is idle again when it
 * runs, so the callback may start the next one. */
typedef void (*appreg_job_done_fn)(void* user, int32_t status, uint32_t trust);

/* A job record, idle; NULL when memory is short. */
appreg_job_t* appreg_job_create(void);

/* 1 while a job runs on `job`. */
int appreg_job_busy(const appreg_job_t* job);

/* Start installing the package at the absolute path `source` into `dir`
 * (absolute, no trailing '/') under the file name `source` ends in, which must
 * end in ".wap". `reply_endpoint` is the loop's endpoint the answers come back
 * to. Returns WASMOS_ERR_NONE when started, else the reason it could not start
 * (WASMOS_ERR_APPREG_BAD_REQUEST for a source that is no absolute path to a
 * .wap file or does not fit the buffer, WASMOS_NOMEM, WASMOS_PEER_GONE), and
 * then `done` is never called. */
int32_t appreg_job_install(appreg_job_t* job, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                           int32_t fs_endpoint, int32_t proc_endpoint, const char* dir,
                           const char* source, appreg_job_done_fn done, void* user);

/* Start removing the package file `file` (a file name ending in ".wap", no
 * '/') from `dir`. Returns and calls `done` like appreg_job_install. */
int32_t appreg_job_remove(appreg_job_t* job, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                          int32_t fs_endpoint, const char* dir, const char* file,
                          appreg_job_done_fn done, void* user);

/* Drive the job's timers at scheduler tick `now`: resend a request after an
 * FS_CLIENT_INFLIGHT pause, and fail a request unanswered for `stall_ticks`.
 * Does nothing for an idle job. */
void appreg_job_tick(appreg_job_t* job, int32_t now, int32_t stall_ticks);

#endif /* APPREG_INSTALL_H */

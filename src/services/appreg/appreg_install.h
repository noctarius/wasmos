#ifndef APPREG_INSTALL_H
#define APPREG_INSTALL_H

/* appreg_install.h - the app registry's changes to its install directory
 * (docs/architecture/23-cli-and-user-space.md, "App Registry"): installing a
 * package into it and removing one from it.
 *
 * A job is a chain of requests on the registry's event loop -- filesystem
 * requests of the libsys fs layer's callback form on the loop's fs channel
 * (wasmos/libsys.h, "The libsys fs layer"), and one PROC_IPC_APP_VERIFY intent
 * to the process manager -- never a blocking call. One job runs at a time per
 * appreg_job_t; it copies through a chunk of its own.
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
 * A request unanswered for the stall limit given to appreg_job_tick is
 * cancelled and fails the job WASMOS_TIMEOUT. */

#include <stdint.h>

#include "wasmos/libsys.h"

typedef struct appreg_job appreg_job_t;

/* How a job ended. `trust` is the installed copy's APP_TRUST_* on a successful
 * install, 0 otherwise. Called from the callback of one of the job's fs
 * requests (the libsys fs layer's callback form), from the callback of its
 * verify intent, or from appreg_job_tick, never from a start function; the job
 * is idle again when it runs, so the callback may start the next one. */
typedef void (*appreg_job_done_fn)(void* user, int32_t status, uint32_t trust);

/* A job record, idle; NULL when memory is short. */
appreg_job_t* appreg_job_create(void);

/* 1 while a job runs on `job`. */
int appreg_job_busy(const appreg_job_t* job);

/* Start installing the package at the absolute path `source` into `dir`
 * (absolute, no trailing '/') under the file name `source` ends in, which must
 * end in ".wap". `reply_endpoint` is the loop's endpoint the verify's answer
 * comes back to. Returns WASMOS_ERR_NONE when started, else the reason it could
 * not start (WASMOS_ERR_APPREG_BAD_REQUEST for a source that is no absolute
 * path to a .wap file or a path the fs layer refuses as malformed or too long,
 * WASMOS_NOMEM, or another refusal of the fs layer's send, such as
 * WASMOS_PEER_GONE), and then `done` is never called. */
int32_t appreg_job_install(appreg_job_t* job, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                           int32_t fs_endpoint, int32_t proc_endpoint, const char* dir,
                           const char* source, appreg_job_done_fn done, void* user);

/* Start removing the package file `file` (a file name ending in ".wap", no
 * '/') from `dir`. Returns and calls `done` like appreg_job_install. */
int32_t appreg_job_remove(appreg_job_t* job, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                          int32_t fs_endpoint, const char* dir, const char* file,
                          appreg_job_done_fn done, void* user);

/* Drive the job's timer at scheduler tick `now`: a request unanswered for
 * `stall_ticks` is cancelled and fails the job. Does nothing for an idle
 * job. */
void appreg_job_tick(appreg_job_t* job, int32_t now, int32_t stall_ticks);

#endif /* APPREG_INSTALL_H */

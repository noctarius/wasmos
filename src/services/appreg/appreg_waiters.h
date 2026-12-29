#ifndef APPREG_WAITERS_H
#define APPREG_WAITERS_H

/* appreg_waiters.h - the requests an app registry pass answers, and the
 * progress notices they get while they wait (docs/architecture/23-cli-and-
 * user-space.md, "App Registry"; APPREG_IPC_PROGRESS in abi/opcodes.yaml). */

#include <stdint.h>

#include "../../../abi/generated/c/wasmos_constants.h"

/* While a pass runs, each waiting requester is told it moved on at most this
 * often, in scheduler ticks. */
#define APPREG_PROGRESS_TICKS WASMOS_SCHED_TICK_HZ

/* A request a pass answers: a REFRESH, or an INSTALL or REMOVE once done. */
typedef struct {
    int32_t source;
    int32_t request_id;
    int32_t a2;    /* the answer's arg2: an INSTALL's APP_TRUST_*, else 0 */
    int is_change; /* an INSTALL or REMOVE, which succeeded already */
} appreg_waiter_t;

/* Waiters, in arrival order. Grows by doubling. */
typedef struct {
    appreg_waiter_t* items;
    uint32_t count, cap;
} appreg_waiters_t;

/* Append a waiter. WASMOS_ERR_NONE, or WASMOS_NOMEM with `w` unchanged. */
int32_t appreg_waiters_add(appreg_waiters_t* w, int32_t source, int32_t request_id, int32_t a2,
                           int is_change);

/* The running pass's progress. Its steps are the filesystem answers its scan
 * has taken (app_scan_steps, counted from the pass's start) and the packages it
 * has verified or given up on. */
typedef struct {
    uint32_t scan_base; /* app_scan_steps when the pass began */
    uint32_t verified;  /* packages verified or given up on */
    uint32_t told;      /* the steps the last notice carried */
    int32_t told_at;    /* the tick it went at, or the pass's start */
} appreg_progress_t;

/* A pass begins at tick `now`, with the scan record's app_scan_steps
 * `scan_steps`: nothing done and nothing told yet. */
void appreg_progress_start(appreg_progress_t* p, uint32_t scan_steps, int32_t now);

/* The pass verified, or gave up on, one more package. */
void appreg_progress_verified(appreg_progress_t* p);

/* The steps the pass has taken, given the scan record's app_scan_steps. Only
 * grows during one pass. */
uint32_t appreg_progress_steps(const appreg_progress_t* p, uint32_t scan_steps);

/* Once APPREG_PROGRESS_TICKS have passed since the last notice and the steps
 * have moved, send APPREG_IPC_PROGRESS from `endpoint` to every waiter of the
 * running pass (`this_pass`) and of the next (`next_pass`), which waits behind
 * it: request id 0, arg0 the waiter's request id, arg1 the running pass's
 * steps. A send that fails (a full queue) is dropped; the next notice carries
 * the newer count. Returns the notices sent. */
uint32_t appreg_progress_tick(appreg_progress_t* p, uint32_t scan_steps, int32_t now,
                              int32_t endpoint, const appreg_waiters_t* this_pass,
                              const appreg_waiters_t* next_pass);

#endif /* APPREG_WAITERS_H */

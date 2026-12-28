#ifndef WASMOS_PM_FS_ORPHANS_H
#define WASMOS_PM_FS_ORPHANS_H

#include <stdint.h>

#include "list.h"

/* fs-manager descriptors the process manager no longer wants but has not yet
 * seen closed.
 *
 * A path read (pm_path_job_t) that ends with a descriptor open, or gives up on
 * an OPEN still in flight, hands it here. The descriptor belongs to the PM's own
 * long-lived context, so one that is never closed stays allocated in fs-manager
 * for good, and enough of them exhaust the PM's descriptor slots: every later
 * spawn by path then fails.
 *
 * An orphan moves through three states:
 *   OPEN_PENDING   an OPEN was abandoned; its answer, if it carries an fd,
 *                  becomes a CLOSE_UNSENT orphan, and any other answer ends it.
 *   CLOSE_UNSENT   the CLOSE has not been sent yet: it waits for a free place
 *                  at the PM's send gate (pm_fs_send_gate.h), and the caller
 *                  sends it on a pass that finds one.
 *   CLOSE_PENDING  the CLOSE is in flight; any answer ends it. fs-manager
 *                  never paces the process manager, so no answer to it is
 *                  retryable (docs/architecture/33-completion-ports.md,
 *                  "Plain IPC"), and FS_BUSY is final.
 *
 * A CLOSE is sent once. It goes out as an owed message, which a full queue
 * never refuses; a send refused for another reason (fs-manager gone, no memory
 * for the record) ends the orphan (pm_fs_orphan_send_refused).
 *
 * Every orphan records the fs-manager endpoint it was opened against. A
 * descriptor lives in that fs-manager instance, so once the PM's filesystem
 * endpoint names another one, the orphan has nothing left to close and is
 * dropped.
 *
 * `orphans` is a list_t of pm_fs_orphan_t the caller initialises. Records are
 * reused once `in_use` drops, so no call here removes from the list and an
 * iteration in progress stays valid. The table has no locking: the PM touches
 * it only from its own context. */

typedef enum {
    PM_FS_ORPHAN_OPEN_PENDING = 1,
    PM_FS_ORPHAN_CLOSE_UNSENT = 2,
    PM_FS_ORPHAN_CLOSE_PENDING = 3,
} pm_fs_orphan_state_t;

typedef struct {
    uint8_t in_use;
    uint8_t state;        /* pm_fs_orphan_state_t */
    uint32_t fs_endpoint; /* the fs-manager endpoint the descriptor lives behind */
    uint32_t request_id;  /* of the abandoned OPEN, or the CLOSE in flight */
    int32_t fd;           /* -1 while OPEN_PENDING */
} pm_fs_orphan_t;

/* Records an OPEN sent as `request_id` whose answer nobody awaits any more.
 * Returns 0, or -1 when no record can be allocated (the descriptor, if the OPEN
 * produces one, then stays open). */
int pm_fs_orphan_open_abandoned(list_t* orphans, uint32_t fs_endpoint, uint32_t request_id);

/* Records `fd` as to be closed. Returns 0, or -1 for a negative fd or when no
 * record can be allocated. */
int pm_fs_orphan_close(list_t* orphans, uint32_t fs_endpoint, int32_t fd);

/* Returns an orphan whose CLOSE is still to be sent to `fs_endpoint`, or NULL.
 * Drops, on the way, every orphan recorded against another endpoint. */
pm_fs_orphan_t* pm_fs_orphan_next_unsent(list_t* orphans, uint32_t fs_endpoint);

/* Marks `orphan`'s CLOSE as sent under `request_id`. */
void pm_fs_orphan_sent(pm_fs_orphan_t* orphan, uint32_t request_id);

/* Ends `orphan`, whose CLOSE the send refused: it is not sent again. */
void pm_fs_orphan_send_refused(pm_fs_orphan_t* orphan);

/* Offers an answer (`type`, `arg0`) on the PM's filesystem reply endpoint.
 * Returns 1 when it answered an orphan's OPEN or CLOSE, else 0. */
int pm_fs_orphan_reply(list_t* orphans, uint32_t request_id, uint32_t type, int32_t arg0);

/* Orphans not yet ended, in any state. */
uint32_t pm_fs_orphans_live(list_t* orphans);

#endif

/* fs_manager_budget.h - the linear memory fs-manager spends on its clients'
 * channel windows
 *
 * fs-manager maps each client channel's SQ and CQ into its linear memory
 * (docs/architecture/33-completion-ports.md, "Memory budget"). Every window
 * counts against the module's max_memory (64 MiB, linker.metadata), shared
 * with the backend channels' windows and the heap, so the client windows get
 * a budget of their own, FSMGR_CHAN_WINDOW_BYTES: an open that would pass it
 * is refused WASMOS_NOMEM in on_open, before anything is mapped; the library
 * answers a placement it cannot make (WASMOS_ERR_LINMEM_NO_WINDOW) or a grant
 * the doorbell's quota refuses with WASMOS_NOMEM as well, after unmapping
 * what it placed. A channel's share is given back when its windows are
 * unmapped (the library's on_unmap), not at its drop: a closed channel whose
 * acknowledgement waits for a handle (a sysfs stream READ no writer feeds)
 * keeps both windows mapped until then. The budget sums window sizes,
 * not the arena's span: released windows leave holes, so a placement can still
 * fail below the budget, which is set under the space left by the backend
 * windows and the heap so that this is the exception.
 *
 * The result buffer is written, never mapped, and costs nothing here.
 *
 * Host-buildable: tests/unit/test_fs_manager_budget.c runs these callbacks as
 * a channel service's over the simulated kernel of chan_sim.c. */
#ifndef WASMOS_FS_MANAGER_BUDGET_H
#define WASMOS_FS_MANAGER_BUDGET_H

#include <stdint.h>

#include "wasmos/chan.h"

/* Client channel windows fs-manager maps at once (doc 33, D-f). */
#define FSMGR_CHAN_WINDOW_BYTES (24u * 1024u * 1024u)
/* The window granule: a window takes whole pages. */
#define FSMGR_CHAN_WINDOW_PAGE 4096u

/* What fs-manager accepts on a client channel (doc 33, "Memory budget"): at
 * most 40 KiB of windows a channel. */
#define FSMGR_CHAN_LIMIT_SQ_BYTES 16384u
#define FSMGR_CHAN_LIMIT_CQ_ENTRIES 64u
#define FSMGR_CHAN_LIMIT_INLINE_BYTES 256u
#define FSMGR_CHAN_LIMIT_MAX_REQUEST 4064u
#define FSMGR_CHAN_LIMIT_RESULT_BYTES (16u * 1024u * 1024u)
#define FSMGR_CHAN_LIMIT_CHANNELS 4u

typedef struct {
    uint64_t used; /* bytes of the windows of every channel accepted and not yet unmapped */
} fsmgr_budget_t;

/* The windows one channel maps: page_round(64 + sq_bytes) + page_round(64 +
 * cq_entries * (32 + inline_bytes)). */
uint64_t fsmgr_budget_window_cost(uint32_t sq_bytes, uint32_t cq_entries, uint32_t inline_bytes);

/* on_open's budget step for `chan`: 0 with its cost taken, or WASMOS_NOMEM
 * when the budget cannot hold it (nothing taken). */
int32_t fsmgr_budget_on_open(fsmgr_budget_t* b, const wasmos_sys_chan_svc_chan_t* chan);

/* on_unmap's: give the cost of `chan`, accepted by on_open, back. */
void fsmgr_budget_on_unmap(fsmgr_budget_t* b, const wasmos_sys_chan_svc_chan_t* chan);

#endif

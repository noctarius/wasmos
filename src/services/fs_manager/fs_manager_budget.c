/* fs_manager_budget.c - the linear memory fs-manager spends on its clients'
 * channel windows. See fs_manager_budget.h for the contract. */
#include "fs_manager_budget.h"

static uint64_t budget_page_round(uint64_t bytes) {
    return (bytes + FSMGR_CHAN_WINDOW_PAGE - 1u) / FSMGR_CHAN_WINDOW_PAGE * FSMGR_CHAN_WINDOW_PAGE;
}

uint64_t fsmgr_budget_window_cost(uint32_t sq_bytes, uint32_t cq_entries, uint32_t inline_bytes) {
    const uint64_t hdr = WASMOS_RINGBUF_HDR_BYTES;
    const uint64_t slot = (uint64_t)WASMOS_CHAN_COMPLETION_BYTES + inline_bytes;
    return budget_page_round(hdr + sq_bytes) + budget_page_round(hdr + (uint64_t)cq_entries * slot);
}

static uint64_t budget_cost_of(const wasmos_sys_chan_svc_chan_t* chan) {
    return fsmgr_budget_window_cost(chan->sq_bytes, chan->cq_entries, chan->inline_bytes);
}

int32_t fsmgr_budget_on_open(fsmgr_budget_t* b, const wasmos_sys_chan_svc_chan_t* chan) {
    const uint64_t cost = budget_cost_of(chan);
    if (b->used + cost > FSMGR_CHAN_WINDOW_BYTES) {
        return WASMOS_NOMEM;
    }
    b->used += cost;
    return 0;
}

void fsmgr_budget_on_unmap(fsmgr_budget_t* b, const wasmos_sys_chan_svc_chan_t* chan) {
    const uint64_t cost = budget_cost_of(chan);
    b->used = b->used >= cost ? b->used - cost : 0u;
}

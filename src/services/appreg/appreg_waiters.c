/* appreg_waiters.c - see appreg_waiters.h. */
#include "appreg_waiters.h"

#include <stdlib.h>

#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

int32_t appreg_waiters_add(appreg_waiters_t* w, int32_t source, int32_t request_id, int32_t a2,
                           int is_change) {
    if (w->count == w->cap) {
        const uint32_t cap = w->cap ? w->cap * 2u : 4u;
        appreg_waiter_t* items = (appreg_waiter_t*)realloc(w->items, (size_t)cap * sizeof(*items));
        if (!items)
            return WASMOS_NOMEM;
        w->items = items;
        w->cap = cap;
    }
    w->items[w->count++] = (appreg_waiter_t){
        .source = source, .request_id = request_id, .a2 = a2, .is_change = is_change};
    return WASMOS_ERR_NONE;
}

void appreg_progress_start(appreg_progress_t* p, uint32_t scan_steps, int32_t now) {
    p->scan_base = scan_steps;
    p->verified = 0;
    p->told = 0;
    p->told_at = now;
}

void appreg_progress_verified(appreg_progress_t* p) {
    p->verified++;
}

uint32_t appreg_progress_steps(const appreg_progress_t* p, uint32_t scan_steps) {
    return scan_steps - p->scan_base + p->verified;
}

/* Tell every waiter of `w` the running pass's `steps`. */
static uint32_t notify(const appreg_waiters_t* w, int32_t endpoint, uint32_t steps) {
    uint32_t sent = 0;
    for (uint32_t i = 0; w && i < w->count; ++i)
        if (wasmos_ipc_send(w->items[i].source,
                            endpoint,
                            APPREG_IPC_PROGRESS,
                            0,
                            w->items[i].request_id,
                            (int32_t)steps,
                            0,
                            0) == 0)
            sent++;
    return sent;
}

uint32_t appreg_progress_tick(appreg_progress_t* p, uint32_t scan_steps, int32_t now,
                              int32_t endpoint, const appreg_waiters_t* this_pass,
                              const appreg_waiters_t* next_pass) {
    const uint32_t waiting =
        (this_pass ? this_pass->count : 0u) + (next_pass ? next_pass->count : 0u);
    if (waiting == 0 || now - p->told_at < APPREG_PROGRESS_TICKS)
        return 0;
    const uint32_t steps = appreg_progress_steps(p, scan_steps);
    if (steps == p->told)
        return 0;
    p->told = steps;
    p->told_at = now;
    return notify(this_pass, endpoint, steps) + notify(next_pass, endpoint, steps);
}

/* net_stack_idle.c - net-stack's idle-wait arithmetic; contract in
 * net_stack_idle.h. */
#include "net_stack_idle.h"

#include "wasmos_driver_abi.h"

void net_stack_deadlines_init(net_stack_deadlines_t* d, uint32_t now) {
    d->now = now;
    d->earliest = 0u;
    d->have = 0u;
}

void net_stack_deadlines_add(net_stack_deadlines_t* d, uint32_t tick) {
    if (!d->have || (int32_t)(tick - d->now) < (int32_t)(d->earliest - d->now)) {
        d->earliest = tick;
        d->have = 1u;
    }
}

int net_stack_idle_plan(net_stack_idle_t* idle, uint32_t lwip_ms, const net_stack_deadlines_t* d,
                        uint32_t* out_ms) {
    const int32_t left = d->have ? (int32_t)(d->earliest - d->now) : 1;
    uint32_t ms;
    if (lwip_ms == 0u || left <= 0) {
        uint32_t shift;
        idle->due_turns++;
        if (idle->due_turns == 1u) {
            return 0;
        }
        shift = idle->due_turns - 2u;
        ms = shift >= 7u ? NET_STACK_IDLE_DUE_WAIT_MAX_MS : 1u << shift;
        *out_ms = ms < NET_STACK_IDLE_DUE_WAIT_MAX_MS ? ms : NET_STACK_IDLE_DUE_WAIT_MAX_MS;
        return 1;
    }
    idle->due_turns = 0u;
    ms = lwip_ms == NET_STACK_IDLE_NO_TIMER ? 0u : lwip_ms;
    if (d->have) {
        uint32_t until = (uint32_t)(((uint64_t)(uint32_t)left * 1000u + WASMOS_SCHED_TICK_HZ - 1u) /
                                    WASMOS_SCHED_TICK_HZ);
        if (ms == 0u || until < ms) {
            ms = until;
        }
    }
    *out_ms = ms;
    return 1;
}

void net_stack_backoff_note(net_stack_backoff_t* b, int owed, uint32_t now) {
    if (!owed) {
        b->delay = 0u;
        return;
    }
    if (b->delay == 0u) {
        b->delay = NET_STACK_BACKOFF_FIRST_TICKS;
        b->tick = now + b->delay;
        return;
    }
    if ((int32_t)(now - b->tick) >= 0) {
        b->delay = b->delay * 2u < NET_STACK_BACKOFF_MAX_TICKS ? b->delay * 2u
                                                               : NET_STACK_BACKOFF_MAX_TICKS;
        b->tick = now + b->delay;
    }
}

int net_stack_backoff_deadline(const net_stack_backoff_t* b, uint32_t* tick) {
    if (b->delay == 0u) {
        return 0;
    }
    *tick = b->tick;
    return 1;
}

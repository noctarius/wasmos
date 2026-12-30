/* chan_sim_driver_api.c - the process's wasmos_driver_api_t over chan_sim's
 * simulated kernel; contract in chan_sim_driver_api.h. */
#include "chan_sim_driver_api.h"

#include <string.h>

#include "wasmos_driver_abi.h"

kparty_t g_proc;
int g_stalls;
int g_waits;
uint32_t g_listen_eps[WASMOS_SYS_NATIVE_LOOP_SELECT_EPS];
uint32_t g_listen_count;
void (*g_step)(void);

static void* api_acquire(uint32_t kind, uint32_t size, uint32_t* out_id) {
    (void)kind;
    void* base = 0;
    uint32_t got = 0;
    return k_acquire(&g_proc, size, out_id, &base, &got) == 0 ? base : 0;
}

static int api_release(uint32_t id) {
    k_release(&g_proc, id);
    return 0;
}

static int api_borrow(uint32_t grantee_ep, uint32_t id, uint32_t flags) {
    return k_borrow(&g_proc, grantee_ep, id, flags);
}

static int api_unborrow(uint32_t borrow) {
    return k_unborrow(&g_proc, borrow);
}

static int api_lent_borrow_context(uint32_t id, uint32_t lender, uint32_t flags) {
    return k_lent_borrow(&g_proc, id, lender, flags);
}

static int api_borrow_size(uint32_t borrow) {
    return k_borrow_size(&g_proc, borrow);
}

static void* api_map_borrowed(uint32_t kind, uint32_t id, uint32_t borrow) {
    (void)kind;
    void* base = 0;
    return k_map(&g_proc, id, borrow, &base) == 0 ? base : 0;
}

static int api_unmap_borrowed(uint32_t borrow) {
    k_unmap(&g_proc, borrow);
    return 0;
}

static uint32_t api_borrowed_size(uint32_t borrow) {
    sborrow_t* b = sim_borrow(&g_sim, borrow);
    return b ? sim_buf(&g_sim, b->buffer)->size : 0u;
}

static int api_notification_create(uint32_t* out_ep) {
    *out_ep = (uint32_t)k_notification_create(&g_proc);
    return 0;
}

static int api_notify(uint32_t sender, uint32_t ep) {
    (void)sender;
    return k_notify(&g_proc, ep);
}

static int api_notification_take(uint32_t owner, uint32_t ep) {
    (void)owner;
    return k_take(&g_proc, ep);
}

static int api_notify_grant(uint32_t owner, uint32_t bell, uint32_t grantee_ep) {
    (void)owner;
    return k_grant(&g_proc, bell, grantee_ep);
}

static int api_notify_revoke(uint32_t owner, uint32_t bell, uint32_t ctx) {
    (void)owner;
    return k_revoke(&g_proc, bell, ctx);
}

static int api_peer_await(uint32_t caller, uint32_t waiter, uint32_t awaited) {
    (void)caller;
    return k_peer_await(&g_proc, waiter, awaited);
}

static int api_endpoint_owner(uint32_t ep, uint32_t* out_owner) {
    int32_t owner = k_endpoint_owner(&g_proc, ep);
    if (owner < 0) {
        return owner;
    }
    *out_owner = (uint32_t)owner;
    return 0;
}

static uint32_t api_ticks(void) {
    return g_sim.ticks;
}

static uint32_t api_current_pid(void) {
    return SIM_API_PROC_CTX;
}

static int api_send(uint32_t sender, uint32_t ep, const nd_ipc_message_t* m) {
    (void)sender;
    sep_t* e = sim_ep(&g_sim, ep);
    if (!e || !e->live) {
        return WASMOS_NOENT;
    }
    wasmos_sys_chan_msg_t sm = {m->type, m->source, m->arg0, m->arg1, m->arg2, m->arg3};
    sim_post(&g_sim, ep, sm);
    return 0;
}

/* driver_api ipc_recv: 0 delivered a message, 1 the endpoint is empty. A
 * kernel-owed message (a hangup) comes from no endpoint. */
static int api_recv(uint32_t receiver, uint32_t ep, nd_ipc_message_t* out) {
    (void)receiver;
    wasmos_sys_chan_msg_t m;
    if (!sim_take_msg(&g_sim, ep, &m)) {
        return 1;
    }
    memset(out, 0, sizeof(*out));
    out->type = m.type;
    out->source = m.type == WASMOS_IPC_HANGUP ? WASMOS_SYS_NATIVE_ENDPOINT_NONE : m.source;
    out->destination = ep;
    out->arg0 = m.arg0;
    out->arg1 = m.arg1;
    out->arg2 = m.arg2;
    out->arg3 = m.arg3;
    return 0;
}

static int api_select_listen(uint32_t owner, const uint32_t* eps, uint32_t count,
                             uint32_t* out_id) {
    (void)owner;
    g_listen_count = count;
    for (uint32_t i = 0; i < count && i < WASMOS_SYS_NATIVE_LOOP_SELECT_EPS; ++i) {
        g_listen_eps[i] = eps[i];
    }
    *out_id = 77u;
    return 0;
}

/* Whether a watched endpoint would end the wait: a queued message or a raised
 * notification. */
static int set_ready(uint32_t* out_ep) {
    for (uint32_t i = 0; i < g_listen_count; ++i) {
        sep_t* e = sim_ep(&g_sim, g_listen_eps[i]);
        if (e && (e->n > 0 || (e->notif && e->count > 0))) {
            *out_ep = g_listen_eps[i];
            return 1;
        }
    }
    return 0;
}

static int api_select_wait(uint32_t id, uint32_t owner, uint32_t* out_ep, uint32_t timeout_ms) {
    (void)id;
    (void)owner;
    g_waits++;
    if (g_step) {
        g_step();
    }
    if (set_ready(out_ep)) {
        return 0;
    }
    if (timeout_ms == 0u) {
        g_stalls++;
        return WASMOS_TIMEOUT;
    }
    g_sim.ticks += (uint32_t)(((uint64_t)timeout_ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
    if (g_step) {
        g_step();
    }
    return set_ready(out_ep) ? 0 : WASMOS_TIMEOUT;
}

static void api_select_destroy(uint32_t id, uint32_t owner) {
    (void)id;
    (void)owner;
}

wasmos_driver_api_t g_api;

void api_reset(void) {
    sim_clear();
    g_proc.s = &g_sim;
    g_proc.ctx = SIM_API_PROC_CTX;
    g_stalls = 0;
    g_waits = 0;
    g_listen_count = 0;
    g_step = 0;
    memset(&g_api, 0, sizeof(g_api));
    g_api.xfer_buffer_acquire = api_acquire;
    g_api.xfer_buffer_release = api_release;
    g_api.xfer_buffer_borrow = api_borrow;
    g_api.xfer_buffer_unborrow = api_unborrow;
    g_api.xfer_buffer_lent_borrow_context = api_lent_borrow_context;
    g_api.xfer_buffer_borrow_size = api_borrow_size;
    g_api.xfer_buffer_map_borrowed = api_map_borrowed;
    g_api.xfer_buffer_unmap_borrowed = api_unmap_borrowed;
    g_api.xfer_buffer_borrowed_size = api_borrowed_size;
    g_api.ipc_notification_create = api_notification_create;
    g_api.ipc_notify = api_notify;
    g_api.ipc_notification_take = api_notification_take;
    g_api.ipc_notify_grant = api_notify_grant;
    g_api.ipc_notify_revoke = api_notify_revoke;
    g_api.ipc_peer_await = api_peer_await;
    g_api.ipc_endpoint_owner = api_endpoint_owner;
    g_api.sched_ticks = api_ticks;
    g_api.sched_current_pid = api_current_pid;
    g_api.ipc_send = api_send;
    g_api.ipc_recv = api_recv;
    g_api.ipc_select_listen = api_select_listen;
    g_api.ipc_select_wait = api_select_wait;
    g_api.ipc_select_destroy = api_select_destroy;
}

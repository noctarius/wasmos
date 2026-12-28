/* chan_loop_host.c - the WASM host calls of one process over chan_sim.c's
 * simulated kernel; contract in chan_loop_host.h. */
#include "chan_loop_host.h"

#include <string.h>

#include "wasmos_driver_abi.h"

#define HOST_SETS 8
#define HOST_SET_EPS 8

kparty_t g_host_proc;
void (*g_host_step)(void);
int32_t (*g_host_send)(const wasmos_ipc_message_t* m);
int g_host_stalls;
int g_host_parks;

static struct {
    int live;
    int32_t eps[HOST_SET_EPS];
    int n;
} g_sets[HOST_SETS];

void host_reset(void) {
    sim_clear();
    g_host_proc.s = &g_sim;
    g_host_proc.ctx = HOST_PROC_CTX;
    g_host_step = 0;
    g_host_send = 0;
    g_host_stalls = 0;
    g_host_parks = 0;
    memset(g_sets, 0, sizeof(g_sets));
}

int32_t wasmos_sys_chan_client_init(wasmos_sys_chan_client_t* cl, uint32_t hangup_endpoint) {
    return wasmos_sys_chan_client_init_ops(cl, &g_kops, &g_host_proc, hangup_endpoint);
}

int32_t wasmos_sys_chan_service_init(wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_limits_t* limits,
                                     const wasmos_sys_chan_service_ops_t* ops, void* user) {
    return wasmos_sys_chan_service_init_ops(svc, &g_kops, &g_host_proc, limits, ops, user);
}

int32_t wasmos_ipc_create_endpoint(void) {
    return (int32_t)sim_ep_create(&g_sim, HOST_PROC_CTX, 0);
}

int32_t wasmos_ipc_select_create(void) {
    for (int i = 0; i < HOST_SETS; ++i) {
        if (!g_sets[i].live) {
            g_sets[i].live = 1;
            g_sets[i].n = 0;
            return i + 1;
        }
    }
    return WASMOS_FULL;
}

int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    if (sel <= 0 || sel > HOST_SETS || !g_sets[sel - 1].live) {
        return WASMOS_INVAL;
    }
    if (g_sets[sel - 1].n >= HOST_SET_EPS) {
        return WASMOS_FULL;
    }
    g_sets[sel - 1].eps[g_sets[sel - 1].n++] = endpoint;
    return 0;
}

int32_t wasmos_ipc_select_destroy(int32_t sel) {
    if (sel <= 0 || sel > HOST_SETS) {
        return WASMOS_INVAL;
    }
    g_sets[sel - 1].live = 0;
    return 0;
}

static void host_msg(wasmos_ipc_message_t* out, const wasmos_sys_chan_msg_t* m, int32_t ep) {
    memset(out, 0, sizeof(*out));
    out->type = (int32_t)m->type;
    /* A kernel-owed message (a hangup) comes from no endpoint
     * (IPC_ENDPOINT_NONE). */
    out->source = m->type == WASMOS_IPC_HANGUP ? -1 : (int32_t)m->source;
    out->destination = ep;
    out->arg0 = (int32_t)m->arg0;
    out->arg1 = (int32_t)m->arg1;
    out->arg2 = (int32_t)m->arg2;
    out->arg3 = (int32_t)m->arg3;
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    wasmos_sys_chan_msg_t m;
    if (!sim_take_msg(&g_sim, (uint32_t)endpoint, &m)) {
        return 0;
    }
    host_msg(out, &m, endpoint);
    return 1;
}

int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    return k_take(&g_host_proc, (uint32_t)endpoint);
}

int32_t wasmos_sched_ticks(void) {
    return (int32_t)g_sim.ticks;
}

/* Whether anything in set `sel` would end a park: a queued message or a
 * raised notification. */
static int host_set_ready(int32_t sel) {
    for (int i = 0; i < g_sets[sel - 1].n; ++i) {
        sep_t* e = sim_ep(&g_sim, (uint32_t)g_sets[sel - 1].eps[i]);
        if (e && (e->n > 0 || (e->notif && e->count > 0))) {
            return 1;
        }
    }
    return 0;
}

int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    if (sel <= 0 || sel > HOST_SETS || !g_sets[sel - 1].live) {
        return WASMOS_INVAL;
    }
    g_host_parks++;
    if (g_host_step) {
        g_host_step();
    }
    if (!host_set_ready(sel)) {
        if (timeout_ms <= 0) {
            g_host_stalls++;
            return HOST_NOTHING_WILL_COME;
        }
        g_sim.ticks +=
            (uint32_t)(((uint64_t)(uint32_t)timeout_ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
        if (g_host_step) {
            g_host_step();
        }
        if (!host_set_ready(sel)) {
            return WASMOS_TIMEOUT;
        }
    }
    int32_t rc = wasmos_ipc_try_recv_messages(endpoint, out, len);
    return rc > 0 ? rc : 0;
}

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    wasmos_ipc_message_t m = {type, request_id, a0, a1, a2, a3, src, dest};
    if (g_host_send) {
        int32_t rc = g_host_send(&m);
        if (rc != 1) {
            return rc;
        }
    }
    sep_t* e = sim_ep(&g_sim, (uint32_t)dest);
    if (!e || !e->live) {
        return WASMOS_NOENT;
    }
    wasmos_sys_chan_msg_t sm = {(uint32_t)type,
                                (uint32_t)src,
                                (uint32_t)a0,
                                (uint32_t)a1,
                                (uint32_t)a2,
                                (uint32_t)a3};
    sim_post(&g_sim, (uint32_t)dest, sm);
    return 0;
}

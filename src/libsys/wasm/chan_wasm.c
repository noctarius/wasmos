/* chan_wasm.c - the completion-channel library's WASM glue: the kernel ops over
 * the wasmos host calls, the loop-less initialisers, and the loop form (futures
 * on the libsys event loop). Contract in wasmos/libsys.h ("completion
 * channels") and wasmos/chan.h; design in
 * docs/architecture/33-completion-ports.md, "Futures and the Library". */
#include "wasmos/libsys.h"

/* --- kernel ops over the host calls --- */

static int32_t cw_acquire(void* k, uint32_t size, uint32_t* out_id, void** out_base,
                          uint32_t* out_size) {
    (void)k;
    int32_t id = wasmos_xfer_buffer_acquire((int32_t)size);
    if (id < 0) {
        return id;
    }
    int32_t off = wasmos_xfer_buffer_map(id);
    if (off < 0) {
        (void)wasmos_xfer_buffer_release(id);
        return off;
    }
    /* The kernel rounds an acquire up to whole pages (abi/hostcalls.yaml,
     * xfer_buffer_acquire). */
    uint32_t real = (size + 4095u) & ~4095u;
    void* base = (void*)(uintptr_t)(uint32_t)off;
    memset(base, 0, real);
    *out_id = (uint32_t)id;
    *out_base = base;
    *out_size = real;
    return 0;
}

static void cw_release(void* k, uint32_t buffer_id) {
    (void)k;
    /* The owner's release detaches its window and revokes every borrow. */
    (void)wasmos_xfer_buffer_release((int32_t)buffer_id);
}

static int32_t cw_borrow(void* k, uint32_t grantee_ep, uint32_t buffer_id, uint32_t flags) {
    (void)k;
    return wasmos_xfer_buffer_borrow((int32_t)grantee_ep, (int32_t)buffer_id, (int32_t)flags);
}

static int32_t cw_reborrow(void* k, uint32_t upstream, uint32_t grantee_ep, uint32_t flags) {
    (void)k;
    return wasmos_xfer_buffer_reborrow((int32_t)grantee_ep, (int32_t)upstream, (int32_t)flags);
}

static int32_t cw_unborrow(void* k, uint32_t borrow_id) {
    (void)k;
    return wasmos_xfer_buffer_unborrow((int32_t)borrow_id);
}

static int32_t cw_lent_borrow(void* k, uint32_t buffer_id, uint32_t lender, uint32_t flags) {
    (void)k;
    return wasmos_xfer_buffer_lent_borrow((int32_t)buffer_id, (int32_t)lender, (int32_t)flags);
}

static int32_t cw_borrow_size(void* k, uint32_t borrow_id) {
    (void)k;
    return wasmos_xfer_buffer_borrow_size((int32_t)borrow_id);
}

static int32_t cw_map_borrowed(void* k, uint32_t buffer_id, uint32_t borrow_id, void** out_base) {
    (void)k;
    (void)buffer_id;
    int32_t off = wasmos_xfer_buffer_map_borrow(
        (int32_t)borrow_id, (int32_t)(WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE));
    if (off < 0) {
        return off;
    }
    *out_base = (void*)(uintptr_t)(uint32_t)off;
    return 0;
}

static void cw_unmap_borrowed(void* k, uint32_t borrow_id) {
    (void)k;
    (void)wasmos_xfer_buffer_unmap_borrow((int32_t)borrow_id);
}

/* The kernel finds the caller's right to the object itself, as owner or as
 * borrower, so the borrow id is not passed. */
static int32_t cw_read(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off, void* dst,
                       uint32_t n) {
    (void)k;
    (void)borrow_id;
    return wasmos_xfer_buffer_read((int32_t)buffer_id, dst, (int32_t)n, (int32_t)off);
}

static int32_t cw_write(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off,
                        const void* src, uint32_t n) {
    (void)k;
    (void)borrow_id;
    return wasmos_xfer_buffer_write((int32_t)buffer_id, src, (int32_t)n, (int32_t)off);
}

static int32_t cw_notification_create(void* k) {
    (void)k;
    uint32_t ep = 0;
    int32_t rc = wasmos_ipc_notification_create(&ep);
    return rc < 0 ? rc : (int32_t)ep;
}

static int32_t cw_notify(void* k, uint32_t endpoint) {
    (void)k;
    return wasmos_ipc_notify((int32_t)endpoint);
}

static int32_t cw_take(void* k, uint32_t endpoint) {
    (void)k;
    return wasmos_ipc_notification_take((int32_t)endpoint);
}

static int32_t cw_grant(void* k, uint32_t bell, uint32_t grantee_ep) {
    (void)k;
    return wasmos_ipc_notify_grant((int32_t)bell, (int32_t)grantee_ep);
}

static int32_t cw_revoke(void* k, uint32_t bell, uint32_t context) {
    (void)k;
    return wasmos_ipc_notify_revoke((int32_t)bell, (int32_t)context);
}

static int32_t cw_peer_await(void* k, uint32_t waiter, uint32_t awaited) {
    (void)k;
    return wasmos_ipc_peer_await((int32_t)waiter, (int32_t)awaited);
}

static int32_t cw_endpoint_owner(void* k, uint32_t endpoint) {
    (void)k;
    return wasmos_ipc_endpoint_owner((int32_t)endpoint);
}

static uint32_t cw_ticks(void* k) {
    (void)k;
    return (uint32_t)wasmos_sched_ticks();
}

const wasmos_sys_chan_kops_t wasmos_sys_chan_kops_wasm = {
    cw_acquire,        cw_release,        cw_borrow,      cw_reborrow,
    cw_unborrow,       cw_lent_borrow,    cw_borrow_size, cw_map_borrowed,
    cw_unmap_borrowed, cw_read,           cw_write,       cw_notification_create,
    cw_notify,         cw_take,           cw_grant,       cw_revoke,
    cw_peer_await,     cw_endpoint_owner, cw_ticks,
};

int32_t wasmos_sys_chan_client_init(wasmos_sys_chan_client_t* cl, uint32_t hangup_endpoint) {
    return wasmos_sys_chan_client_init_ops(cl, &wasmos_sys_chan_kops_wasm, 0, hangup_endpoint);
}

int32_t wasmos_sys_chan_service_init(wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_limits_t* limits,
                                     const wasmos_sys_chan_service_ops_t* ops, void* user) {
    return wasmos_sys_chan_service_init_ops(svc, &wasmos_sys_chan_kops_wasm, 0, limits, ops, user);
}

/* --- loop form --- */

static void cw_msg(wasmos_sys_chan_msg_t* out, const wasmos_ipc_message_t* msg) {
    out->type = (uint32_t)msg->type;
    out->source = (uint32_t)msg->source;
    out->arg0 = (uint32_t)msg->arg0;
    out->arg1 = (uint32_t)msg->arg1;
    out->arg2 = (uint32_t)msg->arg2;
    out->arg3 = (uint32_t)msg->arg3;
}

/* The process's one loop-form client, bound to the loop of its first open: its
 * doorbell in a slot of that loop, its hangups from a hangup hook, and a
 * pre-park hook that flushes and admits. */
static struct {
    wasmos_sys_event_loop_t* loop;
    wasmos_sys_chan_client_t cl;
    wasmos_sys_hangup_hook_t hangup;
    wasmos_sys_park_hook_t park;
    wasmos_sys_timer_t deadline; /* armed at the core's earliest deadline */
} g_cw_client;

static void cw_client_poll(void* user) {
    wasmos_sys_chan_client_poll((wasmos_sys_chan_client_t*)user);
}

static void cw_deadline_expired(void* user);

/* Keep the loop timer at the core's earliest deadline (open, close or
 * request), so the poll that expires it runs then. Called after every call
 * that can add a deadline and after each expiry; a deadline that went away
 * early leaves at most one spurious poll. */
static void cw_client_arm(void) {
    uint32_t tick = 0;
    if (!g_cw_client.loop) {
        return;
    }
    if (!wasmos_sys_chan_client_next_deadline(&g_cw_client.cl, &tick)) {
        wasmos_sys_event_loop_cancel_timer(g_cw_client.loop, &g_cw_client.deadline);
        return;
    }
    uint32_t left = tick - g_cw_client.cl.kops->ticks(g_cw_client.cl.k);
    uint32_t ms = (int32_t)left <= 0
                      ? 0u
                      : (uint32_t)(((uint64_t)left * 1000u + WASMOS_SCHED_TICK_HZ - 1u) /
                                   WASMOS_SCHED_TICK_HZ);
    if (ms > 0x7FFFFFFFu) {
        ms = 0x7FFFFFFFu;
    }
    (void)wasmos_sys_event_loop_add_timer(
        g_cw_client.loop, &g_cw_client.deadline, (int32_t)ms, cw_deadline_expired, 0);
}

static void cw_deadline_expired(void* user) {
    (void)user;
    wasmos_sys_chan_client_poll(&g_cw_client.cl);
    cw_client_arm();
}

static void cw_client_hangup(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_chan_msg_t m;
    cw_msg(&m, msg);
    (void)wasmos_sys_chan_client_on_message((wasmos_sys_chan_client_t*)user, &m);
}

static int32_t cw_client_bind(wasmos_sys_event_loop_t* loop) {
    if (g_cw_client.loop) {
        return g_cw_client.loop == loop ? 0 : WASMOS_INVAL;
    }
    int32_t rc = wasmos_sys_chan_client_init(&g_cw_client.cl, (uint32_t)loop->receiver_endpoint);
    if (rc != 0) {
        return rc;
    }
    rc = wasmos_sys_event_loop_add_doorbell(
        loop, (int32_t)g_cw_client.cl.doorbell, cw_client_poll, &g_cw_client.cl);
    if (rc != 0) {
        return rc;
    }
    g_cw_client.hangup.on_hangup = cw_client_hangup;
    g_cw_client.hangup.user = &g_cw_client.cl;
    g_cw_client.park.on_park = cw_client_poll;
    g_cw_client.park.user = &g_cw_client.cl;
    (void)wasmos_sys_event_loop_add_hangup_hook(loop, &g_cw_client.hangup);
    (void)wasmos_sys_event_loop_add_park_hook(loop, &g_cw_client.park);
    g_cw_client.loop = loop;
    return 0;
}

static void cw_settle_status(void* user, int32_t status) {
    wasmos_sys_chan_wait_t* wait = user;
    if (status == 0) {
        (void)wasmos_promise_resolve(&wait->promise, 0);
    } else {
        (void)wasmos_promise_reject(&wait->promise, status < 0 ? status : WASMOS_ERR_CHAN_PROTOCOL);
    }
}

static void cw_settle_call(void* user, wasmos_sys_chan_op_t* op) {
    wasmos_sys_chan_call_t* call = user;
    if (op->status == 0) {
        (void)wasmos_promise_resolve(&call->promise, (uintptr_t)op);
    } else {
        (void)wasmos_promise_reject(&call->promise, op->status);
    }
}

static wasmos_future_t* cw_wait_start(wasmos_sys_chan_wait_t* wait) {
    wasmos_future_init(&wait->future, &wait->promise);
    return &wait->future;
}

wasmos_future_t* wasmos_sys_chan_open(wasmos_sys_event_loop_t* loop, wasmos_sys_chan_t* chan,
                                      wasmos_sys_chan_wait_t* wait, uint32_t service_endpoint,
                                      uint32_t protocol, const wasmos_sys_chan_params_t* params,
                                      int32_t timeout_ms) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cw_wait_start(wait);
    int32_t rc = loop && chan ? cw_client_bind(loop) : WASMOS_INVAL;
    if (rc == 0) {
        rc = wasmos_sys_chan_open_cb(&g_cw_client.cl,
                                     chan,
                                     service_endpoint,
                                     protocol,
                                     params,
                                     timeout_ms,
                                     cw_settle_status,
                                     wait);
    }
    if (rc != 0) {
        (void)wasmos_promise_reject(&wait->promise, rc);
    } else {
        cw_client_arm();
    }
    return future;
}

wasmos_future_t* wasmos_sys_chan_submit(wasmos_sys_chan_t* chan, wasmos_sys_chan_call_t* call,
                                        uint32_t opcode, const void* payload, uint32_t length,
                                        uint32_t result_max, int32_t timeout_ms, uint32_t flags) {
    if (!call) {
        return 0;
    }
    wasmos_future_init(&call->future, &call->promise);
    int32_t rc = wasmos_sys_chan_submit_cb(chan,
                                           &call->op,
                                           opcode,
                                           payload,
                                           length,
                                           result_max,
                                           timeout_ms,
                                           flags,
                                           cw_settle_call,
                                           call);
    if (rc != 0) {
        (void)wasmos_promise_reject(&call->promise, rc);
    } else if (timeout_ms > 0) {
        cw_client_arm();
    }
    return &call->future;
}

wasmos_future_t* wasmos_sys_chan_submit_to(wasmos_sys_chan_t* chan, wasmos_sys_chan_call_t* call,
                                           uint32_t opcode, const void* payload, uint32_t length,
                                           const wasmos_sys_chan_target_t* target,
                                           int32_t timeout_ms, uint32_t flags) {
    if (!call) {
        return 0;
    }
    wasmos_future_init(&call->future, &call->promise);
    int32_t rc = wasmos_sys_chan_submit_to_cb(
        chan, &call->op, opcode, payload, length, target, timeout_ms, flags, cw_settle_call, call);
    if (rc != 0) {
        (void)wasmos_promise_reject(&call->promise, rc);
    } else if (timeout_ms > 0) {
        cw_client_arm();
    }
    return &call->future;
}

wasmos_future_t* wasmos_sys_chan_close(wasmos_sys_chan_t* chan, wasmos_sys_chan_wait_t* wait,
                                       int32_t timeout_ms) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cw_wait_start(wait);
    int32_t rc = wasmos_sys_chan_close_cb(chan, timeout_ms, cw_settle_status, wait);
    if (rc != 0) {
        (void)wasmos_promise_reject(&wait->promise, rc);
    } else if (timeout_ms > 0) {
        cw_client_arm();
    }
    return future;
}

wasmos_future_t* wasmos_sys_chan_detach_buffer(wasmos_sys_chan_t* chan, uint32_t buffer_id,
                                               wasmos_sys_chan_wait_t* wait) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cw_wait_start(wait);
    int32_t rc = wasmos_sys_chan_detach_cb(chan, buffer_id, cw_settle_status, wait);
    if (rc != 0) {
        (void)wasmos_promise_reject(&wait->promise, rc);
    }
    return future;
}

/* The process's one loop-form service: its doorbell in a slot, its offers
 * from a type handler, its hangups from a hangup hook, and a pre-park hook
 * that publishes completions made between scans. */
static struct {
    wasmos_sys_event_loop_t* loop;
    wasmos_sys_chan_service_t* svc;
    wasmos_sys_hangup_hook_t hangup;
    wasmos_sys_park_hook_t park;
} g_cw_service;

static void cw_service_poll(void* user) {
    wasmos_sys_chan_service_poll((wasmos_sys_chan_service_t*)user);
}

static void cw_service_flush(void* user) {
    wasmos_sys_chan_service_flush((wasmos_sys_chan_service_t*)user);
}

static void cw_service_message(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_chan_msg_t m;
    cw_msg(&m, msg);
    (void)wasmos_sys_chan_service_on_message((wasmos_sys_chan_service_t*)user, &m);
}

int32_t wasmos_sys_chan_serve(wasmos_sys_event_loop_t* loop, wasmos_sys_chan_service_t* svc,
                              const wasmos_sys_chan_limits_t* limits,
                              const wasmos_sys_chan_service_ops_t* ops, void* user) {
    if (!loop || !svc || !ops) {
        return WASMOS_INVAL;
    }
    if (g_cw_service.loop) {
        return WASMOS_FULL;
    }
    int32_t rc = wasmos_sys_chan_service_init(svc, limits, ops, user);
    if (rc != 0) {
        return rc;
    }
    rc = wasmos_sys_event_loop_add_doorbell(loop, (int32_t)svc->doorbell, cw_service_poll, svc);
    if (rc != 0) {
        return rc;
    }
    rc = wasmos_sys_event_register(loop, WASMOS_IPC_BORROW_OFFER, cw_service_message, svc);
    if (rc != 0) {
        return rc;
    }
    g_cw_service.hangup.on_hangup = cw_service_message;
    g_cw_service.hangup.user = svc;
    g_cw_service.park.on_park = cw_service_flush;
    g_cw_service.park.user = svc;
    (void)wasmos_sys_event_loop_add_hangup_hook(loop, &g_cw_service.hangup);
    (void)wasmos_sys_event_loop_add_park_hook(loop, &g_cw_service.park);
    g_cw_service.loop = loop;
    g_cw_service.svc = svc;
    return 0;
}

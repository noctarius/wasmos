/* chan_native.c - the completion-channel library's native glue: the kernel ops
 * over the native driver API, the loop-less initialisers, and the loop form
 * (futures on the native event loop). Contract in wasmos/libsys_native.h
 * ("completion channels") and wasmos/chan.h; design in
 * docs/architecture/33-completion-ports.md, "Futures and the Library".
 *
 * A native module that uses it compiles this file and
 * src/libsys/common/chan.c, and heap_native.c for the core's allocations. */
#include "wasmos/libsys_native.h"

#include <stdlib.h>

/* `k` of every op is the module's driver API. */
#define CN_API(k) ((wasmos_driver_api_t*)(k))

static int32_t cn_acquire(void* k, uint32_t size, uint32_t* out_id, void** out_base,
                          uint32_t* out_size) {
    uint32_t id = 0;
    void* base = CN_API(k)->xfer_buffer_acquire(ND_BUFFER_KIND_XFER, size, &id);
    if (!base) {
        return WASMOS_NOMEM;
    }
    __builtin_memset(base, 0, size);
    *out_id = id;
    *out_base = base;
    *out_size = size;
    return 0;
}

static void cn_release(void* k, uint32_t buffer_id) {
    (void)CN_API(k)->xfer_buffer_release(buffer_id);
}

static int32_t cn_borrow(void* k, uint32_t grantee_ep, uint32_t buffer_id, uint32_t flags) {
    return CN_API(k)->xfer_buffer_borrow(grantee_ep, buffer_id, flags);
}

/* TODO(#1104): the native driver API has no reborrow hook, so a native client cannot
 * forward a buffer it holds as a borrower (wasmos_sys_chan_attach_lent, or a
 * target with upstream_borrow); such a submission fails WASMOS_UNSUPPORTED. */
static int32_t cn_reborrow(void* k, uint32_t upstream, uint32_t grantee_ep, uint32_t flags) {
    (void)k;
    (void)upstream;
    (void)grantee_ep;
    (void)flags;
    return WASMOS_UNSUPPORTED;
}

static int32_t cn_unborrow(void* k, uint32_t borrow_id) {
    return CN_API(k)->xfer_buffer_unborrow(borrow_id);
}

static int32_t cn_lent_borrow(void* k, uint32_t buffer_id, uint32_t lender, uint32_t flags) {
    return CN_API(k)->xfer_buffer_lent_borrow_context(buffer_id, lender, flags);
}

static int32_t cn_borrow_size(void* k, uint32_t borrow_id) {
    return CN_API(k)->xfer_buffer_borrow_size(borrow_id);
}

static int32_t cn_map_borrowed(void* k, uint32_t buffer_id, uint32_t borrow_id, void** out_base) {
    void* base = CN_API(k)->xfer_buffer_map_borrowed(ND_BUFFER_KIND_XFER, buffer_id, borrow_id);
    if (!base) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    *out_base = base;
    return 0;
}

static void cn_unmap_borrowed(void* k, uint32_t borrow_id) {
    (void)CN_API(k)->xfer_buffer_unmap_borrowed(borrow_id);
}

/* A copy through a borrow the library does not keep mapped (the open
 * descriptor, a result slice, an attached range): map it for the copy,
 * bounded by the mapping's size, and unmap it.
 * TODO(#1104): the native driver API has no copy into an object the caller OWNS by
 * id, so an INLINE result bound for an owned attached range (submit_to with a
 * capacity at most inline_bytes) fails WASMOS_UNSUPPORTED on native. Mapping the
 * whole object per copy also fails ALREADY_MAPPED where the caller holds a
 * mapping of the borrow, and reserves the object's size for every SLICE
 * completion. */
static int32_t cn_copy(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off, void* mem,
                       uint32_t n, int to_buffer) {
    if (n == 0u) {
        return 0;
    }
    if (borrow_id == 0u) {
        return WASMOS_UNSUPPORTED;
    }
    wasmos_driver_api_t* api = CN_API(k);
    uint8_t* base = api->xfer_buffer_map_borrowed(ND_BUFFER_KIND_XFER, buffer_id, borrow_id);
    if (!base) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    int32_t rc = 0;
    uint32_t size = api->xfer_buffer_borrowed_size(borrow_id);
    if ((uint64_t)off + n > size) {
        rc = WASMOS_ERR_XFER_BUFFER_RANGE;
    } else if (to_buffer) {
        __builtin_memcpy(base + off, mem, n);
    } else {
        __builtin_memcpy(mem, base + off, n);
    }
    (void)api->xfer_buffer_unmap_borrowed(borrow_id);
    return rc;
}

static int32_t cn_read(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off, void* dst,
                       uint32_t n) {
    return cn_copy(k, buffer_id, borrow_id, off, dst, n, 0);
}

static int32_t cn_write(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off,
                        const void* src, uint32_t n) {
    return cn_copy(k, buffer_id, borrow_id, off, (void*)(uintptr_t)src, n, 1);
}

static int32_t cn_notification_create(void* k) {
    uint32_t ep = 0;
    int rc = CN_API(k)->ipc_notification_create(&ep);
    return rc < 0 ? rc : (int32_t)ep;
}

static int32_t cn_notify(void* k, uint32_t endpoint) {
    wasmos_driver_api_t* api = CN_API(k);
    return api->ipc_notify(api->sched_current_pid(), endpoint);
}

static int32_t cn_take(void* k, uint32_t endpoint) {
    wasmos_driver_api_t* api = CN_API(k);
    return api->ipc_notification_take(api->sched_current_pid(), endpoint);
}

static int32_t cn_grant(void* k, uint32_t bell, uint32_t grantee_ep) {
    wasmos_driver_api_t* api = CN_API(k);
    return api->ipc_notify_grant(api->sched_current_pid(), bell, grantee_ep);
}

static int32_t cn_revoke(void* k, uint32_t bell, uint32_t context) {
    wasmos_driver_api_t* api = CN_API(k);
    return api->ipc_notify_revoke(api->sched_current_pid(), bell, context);
}

static int32_t cn_peer_await(void* k, uint32_t waiter, uint32_t awaited) {
    wasmos_driver_api_t* api = CN_API(k);
    return api->ipc_peer_await(api->sched_current_pid(), waiter, awaited);
}

static int32_t cn_endpoint_owner(void* k, uint32_t endpoint) {
    uint32_t owner = 0;
    int rc = CN_API(k)->ipc_endpoint_owner(endpoint, &owner);
    return rc < 0 ? rc : (int32_t)owner;
}

static uint32_t cn_ticks(void* k) {
    return CN_API(k)->sched_ticks();
}

const wasmos_sys_chan_kops_t wasmos_sys_chan_kops_native = {
    cn_acquire,        cn_release,        cn_borrow,      cn_reborrow,
    cn_unborrow,       cn_lent_borrow,    cn_borrow_size, cn_map_borrowed,
    cn_unmap_borrowed, cn_read,           cn_write,       cn_notification_create,
    cn_notify,         cn_take,           cn_grant,       cn_revoke,
    cn_peer_await,     cn_endpoint_owner, cn_ticks,
};

int32_t wasmos_sys_native_chan_client_init(wasmos_sys_chan_client_t* cl, wasmos_driver_api_t* api,
                                           uint32_t hangup_endpoint) {
    if (!api) {
        return WASMOS_INVAL;
    }
    return wasmos_sys_chan_client_init_ops(cl, &wasmos_sys_chan_kops_native, api, hangup_endpoint);
}

int32_t wasmos_sys_native_chan_service_init(wasmos_sys_chan_service_t* svc,
                                            wasmos_driver_api_t* api,
                                            const wasmos_sys_chan_limits_t* limits,
                                            const wasmos_sys_chan_service_ops_t* ops, void* user) {
    if (!api) {
        return WASMOS_INVAL;
    }
    return wasmos_sys_chan_service_init_ops(
        svc, &wasmos_sys_chan_kops_native, api, limits, ops, user);
}

/* --- loop form --- */

static void cn_msg(wasmos_sys_chan_msg_t* out, const nd_ipc_message_t* msg) {
    out->type = msg->type;
    out->source = msg->source;
    out->arg0 = msg->arg0;
    out->arg1 = msg->arg1;
    out->arg2 = msg->arg2;
    out->arg3 = msg->arg3;
}

/* A loop-form client: one per native event loop that opens a channel, as in
 * the WASM glue (chan_loop_wasm.c), so each loop's futures are settled only
 * by its own client. `bound` says the doorbell and both hooks were put on
 * the loop; a client whose doorbell the loop refused stays unbound, and the
 * next call on that loop tries again with the same core. Clients live as long
 * as the module. The loop's own tables are the truth of the binding: a loop
 * re-initialised in place (wasmos_sys_native_event_loop_init clears its
 * doorbell slots, timers and hooks) or a new loop at a freed loop's address no
 * longer holds the doorbell, and cn_client_rebind finds that before the
 * client is used. */
typedef struct cn_client {
    struct cn_client* next;
    wasmos_sys_native_event_loop_t* loop;
    wasmos_sys_chan_client_t cl;
    wasmos_sys_native_hangup_hook_t hangup;
    wasmos_sys_native_park_hook_t park;
    wasmos_sys_native_timer_t deadline; /* armed at the core's earliest deadline */
    uint8_t bound;
} cn_client_t;

static cn_client_t* g_cn_clients;

/* The loop-form client whose core is `cl`, or NULL for a core of the
 * loop-less form, whose owner drives its deadlines itself. */
static cn_client_t* cn_client_of(const wasmos_sys_chan_client_t* cl) {
    cn_client_t* c = g_cn_clients;
    while (c && &c->cl != cl) {
        c = c->next;
    }
    return c;
}

static void cn_client_poll(void* user) {
    wasmos_sys_chan_client_poll((wasmos_sys_chan_client_t*)user);
}

/* The pre-park hook: publish every channel's stored submissions and consumed
 * CQ reads, so nothing the client waits for is still unsent when it parks
 * (docs/architecture/33-completion-ports.md, "Batched submission"). It never
 * takes the doorbell: a ring that came before the park keeps the doorbell
 * raised, which ends the park at once, and the doorbell slot's poll after the
 * park consumes what it announced. */
static void cn_client_flush(void* user) {
    wasmos_sys_chan_client_t* cl = user;
    for (wasmos_sys_chan_t* chan = cl->chans; chan; chan = chan->next) {
        wasmos_sys_chan_flush(chan);
    }
}

static void cn_deadline_expired(void* user);

/* Keep `c`'s loop timer at its core's earliest deadline (open, close or
 * request), so the poll that expires it runs then. Called after every call
 * that can add a deadline and after each expiry; a deadline that went away
 * early leaves at most one spurious poll. */
static void cn_client_arm(cn_client_t* c) {
    uint32_t tick = 0;
    if (!c) {
        return;
    }
    if (!wasmos_sys_chan_client_next_deadline(&c->cl, &tick)) {
        wasmos_sys_native_event_loop_cancel_timer(c->loop, &c->deadline);
        return;
    }
    uint32_t left = tick - c->cl.kops->ticks(c->cl.k);
    uint32_t ms = (int32_t)left <= 0
                      ? 0u
                      : (uint32_t)(((uint64_t)left * 1000u + WASMOS_SCHED_TICK_HZ - 1u) /
                                   WASMOS_SCHED_TICK_HZ);
    if (ms > 0x7FFFFFFFu) {
        ms = 0x7FFFFFFFu;
    }
    (void)wasmos_sys_native_event_loop_add_timer(c->loop, &c->deadline, ms, cn_deadline_expired, c);
}

static void cn_deadline_expired(void* user) {
    cn_client_t* c = user;
    wasmos_sys_chan_client_poll(&c->cl);
    cn_client_arm(c);
}

static void cn_client_hangup(void* user, const nd_ipc_message_t* msg) {
    wasmos_sys_chan_msg_t m;
    cn_msg(&m, msg);
    (void)wasmos_sys_chan_client_on_message((wasmos_sys_chan_client_t*)user, &m);
}

/* Whether `c`'s doorbell is in one of its loop's doorbell slots with the
 * client's callback: false once the loop was re-initialised. */
static int cn_client_on_loop(const cn_client_t* c) {
    const wasmos_sys_native_event_loop_t* loop = c->loop;
    for (uint32_t i = 0; i < loop->doorbell_count && i < WASMOS_SYS_NATIVE_LOOP_DOORBELLS; ++i) {
        if (loop->doorbells[i].endpoint == c->cl.doorbell &&
            loop->doorbells[i].on_ring == cn_client_poll && loop->doorbells[i].user == &c->cl) {
            return 1;
        }
    }
    return 0;
}

/* Put `c`'s doorbell, hooks and deadline timer on its loop again if the loop
 * no longer holds them. Returns 0, or the doorbell add's code (the client
 * stays unbound and the next call tries again). */
static int32_t cn_client_rebind(cn_client_t* c) {
    if (c->bound && cn_client_on_loop(c)) {
        return 0;
    }
    int32_t rc =
        wasmos_sys_native_event_loop_add_doorbell(c->loop, c->cl.doorbell, cn_client_poll, &c->cl);
    if (rc != 0) {
        c->bound = 0;
        return rc;
    }
    c->hangup.on_hangup = cn_client_hangup;
    c->hangup.user = &c->cl;
    c->park.on_park = cn_client_flush;
    c->park.user = &c->cl;
    /* A re-initialised loop dropped both hook lists and its timers without
     * telling the records; adding an unlinked record links it afresh. */
    c->hangup.next = 0;
    c->park.next = 0;
    (void)wasmos_sys_native_event_loop_add_hangup_hook(c->loop, &c->hangup);
    (void)wasmos_sys_native_event_loop_add_park_hook(c->loop, &c->park);
    c->bound = 1;
    c->deadline.armed = 0;
    c->deadline.next = 0;
    cn_client_arm(c);
    return 0;
}

/* The client of `loop`, created on the loop's first open and bound again to a
 * loop re-initialised since (cn_client_rebind). A loop that now receives on
 * another endpoint than the client's hangup endpoint is a different loop at
 * the same address: the old client is left to the channels it already has
 * (whose loop has gone) and a new client serves this loop. Returns 0 with
 * *out set, WASMOS_NOMEM, or the code of the core's init or of the loop's
 * doorbell add. */
static int32_t cn_client_for(wasmos_sys_native_event_loop_t* loop, cn_client_t** out) {
    cn_client_t* c = g_cn_clients;
    while (c && c->loop != loop) {
        c = c->next;
    }
    if (c && c->cl.hangup_endpoint != loop->receiver_endpoint) {
        c->loop = 0;
        c->bound = 0;
        c = 0;
    }
    if (!c) {
        c = calloc(1, sizeof(*c));
        if (!c) {
            return WASMOS_NOMEM;
        }
        int32_t rc = wasmos_sys_native_chan_client_init(&c->cl, loop->api, loop->receiver_endpoint);
        if (rc != 0) {
            free(c);
            return rc;
        }
        c->loop = loop;
        c->next = g_cn_clients;
        g_cn_clients = c;
    }
    int32_t rc = cn_client_rebind(c);
    if (rc != 0) {
        return rc;
    }
    *out = c;
    return 0;
}

/* The loop-form client of a channel's core, bound again to its loop if that
 * loop was re-initialised in place; NULL for a loop-less core or a client
 * whose loop has gone. */
static cn_client_t* cn_client_live(const wasmos_sys_chan_client_t* cl) {
    cn_client_t* c = cn_client_of(cl);
    if (!c || !c->loop || c->cl.hangup_endpoint != c->loop->receiver_endpoint) {
        return 0;
    }
    (void)cn_client_rebind(c);
    return c;
}

static void cn_settle_status(void* user, int32_t status) {
    wasmos_sys_native_chan_wait_t* wait = user;
    if (status == 0) {
        (void)wasmos_promise_resolve(&wait->promise, 0);
    } else {
        (void)wasmos_promise_reject(&wait->promise, status < 0 ? status : WASMOS_ERR_CHAN_PROTOCOL);
    }
}

static void cn_settle_call(void* user, wasmos_sys_chan_op_t* op) {
    wasmos_sys_native_chan_call_t* call = user;
    if (op->status == 0) {
        (void)wasmos_promise_resolve(&call->promise, (uintptr_t)op);
    } else {
        (void)wasmos_promise_reject(&call->promise, op->status);
    }
}

static wasmos_future_t* cn_wait_start(wasmos_sys_native_chan_wait_t* wait) {
    wasmos_future_init(&wait->future, &wait->promise);
    return &wait->future;
}

int32_t wasmos_sys_native_chan_open_loop_cb(wasmos_sys_native_event_loop_t* loop,
                                            wasmos_sys_chan_t* chan, uint32_t service_endpoint,
                                            uint32_t protocol,
                                            const wasmos_sys_chan_params_t* params,
                                            int32_t timeout_ms, wasmos_sys_chan_status_cb on_open,
                                            void* user) {
    cn_client_t* c = 0;
    int32_t rc = loop && chan ? cn_client_for(loop, &c) : WASMOS_INVAL;
    if (rc == 0) {
        rc = wasmos_sys_chan_open_cb(
            &c->cl, chan, service_endpoint, protocol, params, timeout_ms, on_open, user);
    }
    if (rc == 0) {
        cn_client_arm(c);
    }
    return rc;
}

int32_t wasmos_sys_native_chan_loop_bind(wasmos_sys_chan_t* chan) {
    if (!chan || !cn_client_of(chan->cl)) {
        return WASMOS_INVAL;
    }
    return cn_client_live(chan->cl) ? 0 : WASMOS_ERR_CHAN_CLOSED;
}

wasmos_future_t* wasmos_sys_native_chan_open(wasmos_sys_native_event_loop_t* loop,
                                             wasmos_sys_chan_t* chan,
                                             wasmos_sys_native_chan_wait_t* wait,
                                             uint32_t service_endpoint, uint32_t protocol,
                                             const wasmos_sys_chan_params_t* params,
                                             int32_t timeout_ms) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cn_wait_start(wait);
    int32_t rc = wasmos_sys_native_chan_open_loop_cb(
        loop, chan, service_endpoint, protocol, params, timeout_ms, cn_settle_status, wait);
    if (rc != 0) {
        (void)wasmos_promise_reject(&wait->promise, rc);
    }
    return future;
}

wasmos_future_t* wasmos_sys_native_chan_submit(wasmos_sys_chan_t* chan,
                                               wasmos_sys_native_chan_call_t* call, uint32_t opcode,
                                               const void* payload, uint32_t length,
                                               uint32_t result_max, int32_t timeout_ms,
                                               uint32_t flags) {
    if (!call) {
        return 0;
    }
    wasmos_future_init(&call->future, &call->promise);
    cn_client_t* c = chan ? cn_client_live(chan->cl) : 0;
    int32_t rc = wasmos_sys_chan_submit_cb(chan,
                                           &call->op,
                                           opcode,
                                           payload,
                                           length,
                                           result_max,
                                           timeout_ms,
                                           flags,
                                           cn_settle_call,
                                           call);
    if (rc != 0) {
        (void)wasmos_promise_reject(&call->promise, rc);
    } else if (timeout_ms > 0) {
        cn_client_arm(c);
    }
    return &call->future;
}

wasmos_future_t* wasmos_sys_native_chan_submit_to(wasmos_sys_chan_t* chan,
                                                  wasmos_sys_native_chan_call_t* call,
                                                  uint32_t opcode, const void* payload,
                                                  uint32_t length,
                                                  const wasmos_sys_chan_target_t* target,
                                                  int32_t timeout_ms, uint32_t flags) {
    if (!call) {
        return 0;
    }
    wasmos_future_init(&call->future, &call->promise);
    cn_client_t* c = chan ? cn_client_live(chan->cl) : 0;
    int32_t rc = wasmos_sys_chan_submit_to_cb(
        chan, &call->op, opcode, payload, length, target, timeout_ms, flags, cn_settle_call, call);
    if (rc != 0) {
        (void)wasmos_promise_reject(&call->promise, rc);
    } else if (timeout_ms > 0) {
        cn_client_arm(c);
    }
    return &call->future;
}

wasmos_future_t* wasmos_sys_native_chan_close(wasmos_sys_chan_t* chan,
                                              wasmos_sys_native_chan_wait_t* wait,
                                              int32_t timeout_ms) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cn_wait_start(wait);
    cn_client_t* c = chan ? cn_client_live(chan->cl) : 0;
    int32_t rc = wasmos_sys_chan_close_cb(chan, timeout_ms, cn_settle_status, wait);
    if (rc != 0) {
        (void)wasmos_promise_reject(&wait->promise, rc);
    } else if (timeout_ms > 0) {
        cn_client_arm(c);
    }
    return future;
}

wasmos_future_t* wasmos_sys_native_chan_detach_buffer(wasmos_sys_chan_t* chan, uint32_t buffer_id,
                                                      wasmos_sys_native_chan_wait_t* wait) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cn_wait_start(wait);
    (void)(chan ? cn_client_live(chan->cl) : 0);
    int32_t rc = wasmos_sys_chan_detach_cb(chan, buffer_id, cn_settle_status, wait);
    if (rc != 0) {
        (void)wasmos_promise_reject(&wait->promise, rc);
    }
    return future;
}

/* The module's one loop-form service, as in the WASM glue. */
static struct {
    wasmos_sys_native_event_loop_t* loop;
    wasmos_sys_chan_service_t* svc;
    wasmos_sys_native_hangup_hook_t hangup;
    wasmos_sys_native_park_hook_t park;
} g_cn_service;

static void cn_service_poll(void* user) {
    wasmos_sys_chan_service_poll((wasmos_sys_chan_service_t*)user);
}

static void cn_service_flush(void* user) {
    wasmos_sys_chan_service_flush((wasmos_sys_chan_service_t*)user);
}

static void cn_service_message(void* user, const nd_ipc_message_t* msg) {
    wasmos_sys_chan_msg_t m;
    cn_msg(&m, msg);
    (void)wasmos_sys_chan_service_on_message((wasmos_sys_chan_service_t*)user, &m);
}

int32_t wasmos_sys_native_chan_serve(wasmos_sys_native_event_loop_t* loop,
                                     wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_limits_t* limits,
                                     const wasmos_sys_chan_service_ops_t* ops, void* user) {
    if (!loop || !svc || !ops) {
        return WASMOS_INVAL;
    }
    if (g_cn_service.loop) {
        return WASMOS_FULL;
    }
    int32_t rc = wasmos_sys_native_chan_service_init(svc, loop->api, limits, ops, user);
    if (rc != 0) {
        return rc;
    }
    rc = wasmos_sys_native_event_loop_add_doorbell(loop, svc->doorbell, cn_service_poll, svc);
    if (rc != 0) {
        return rc;
    }
    rc = wasmos_sys_native_event_register(loop, WASMOS_IPC_BORROW_OFFER, cn_service_message, svc);
    if (rc != 0) {
        return rc;
    }
    g_cn_service.hangup.on_hangup = cn_service_message;
    g_cn_service.hangup.user = svc;
    g_cn_service.park.on_park = cn_service_flush;
    g_cn_service.park.user = svc;
    (void)wasmos_sys_native_event_loop_add_hangup_hook(loop, &g_cn_service.hangup);
    (void)wasmos_sys_native_event_loop_add_park_hook(loop, &g_cn_service.park);
    g_cn_service.loop = loop;
    g_cn_service.svc = svc;
    return 0;
}

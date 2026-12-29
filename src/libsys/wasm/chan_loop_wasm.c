/* chan_loop_wasm.c - the completion-channel library's loop form for WASM:
 * futures on the libsys event loop over the loop-less cores, which it creates
 * with wasmos_sys_chan_client_init and wasmos_sys_chan_service_init
 * (chan_wasm.c over the host calls). Contract in wasmos/libsys.h ("completion
 * channels") and wasmos/chan.h; design in
 * docs/architecture/33-completion-ports.md, "Futures and the Library".
 *
 * Host-buildable: tests/unit/test_libsys_chan_loop.c runs it over the
 * simulated kernel of chan_sim.c, with initialisers of its own. */
#include "wasmos/libsys.h"

#include <stdlib.h>

static void cw_msg(wasmos_sys_chan_msg_t* out, const wasmos_ipc_message_t* msg) {
    out->type = (uint32_t)msg->type;
    out->source = (uint32_t)msg->source;
    out->arg0 = (uint32_t)msg->arg0;
    out->arg1 = (uint32_t)msg->arg1;
    out->arg2 = (uint32_t)msg->arg2;
    out->arg3 = (uint32_t)msg->arg3;
}

/* A loop-form client: one per event loop that opens a channel, so each loop's
 * futures are settled only by its own client. Its doorbell takes a slot of its
 * loop, its hangups arrive through a hangup hook on that loop (the core's
 * hangup endpoint is the loop's receiver endpoint), a pre-park hook flushes,
 * and a timer of the loop runs at the core's earliest deadline.
 * Clients live as long as the process: a select set has no removal, so the
 * doorbell stays in its loop's set for the loop's life (wasmos/libsys.h,
 * wasmos_sys_event_loop_add_doorbell). `bound` says the doorbell and both
 * hooks were put on the loop; a client whose doorbell the loop refused stays
 * unbound, and the next call on that loop tries again with the same core.
 * The loop's own tables are the truth of the binding: a loop re-initialised in
 * place (wasmos_sys_event_loop_init clears its doorbell slots, timers and
 * hooks) or a new loop at a freed loop's address no longer holds the doorbell,
 * and cw_client_rebind finds that before the client is used. */
typedef struct cw_client {
    struct cw_client* next;
    wasmos_sys_event_loop_t* loop;
    wasmos_sys_chan_client_t cl;
    wasmos_sys_hangup_hook_t hangup;
    wasmos_sys_park_hook_t park;
    wasmos_sys_timer_t deadline; /* armed at the core's earliest deadline */
    uint8_t bound;
} cw_client_t;

static cw_client_t* g_cw_clients;

/* The loop-form client whose core is `cl`, or NULL for a core of the
 * loop-less form, whose owner drives its deadlines itself. */
static cw_client_t* cw_client_of(const wasmos_sys_chan_client_t* cl) {
    cw_client_t* c = g_cw_clients;
    while (c && &c->cl != cl) {
        c = c->next;
    }
    return c;
}

static void cw_client_poll(void* user) {
    wasmos_sys_chan_client_poll((wasmos_sys_chan_client_t*)user);
}

/* The pre-park hook: publish every channel's stored submissions and consumed
 * CQ reads, so nothing the client waits for is still unsent when it parks
 * (docs/architecture/33-completion-ports.md, "Batched submission"). It never
 * takes the doorbell: a ring that came before the park keeps the doorbell
 * raised, which ends the park at once, and the doorbell slot's poll after the
 * park consumes what it announced. */
static void cw_client_flush(void* user) {
    wasmos_sys_chan_client_t* cl = user;
    for (wasmos_sys_chan_t* chan = cl->chans; chan; chan = chan->next) {
        wasmos_sys_chan_flush(chan);
    }
}

static void cw_deadline_expired(void* user);

/* Keep `c`'s loop timer at its core's earliest deadline (open, close or
 * request), so the poll that expires it runs then. Called after every call
 * that can add a deadline and after each expiry; a deadline that went away
 * early leaves at most one spurious poll. */
static void cw_client_arm(cw_client_t* c) {
    uint32_t tick = 0;
    if (!c) {
        return;
    }
    if (!wasmos_sys_chan_client_next_deadline(&c->cl, &tick)) {
        wasmos_sys_event_loop_cancel_timer(c->loop, &c->deadline);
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
    (void)wasmos_sys_event_loop_add_timer(
        c->loop, &c->deadline, (int32_t)ms, cw_deadline_expired, c);
}

static void cw_deadline_expired(void* user) {
    cw_client_t* c = user;
    wasmos_sys_chan_client_poll(&c->cl);
    cw_client_arm(c);
}

static void cw_client_hangup(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_sys_chan_msg_t m;
    cw_msg(&m, msg);
    (void)wasmos_sys_chan_client_on_message((wasmos_sys_chan_client_t*)user, &m);
}

/* Whether `c`'s doorbell is in one of its loop's doorbell slots with the
 * client's callback: false once the loop was re-initialised. */
static int cw_client_on_loop(const cw_client_t* c) {
    const wasmos_sys_event_loop_t* loop = c->loop;
    for (int32_t i = 0; i < loop->doorbell_count && i < WASMOS_SYS_LOOP_DOORBELLS; ++i) {
        if (loop->doorbells[i].endpoint == (int32_t)c->cl.doorbell &&
            loop->doorbells[i].on_ring == cw_client_poll && loop->doorbells[i].user == &c->cl) {
            return 1;
        }
    }
    return 0;
}

/* Put `c`'s doorbell, hooks and deadline timer on its loop again if the loop
 * no longer holds them. Returns 0, or the doorbell add's code (the client
 * stays unbound and the next call tries again). */
static int32_t cw_client_rebind(cw_client_t* c) {
    if (c->bound && cw_client_on_loop(c)) {
        return 0;
    }
    int32_t rc = wasmos_sys_event_loop_add_doorbell(
        c->loop, (int32_t)c->cl.doorbell, cw_client_poll, &c->cl);
    if (rc != 0) {
        c->bound = 0;
        return rc;
    }
    c->hangup.on_hangup = cw_client_hangup;
    c->hangup.user = &c->cl;
    c->park.on_park = cw_client_flush;
    c->park.user = &c->cl;
    /* A re-initialised loop dropped both hook lists and its timers without
     * telling the records; adding an unlinked record links it afresh. */
    c->hangup.next = 0;
    c->park.next = 0;
    (void)wasmos_sys_event_loop_add_hangup_hook(c->loop, &c->hangup);
    (void)wasmos_sys_event_loop_add_park_hook(c->loop, &c->park);
    c->bound = 1;
    c->deadline.armed = 0;
    c->deadline.next = 0;
    cw_client_arm(c);
    return 0;
}

/* The client of `loop`, created on the loop's first open and bound again to a
 * loop re-initialised since (cw_client_rebind). A loop that now receives on
 * another endpoint than the client's hangup endpoint is a different loop at
 * the same address: the old client is left to the channels it already has
 * (whose loop has gone) and a new client serves this loop. Returns 0 with
 * *out set, WASMOS_NOMEM, or the code of the core's init or of the loop's
 * doorbell add. */
static int32_t cw_client_for(wasmos_sys_event_loop_t* loop, cw_client_t** out) {
    cw_client_t* c = g_cw_clients;
    while (c && c->loop != loop) {
        c = c->next;
    }
    if (c && c->cl.hangup_endpoint != (uint32_t)loop->receiver_endpoint) {
        c->loop = 0;
        c->bound = 0;
        c = 0;
    }
    if (!c) {
        c = calloc(1, sizeof(*c));
        if (!c) {
            return WASMOS_NOMEM;
        }
        int32_t rc = wasmos_sys_chan_client_init(&c->cl, (uint32_t)loop->receiver_endpoint);
        if (rc != 0) {
            free(c);
            return rc;
        }
        c->loop = loop;
        c->next = g_cw_clients;
        g_cw_clients = c;
    }
    int32_t rc = cw_client_rebind(c);
    if (rc != 0) {
        return rc;
    }
    *out = c;
    return 0;
}

/* The loop-form client of a channel's core, bound again to its loop if that
 * loop was re-initialised in place; NULL for a loop-less core or a client
 * whose loop has gone. */
static cw_client_t* cw_client_live(const wasmos_sys_chan_client_t* cl) {
    cw_client_t* c = cw_client_of(cl);
    if (!c || !c->loop) {
        return 0;
    }
    if (c->cl.hangup_endpoint != (uint32_t)c->loop->receiver_endpoint) {
        return 0;
    }
    (void)cw_client_rebind(c);
    return c;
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

int32_t wasmos_sys_chan_open_loop_cb(wasmos_sys_event_loop_t* loop, wasmos_sys_chan_t* chan,
                                     uint32_t service_endpoint, uint32_t protocol,
                                     const wasmos_sys_chan_params_t* params, int32_t timeout_ms,
                                     wasmos_sys_chan_status_cb on_open, void* user) {
    cw_client_t* c = 0;
    int32_t rc = loop && chan ? cw_client_for(loop, &c) : WASMOS_INVAL;
    if (rc == 0) {
        rc = wasmos_sys_chan_open_cb(
            &c->cl, chan, service_endpoint, protocol, params, timeout_ms, on_open, user);
    }
    if (rc == 0) {
        cw_client_arm(c);
    }
    return rc;
}

int32_t wasmos_sys_chan_loop_bind(wasmos_sys_chan_t* chan) {
    if (!chan || !cw_client_of(chan->cl)) {
        return WASMOS_INVAL;
    }
    return cw_client_live(chan->cl) ? 0 : WASMOS_ERR_CHAN_CLOSED;
}

wasmos_future_t* wasmos_sys_chan_open(wasmos_sys_event_loop_t* loop, wasmos_sys_chan_t* chan,
                                      wasmos_sys_chan_wait_t* wait, uint32_t service_endpoint,
                                      uint32_t protocol, const wasmos_sys_chan_params_t* params,
                                      int32_t timeout_ms) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cw_wait_start(wait);
    int32_t rc = wasmos_sys_chan_open_loop_cb(
        loop, chan, service_endpoint, protocol, params, timeout_ms, cw_settle_status, wait);
    if (rc != 0) {
        (void)wasmos_promise_reject(&wait->promise, rc);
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
    cw_client_t* c = chan ? cw_client_live(chan->cl) : 0;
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
        cw_client_arm(c);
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
    cw_client_t* c = chan ? cw_client_live(chan->cl) : 0;
    int32_t rc = wasmos_sys_chan_submit_to_cb(
        chan, &call->op, opcode, payload, length, target, timeout_ms, flags, cw_settle_call, call);
    if (rc != 0) {
        (void)wasmos_promise_reject(&call->promise, rc);
    } else if (timeout_ms > 0) {
        cw_client_arm(c);
    }
    return &call->future;
}

wasmos_future_t* wasmos_sys_chan_close(wasmos_sys_chan_t* chan, wasmos_sys_chan_wait_t* wait,
                                       int32_t timeout_ms) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cw_wait_start(wait);
    cw_client_t* c = chan ? cw_client_live(chan->cl) : 0;
    int32_t rc = wasmos_sys_chan_close_cb(chan, timeout_ms, cw_settle_status, wait);
    if (rc != 0) {
        (void)wasmos_promise_reject(&wait->promise, rc);
    } else if (timeout_ms > 0) {
        cw_client_arm(c);
    }
    return future;
}

wasmos_future_t* wasmos_sys_chan_detach_buffer(wasmos_sys_chan_t* chan, uint32_t buffer_id,
                                               wasmos_sys_chan_wait_t* wait) {
    if (!wait) {
        return 0;
    }
    wasmos_future_t* future = cw_wait_start(wait);
    (void)(chan ? cw_client_live(chan->cl) : 0);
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

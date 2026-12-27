/* event_loop.c - the libsys event loop, for the WASM and the native runtime.
 * Contract in wasmos/libsys.h (wasmos_sys_event_loop_*, wasmos_sys_event_*,
 * wasmos_sys_intent_*), which the native spelling in wasmos/libsys_native.h
 * (wasmos_sys_native_*) shares; design in
 * docs/architecture/14-libsys-and-service-runtime.md ("Event Loop", "Intent
 * Tracking", "Native Variant") and docs/architecture/33-completion-ports.md
 * ("Event-Loop Support").
 *
 * Compiled once per runtime. Exactly one define selects the runtime and with
 * it the transport (doc 14, "Shared Sources"):
 *
 *   WASMOS_COROUTINES_RUNTIME_WASM    transport_wasm.h, wasmos_sys_event_loop_t
 *                                     and the wasmos_sys_event_* entry points
 *   WASMOS_COROUTINES_RUNTIME_NATIVE  transport_native.h,
 *                                     wasmos_sys_native_event_loop_t and the
 *                                     wasmos_sys_native_* ones
 *
 * The loop records keep the layouts each runtime's header fixes; the WASM one
 * is mirrored by the Go, Rust and Zig bindings and does not move. They differ
 * in where an intent keeps its destination and reject callback, which the
 * record section maps onto one pair of accessors. The intent and handler
 * tables, dispatch, the take rotation, doorbells, timers and hooks are the
 * same for both runtimes. How a loop waits is not (doc 14, "Native Variant"),
 * and is the runtime sections at the end: a WASM poll parks on the select set
 * init creates, through the host call that waits and receives at once; a
 * native poll never waits, and a native service parks in its idle hook
 * (wasmos_sys_native_event_loop_park) on a set rebuilt whenever an endpoint
 * or doorbell has been added since the last park. */
#if defined(WASMOS_COROUTINES_RUNTIME_WASM) == defined(WASMOS_COROUTINES_RUNTIME_NATIVE)
#error                                                                                             \
    "compile event_loop.c with exactly one of WASMOS_COROUTINES_RUNTIME_WASM and WASMOS_COROUTINES_RUNTIME_NATIVE"
#endif

/* ---- records ------------------------------------------------------------ */

#if defined(WASMOS_COROUTINES_RUNTIME_WASM)
#include "transport_wasm.h"

/* The WASM record keeps an intent's destination and reject callback in arrays
 * parallel to `intents`, appended after the fields the bindings mirrored
 * first. */
static transport_endpoint_t* intent_destination(transport_loop_t* loop, uint32_t slot) {
    return &loop->intent_destination[slot];
}

static transport_reject_fn* intent_on_reject(transport_loop_t* loop, uint32_t slot) {
    return &loop->intent_on_reject[slot];
}
#else
#include "transport_native.h"

static transport_endpoint_t* intent_destination(transport_loop_t* loop, uint32_t slot) {
    return &loop->intents[slot].destination;
}

static transport_reject_fn* intent_on_reject(transport_loop_t* loop, uint32_t slot) {
    return &loop->intents[slot].on_reject;
}
#endif

/* Makes `endpoint` one the loop's park watches: 0, or the refusal the runtime
 * section names. Called by add_endpoint and add_doorbell once the endpoint is
 * known to be new and to fit the loop's table. */
static int32_t loop_watch(transport_loop_t* loop, transport_endpoint_t endpoint);

/* ---- intents and handlers ----------------------------------------------- */

/* Whether `request_id` is one an intent may carry: positive read as the
 * message's signed word, 1..INT32_MAX on both runtimes (doc 14, "Intent
 * Tracking"). */
static bool loop_request_valid(transport_request_t request_id) {
    return (int32_t)request_id > 0;
}

/* Frees intent slot `slot`. Its destination is left as it was: only an
 * in-use slot is ever matched by it. */
static void loop_intent_clear(transport_loop_t* loop, uint32_t slot) {
    loop->intents[slot].in_use = 0;
    loop->intents[slot].request_id = 0;
    loop->intents[slot].on_resolve = 0;
    loop->intents[slot].user = 0;
    *intent_on_reject(loop, slot) = 0;
}

/* The slot of the pending intent `request_id`, or TRANSPORT_LOOP_INTENT_MAX
 * when none is pending. */
static uint32_t loop_intent_find(const transport_loop_t* loop, transport_request_t request_id) {
    for (uint32_t i = 0; i < TRANSPORT_LOOP_INTENT_MAX; ++i) {
        if (loop->intents[i].in_use && loop->intents[i].request_id == request_id) {
            return i;
        }
    }
    return TRANSPORT_LOOP_INTENT_MAX;
}

/* A free intent slot, or TRANSPORT_LOOP_INTENT_MAX when every one is
 * pending. */
static uint32_t loop_intent_free(const transport_loop_t* loop) {
    for (uint32_t i = 0; i < TRANSPORT_LOOP_INTENT_MAX; ++i) {
        if (!loop->intents[i].in_use) {
            return i;
        }
    }
    return TRANSPORT_LOOP_INTENT_MAX;
}

/* Clears every table of the loop and binds it to `receiver_endpoint`, its
 * request counter seeded at `request_id_base`. The runtime sections add what
 * their records keep besides. */
static void loop_init_tables(transport_loop_t* loop, transport_endpoint_t receiver_endpoint,
                             transport_request_t request_id_base) {
    loop->receiver_endpoint = receiver_endpoint;
    loop->next_request_id = request_id_base;
    loop->default_on_message = 0;
    loop->default_user = 0;
    for (uint32_t i = 0; i < TRANSPORT_LOOP_INTENT_MAX; ++i) {
        loop_intent_clear(loop, i);
        *intent_destination(loop, i) = TRANSPORT_ENDPOINT_NONE;
    }
    for (uint32_t i = 0; i < TRANSPORT_LOOP_HANDLER_MAX; ++i) {
        loop->handlers[i].in_use = 0;
        loop->handlers[i].msg_type = 0;
        loop->handlers[i].on_message = 0;
        loop->handlers[i].user = 0;
    }
    for (uint32_t i = 0; i < TRANSPORT_LOOP_EXTRA_ENDPOINTS; ++i) {
        loop->extra_endpoints[i] = TRANSPORT_ENDPOINT_NONE;
    }
    loop->extra_count = 0;
    loop->take_cursor = 0;
    for (uint32_t i = 0; i < TRANSPORT_LOOP_DOORBELLS; ++i) {
        loop->doorbells[i].endpoint = TRANSPORT_ENDPOINT_NONE;
        loop->doorbells[i].on_ring = 0;
        loop->doorbells[i].user = 0;
    }
    loop->doorbell_count = 0;
    loop->timers = 0;
    loop->hangup_hooks = 0;
    loop->park_hooks = 0;
}

static int32_t loop_set_default(transport_loop_t* loop, transport_message_fn on_message,
                                void* user) {
    if (!loop || !on_message) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    loop->default_on_message = on_message;
    loop->default_user = user;
    return 0;
}

static int32_t loop_register(transport_loop_t* loop, transport_word_t msg_type,
                             transport_message_fn on_message, void* user) {
    if (!loop || !on_message) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    for (uint32_t i = 0; i < TRANSPORT_LOOP_HANDLER_MAX; ++i) {
        if (loop->handlers[i].in_use && loop->handlers[i].msg_type == msg_type) {
            loop->handlers[i].on_message = on_message;
            loop->handlers[i].user = user;
            return 0;
        }
    }
    for (uint32_t i = 0; i < TRANSPORT_LOOP_HANDLER_MAX; ++i) {
        if (!loop->handlers[i].in_use) {
            loop->handlers[i].in_use = 1;
            loop->handlers[i].msg_type = msg_type;
            loop->handlers[i].on_message = on_message;
            loop->handlers[i].user = user;
            return 0;
        }
    }
    return WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL;
}

/* Sends the request and, once the send succeeded, arms the free slot `slot`
 * for its reply. Returns 0, or the send's status with the slot left free. */
static int32_t loop_intent_post(transport_loop_t* loop, uint32_t slot,
                                transport_endpoint_t destination, transport_endpoint_t source,
                                transport_word_t type, transport_request_t request_id,
                                transport_word_t arg0, transport_word_t arg1, transport_word_t arg2,
                                transport_word_t arg3, transport_resolve_fn on_resolve,
                                void* user) {
    transport_msg_t req;
    req.type = type;
    req.request_id = request_id;
    req.source = source;
    req.destination = destination;
    req.arg0 = arg0;
    req.arg1 = arg1;
    req.arg2 = arg2;
    req.arg3 = arg3;
    const int32_t rc = transport_loop_send(loop, transport_loop_context(loop), &req);
    if (rc != 0) {
        return rc;
    }
    loop->intents[slot].in_use = 1;
    loop->intents[slot].request_id = request_id;
    loop->intents[slot].on_resolve = on_resolve;
    loop->intents[slot].user = user;
    *intent_destination(loop, slot) = destination;
    *intent_on_reject(loop, slot) = 0;
    return 0;
}

static int32_t loop_intent_send(transport_loop_t* loop, transport_endpoint_t destination,
                                transport_endpoint_t source, transport_word_t type,
                                transport_word_t arg0, transport_word_t arg1, transport_word_t arg2,
                                transport_word_t arg3, transport_resolve_fn on_resolve, void* user,
                                transport_request_t* out_request_id) {
    if (!loop || !transport_loop_can_send(loop) || !on_resolve) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    const uint32_t slot = loop_intent_free(loop);
    if (slot == TRANSPORT_LOOP_INTENT_MAX) {
        return WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL;
    }
    /* A counter at 0 or past INT32_MAX hands out 1, and the id after INT32_MAX
     * is 1. The counter advances even when the send fails. */
    const transport_request_t request_id =
        loop_request_valid(loop->next_request_id) ? loop->next_request_id : 1;
    loop->next_request_id = (int32_t)request_id == INT32_MAX ? 1 : request_id + 1;
    const int32_t rc = loop_intent_post(loop,
                                        slot,
                                        destination,
                                        source,
                                        type,
                                        request_id,
                                        arg0,
                                        arg1,
                                        arg2,
                                        arg3,
                                        on_resolve,
                                        user);
    if (rc != 0) {
        return rc;
    }
    if (out_request_id) {
        *out_request_id = request_id;
    }
    return 0;
}

static int32_t loop_intent_send_with_request_id(
    transport_loop_t* loop, transport_endpoint_t destination, transport_endpoint_t source,
    transport_request_t request_id, transport_word_t type, transport_word_t arg0,
    transport_word_t arg1, transport_word_t arg2, transport_word_t arg3,
    transport_resolve_fn on_resolve, void* user) {
    if (!loop || !transport_loop_can_send(loop) || !on_resolve || !loop_request_valid(request_id)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (loop_intent_find(loop, request_id) != TRANSPORT_LOOP_INTENT_MAX) {
        return WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID;
    }
    const uint32_t slot = loop_intent_free(loop);
    if (slot == TRANSPORT_LOOP_INTENT_MAX) {
        return WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL;
    }
    return loop_intent_post(loop,
                            slot,
                            destination,
                            source,
                            type,
                            request_id,
                            arg0,
                            arg1,
                            arg2,
                            arg3,
                            on_resolve,
                            user);
}

static void loop_intent_cancel(transport_loop_t* loop, transport_request_t request_id) {
    if (!loop || !loop_request_valid(request_id)) {
        return;
    }
    const uint32_t slot = loop_intent_find(loop, request_id);
    if (slot != TRANSPORT_LOOP_INTENT_MAX) {
        loop_intent_clear(loop, slot);
    }
}

static int32_t loop_intent_on_reject(transport_loop_t* loop, transport_request_t request_id,
                                     transport_reject_fn on_reject) {
    if (!loop || !loop_request_valid(request_id)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    const uint32_t slot = loop_intent_find(loop, request_id);
    if (slot == TRANSPORT_LOOP_INTENT_MAX) {
        return WASMOS_NOENT;
    }
    *intent_on_reject(loop, slot) = on_reject;
    return 0;
}

/* Releases every intent whose request went to `dead`, the endpoint a
 * WASMOS_IPC_HANGUP names in arg0: its reply can no longer come. Each slot is
 * freed before its reject callback runs with WASMOS_PEER_GONE, so the callback
 * may send again through the table. */
static void loop_reject_peer(transport_loop_t* loop, transport_endpoint_t dead) {
    for (uint32_t i = 0; i < TRANSPORT_LOOP_INTENT_MAX; ++i) {
        if (!loop->intents[i].in_use || *intent_destination(loop, i) != dead) {
            continue;
        }
        const transport_reject_fn on_reject = *intent_on_reject(loop, i);
        void* user = loop->intents[i].user;
        loop_intent_clear(loop, i);
        if (on_reject) {
            on_reject(user, WASMOS_PEER_GONE);
        }
    }
}

/* Delivers one received message. A WASMOS_IPC_HEALTH_REQ liveness probe is
 * answered here, with WASMOS_IPC_HEALTH_RESP from the endpoint that was probed
 * (any of the loop's endpoints), and reaches no intent or handler: the answer
 * means this loop is turning, and a send that fails is not retried, so the
 * prober counts a miss. A WASMOS_IPC_HANGUP first releases the intents
 * addressed to the endpoint it names and then runs every hangup hook (doc 09,
 * "Peer Hangup"). Every message other than a probe then goes to the intent
 * waiting for its request_id from its source -- request ids are unique per
 * sender only, so another peer's message with the same id is not the reply
 * (#554) -- else the handler for its type, else the default handler; a
 * message matching none of those is dropped. */
static void loop_dispatch(transport_loop_t* loop, uint32_t context, const transport_msg_t* msg) {
    /* Before the intents: a probe's request_id is the prober's and may equal
     * one of this loop's own. */
    if (msg->type == WASMOS_IPC_HEALTH_REQ) {
        transport_msg_t resp;
        resp.type = WASMOS_IPC_HEALTH_RESP;
        resp.request_id = msg->request_id;
        resp.source = msg->destination;
        resp.destination = msg->source;
        resp.arg0 = 0;
        resp.arg1 = 0;
        resp.arg2 = 0;
        resp.arg3 = 0;
        (void)transport_loop_send(loop, context, &resp);
        return;
    }
    if (msg->type == WASMOS_IPC_HANGUP) {
        loop_reject_peer(loop, (transport_endpoint_t)msg->arg0);
        /* Each hook may remove itself: the next one is read first. */
        for (transport_hangup_hook_t* hook = loop->hangup_hooks; hook;) {
            transport_hangup_hook_t* next = hook->next;
            hook->on_hangup(hook->user, msg);
            hook = next;
        }
    }
    for (uint32_t i = 0; i < TRANSPORT_LOOP_INTENT_MAX; ++i) {
        if (loop->intents[i].in_use && loop->intents[i].request_id == msg->request_id &&
            msg->source == *intent_destination(loop, i)) {
            const transport_resolve_fn on_resolve = loop->intents[i].on_resolve;
            void* user = loop->intents[i].user;
            loop_intent_clear(loop, i);
            on_resolve(user, msg);
            return;
        }
    }
    for (uint32_t i = 0; i < TRANSPORT_LOOP_HANDLER_MAX; ++i) {
        if (loop->handlers[i].in_use && loop->handlers[i].msg_type == msg->type &&
            loop->handlers[i].on_message) {
            loop->handlers[i].on_message(loop->handlers[i].user, msg);
            return;
        }
    }
    if (loop->default_on_message) {
        loop->default_on_message(loop->default_user, msg);
    }
}

/* ---- endpoints and doorbells -------------------------------------------- */

/* The endpoint in slot `slot` of the loop's take order: 0 is the receiver
 * endpoint, 1.. the added endpoints. */
static transport_endpoint_t loop_endpoint_at(const transport_loop_t* loop, uint32_t slot) {
    return slot == 0u ? loop->receiver_endpoint : loop->extra_endpoints[slot - 1u];
}

/* Whether the loop already takes from `endpoint`: its receiver, an added
 * endpoint or a doorbell. */
static bool loop_takes_from(const transport_loop_t* loop, transport_endpoint_t endpoint) {
    if (endpoint == loop->receiver_endpoint) {
        return true;
    }
    for (uint32_t i = 0; i < (uint32_t)loop->extra_count; ++i) {
        if (loop->extra_endpoints[i] == endpoint) {
            return true;
        }
    }
    for (uint32_t i = 0; i < (uint32_t)loop->doorbell_count; ++i) {
        if (loop->doorbells[i].endpoint == endpoint) {
            return true;
        }
    }
    return false;
}

static int32_t loop_add_endpoint(transport_loop_t* loop, transport_endpoint_t endpoint) {
    if (!loop || !transport_endpoint_valid(endpoint) || loop_takes_from(loop, endpoint)) {
        return WASMOS_INVAL;
    }
    if ((uint32_t)loop->extra_count >= TRANSPORT_LOOP_EXTRA_ENDPOINTS) {
        return WASMOS_FULL;
    }
    const int32_t rc = loop_watch(loop, endpoint);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    loop->extra_endpoints[loop->extra_count++] = endpoint;
    return WASMOS_ERR_NONE;
}

static int32_t loop_add_doorbell(transport_loop_t* loop, transport_endpoint_t endpoint,
                                 transport_loop_fn on_ring, void* user) {
    if (!loop || !on_ring || !transport_endpoint_valid(endpoint) ||
        loop_takes_from(loop, endpoint)) {
        return WASMOS_INVAL;
    }
    if ((uint32_t)loop->doorbell_count >= TRANSPORT_LOOP_DOORBELLS) {
        return WASMOS_FULL;
    }
    const int32_t rc = loop_watch(loop, endpoint);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    transport_doorbell_t* slot = &loop->doorbells[loop->doorbell_count++];
    slot->endpoint = endpoint;
    slot->on_ring = on_ring;
    slot->user = user;
    return WASMOS_ERR_NONE;
}

/* Receives the next queued message from one of the loop's endpoints into
 * *out, starting after the endpoint the previous take used, so one busy
 * endpoint cannot starve the others. Whether a message was received. An
 * endpoint whose receive fails (destroyed, or no longer this process's), the
 * receiver included, is passed over like an empty one. */
static bool loop_take(transport_loop_t* loop, uint32_t context, transport_msg_t* out) {
    const uint32_t count = 1u + (uint32_t)loop->extra_count;
    for (uint32_t k = 0; k < count; ++k) {
        const uint32_t slot = ((uint32_t)loop->take_cursor + k) % count;
        const transport_endpoint_t endpoint = loop_endpoint_at(loop, slot);
        if (!transport_endpoint_valid(endpoint) ||
            !transport_loop_try_recv(loop, context, endpoint, out)) {
            continue;
        }
        loop->take_cursor = (slot + 1u) % count;
        return true;
    }
    return false;
}

/* Takes every doorbell of the loop and runs the callback of each one that was
 * raised. A take that fails (the endpoint is gone) runs nothing. */
static void loop_take_doorbells(transport_loop_t* loop, uint32_t context) {
    for (uint32_t i = 0; i < (uint32_t)loop->doorbell_count; ++i) {
        const transport_doorbell_t* slot = &loop->doorbells[i];
        if (transport_loop_doorbell_take(loop, context, slot->endpoint)) {
            slot->on_ring(slot->user);
        }
    }
}

/* ---- timers and hooks --------------------------------------------------- */

static void loop_cancel_timer(transport_loop_t* loop, transport_timer_t* timer) {
    if (!loop || !timer) {
        return;
    }
    for (transport_timer_t** link = &loop->timers; *link; link = &(*link)->next) {
        if (*link == timer) {
            *link = timer->next;
            break;
        }
    }
    timer->next = 0;
    timer->armed = 0;
}

/* Arms `timer` deadline_ms milliseconds from now, converted to scheduler
 * ticks (WASMOS_SCHED_TICK_HZ) rounding up, re-arming it if it is armed. */
static int32_t loop_add_timer(transport_loop_t* loop, transport_timer_t* timer,
                              uint32_t deadline_ms, transport_loop_fn on_expire, void* user) {
    if (!loop || !timer || !on_expire || !transport_loop_has_clock(loop)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    loop_cancel_timer(loop, timer);
    const uint32_t ticks =
        (uint32_t)(((uint64_t)deadline_ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
    timer->deadline_tick = transport_ticks(loop) + ticks;
    timer->on_expire = on_expire;
    timer->user = user;
    timer->armed = 1;
    /* After every timer due no later than this one: equal deadlines run in the
     * order they were armed. */
    transport_timer_t** link = &loop->timers;
    while (*link && (int32_t)((*link)->deadline_tick - timer->deadline_tick) <= 0) {
        link = &(*link)->next;
    }
    timer->next = *link;
    *link = timer;
    return WASMOS_ERR_NONE;
}

/* Runs every timer whose deadline has passed, earliest first, each unlinked
 * before its callback runs; a timer the callback arms again with a deadline
 * that has already passed runs in the same pass. Without a clock no timer is
 * armed (loop_add_timer refuses it), so nothing runs. */
static void loop_run_timers(transport_loop_t* loop) {
    if (!loop->timers || !transport_loop_has_clock(loop)) {
        return;
    }
    const uint32_t now = transport_ticks(loop);
    while (loop->timers && (int32_t)(now - loop->timers->deadline_tick) >= 0) {
        transport_timer_t* timer = loop->timers;
        loop->timers = timer->next;
        timer->next = 0;
        timer->armed = 0;
        timer->on_expire(timer->user);
    }
}

/* How long until the earliest timer is due, in milliseconds rounded up into
 * *out_ms: the kernel rounds a wait's milliseconds back up to whole ticks, so
 * a wait so bounded never ends before the timer's tick. Returns 1 then; 0 when
 * no timer is armed (*out_ms is left alone); -1 when one is already due, so
 * the loop must not wait at all. */
static int loop_timer_bound(const transport_loop_t* loop, uint32_t* out_ms) {
    if (!loop->timers) {
        return 0;
    }
    const int32_t left = (int32_t)(loop->timers->deadline_tick - transport_ticks(loop));
    if (left <= 0) {
        return -1;
    }
    const uint64_t ms =
        ((uint64_t)(uint32_t)left * 1000u + WASMOS_SCHED_TICK_HZ - 1u) / WASMOS_SCHED_TICK_HZ;
    *out_ms = ms > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)ms;
    return 1;
}

static int32_t loop_add_hangup_hook(transport_loop_t* loop, transport_hangup_hook_t* hook) {
    if (!loop || !hook || !hook->on_hangup) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    transport_hangup_hook_t** link = &loop->hangup_hooks;
    for (; *link; link = &(*link)->next) {
        if (*link == hook) {
            return WASMOS_ERR_NONE;
        }
    }
    hook->next = 0;
    *link = hook;
    return WASMOS_ERR_NONE;
}

static void loop_remove_hangup_hook(transport_loop_t* loop, transport_hangup_hook_t* hook) {
    if (!loop || !hook) {
        return;
    }
    for (transport_hangup_hook_t** link = &loop->hangup_hooks; *link; link = &(*link)->next) {
        if (*link == hook) {
            *link = hook->next;
            hook->next = 0;
            return;
        }
    }
}

static int32_t loop_add_park_hook(transport_loop_t* loop, transport_park_hook_t* hook) {
    if (!loop || !hook || !hook->on_park) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    transport_park_hook_t** link = &loop->park_hooks;
    for (; *link; link = &(*link)->next) {
        if (*link == hook) {
            return WASMOS_ERR_NONE;
        }
    }
    hook->next = 0;
    *link = hook;
    return WASMOS_ERR_NONE;
}

static void loop_remove_park_hook(transport_loop_t* loop, transport_park_hook_t* hook) {
    if (!loop || !hook) {
        return;
    }
    for (transport_park_hook_t** link = &loop->park_hooks; *link; link = &(*link)->next) {
        if (*link == hook) {
            *link = hook->next;
            hook->next = 0;
            return;
        }
    }
}

/* Runs every pre-park hook in registration order. A hook may remove itself,
 * never another hook: the next one is read before it runs. */
static void loop_run_park_hooks(transport_loop_t* loop) {
    for (transport_park_hook_t* hook = loop->park_hooks; hook;) {
        transport_park_hook_t* next = hook->next;
        hook->on_park(hook->user);
        hook = next;
    }
}

#if defined(WASMOS_COROUTINES_RUNTIME_WASM)
/* ---- the WASM park and poll --------------------------------------------- */

/* The loop's one select set, created by init over the receiver endpoint;
 * select_id stays -1 when it could not be created, and an endpoint or doorbell
 * cannot be added then. A select set has no removal, so an endpoint stays in it
 * for the loop's life. */
static int32_t loop_watch(transport_loop_t* loop, transport_endpoint_t endpoint) {
    if (loop->select_id <= 0) {
        return WASMOS_NOENT;
    }
    const int32_t rc = wasmos_ipc_select_add(loop->select_id, endpoint);
    if (rc != 0) {
        return rc < 0 ? rc : WASMOS_INVAL;
    }
    return WASMOS_ERR_NONE;
}

/* How long the next park may last, in milliseconds (0 = unbounded): the
 * earliest timer's deadline or poll_timeout_ms, whichever is sooner.
 * *by_poll_timeout says whether poll_timeout_ms is that bound. Returns -1 when
 * a timer is already due, so the poll must not park at all. */
static int32_t loop_park_timeout(const transport_loop_t* loop, int32_t* by_poll_timeout) {
    int32_t timeout = loop->poll_timeout_ms > 0 ? loop->poll_timeout_ms : 0;
    uint32_t ms = 0;
    *by_poll_timeout = timeout > 0;
    const int bound = loop_timer_bound(loop, &ms);
    if (bound < 0) {
        *by_poll_timeout = 0;
        return -1;
    }
    if (bound > 0) {
        if (ms > 0x7FFFFFFFu) {
            ms = 0x7FFFFFFFu;
        }
        if (timeout == 0 || (int32_t)ms < timeout) {
            timeout = (int32_t)ms;
            *by_poll_timeout = 0;
        }
    }
    return timeout;
}

/* Parks on the loop's select set for at most timeout_ms (0 = unbounded) and
 * receives from the endpoint whose turn it is (ipc_select_wait_recv): one host
 * call whether the message was already queued or arrives during the park.
 * Returns 1 with *out filled. A timeout returns 0 and sets *timed_out. Any
 * other outcome -- a wake for a doorbell or another endpoint of the set, a
 * failed wait, or a failed receive from the endpoint whose turn it is (one
 * destroyed after it joined the loop) -- takes from the loop's endpoints in
 * turn, which passes over an endpoint that cannot be received from. Returns 0
 * when that finds nothing of the loop's, as for a doorbell wake or a wake for
 * an endpoint the caller added to the set itself, whose message stays queued
 * for the caller. */
static bool loop_park(transport_loop_t* loop, transport_msg_t* out, int32_t timeout_ms,
                      int32_t* timed_out) {
    const uint32_t count = 1u + (uint32_t)loop->extra_count;
    const uint32_t slot = (uint32_t)loop->take_cursor % count;
    const int32_t rc = wasmos_ipc_select_wait_recv(
        loop->select_id, loop_endpoint_at(loop, slot), out, (int32_t)sizeof(*out), timeout_ms);
    *timed_out = rc == WASMOS_TIMEOUT;
    if (rc > 0) {
        loop->take_cursor = (int32_t)((slot + 1u) % count);
        return true;
    }
    return rc != WASMOS_TIMEOUT && loop_take(loop, 0u, out);
}

void wasmos_sys_event_loop_init(wasmos_sys_event_loop_t* loop, int32_t receiver_endpoint,
                                int32_t request_id_base) {
    if (!loop) {
        return;
    }
    loop_init_tables(loop, receiver_endpoint, request_id_base);
    /* No clock by default: a loop parks until a message arrives unless its
     * owner asks for a bounded wait. */
    loop->poll_timeout_ms = 0;
    loop->on_timeout = 0;
    loop->timeout_user = 0;
    /* A select set watching the loop's endpoint, so a poll that finds nothing
     * queued parks on it instead of returning into a caller's spin loop
     * (docs/architecture/07-scheduling-and-preemption.md: tasks block on
     * events, never busy-poll). select_id stays -1 when the set cannot be
     * created, and poll() then degrades to a non-blocking drain. */
    loop->select_id = -1;
    if (receiver_endpoint >= 0) {
        const int32_t sel = wasmos_ipc_select_create();
        if (sel > 0) {
            if (wasmos_ipc_select_add(sel, receiver_endpoint) == 0) {
                loop->select_id = sel;
            } else {
                (void)wasmos_ipc_select_destroy(sel);
            }
        }
    }
}

int32_t wasmos_sys_event_set_default(wasmos_sys_event_loop_t* loop,
                                     void (*on_message)(void* user,
                                                        const wasmos_ipc_message_t* msg),
                                     void* user) {
    return loop_set_default(loop, on_message, user);
}

int32_t wasmos_sys_event_loop_add_endpoint(wasmos_sys_event_loop_t* loop, int32_t endpoint) {
    return loop_add_endpoint(loop, endpoint);
}

int32_t wasmos_sys_event_loop_add_doorbell(wasmos_sys_event_loop_t* loop, int32_t endpoint,
                                           wasmos_sys_loop_fn on_ring, void* user) {
    return loop_add_doorbell(loop, endpoint, on_ring, user);
}

void wasmos_sys_event_loop_cancel_timer(wasmos_sys_event_loop_t* loop, wasmos_sys_timer_t* timer) {
    loop_cancel_timer(loop, timer);
}

int32_t wasmos_sys_event_loop_add_timer(wasmos_sys_event_loop_t* loop, wasmos_sys_timer_t* timer,
                                        int32_t deadline_ms, wasmos_sys_loop_fn on_expire,
                                        void* user) {
    if (deadline_ms < 0) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    return loop_add_timer(loop, timer, (uint32_t)deadline_ms, on_expire, user);
}

int32_t wasmos_sys_event_loop_add_hangup_hook(wasmos_sys_event_loop_t* loop,
                                              wasmos_sys_hangup_hook_t* hook) {
    return loop_add_hangup_hook(loop, hook);
}

void wasmos_sys_event_loop_remove_hangup_hook(wasmos_sys_event_loop_t* loop,
                                              wasmos_sys_hangup_hook_t* hook) {
    loop_remove_hangup_hook(loop, hook);
}

int32_t wasmos_sys_event_loop_add_park_hook(wasmos_sys_event_loop_t* loop,
                                            wasmos_sys_park_hook_t* hook) {
    return loop_add_park_hook(loop, hook);
}

void wasmos_sys_event_loop_remove_park_hook(wasmos_sys_event_loop_t* loop,
                                            wasmos_sys_park_hook_t* hook) {
    loop_remove_park_hook(loop, hook);
}

int32_t wasmos_sys_event_register(wasmos_sys_event_loop_t* loop, int32_t msg_type,
                                  void (*on_message)(void* user, const wasmos_ipc_message_t* msg),
                                  void* user) {
    return loop_register(loop, msg_type, on_message, user);
}

int32_t wasmos_sys_intent_send(wasmos_sys_event_loop_t* loop, int32_t destination_endpoint,
                               int32_t source_endpoint, int32_t type, int32_t arg0, int32_t arg1,
                               int32_t arg2, int32_t arg3,
                               void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg),
                               void* user, int32_t* out_request_id) {
    return loop_intent_send(loop,
                            destination_endpoint,
                            source_endpoint,
                            type,
                            arg0,
                            arg1,
                            arg2,
                            arg3,
                            on_resolve,
                            user,
                            out_request_id);
}

int32_t wasmos_sys_intent_send_with_request_id(
    wasmos_sys_event_loop_t* loop, int32_t destination_endpoint, int32_t source_endpoint,
    int32_t request_id, int32_t type, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3,
    void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg), void* user) {
    return loop_intent_send_with_request_id(loop,
                                            destination_endpoint,
                                            source_endpoint,
                                            request_id,
                                            type,
                                            arg0,
                                            arg1,
                                            arg2,
                                            arg3,
                                            on_resolve,
                                            user);
}

void wasmos_sys_intent_cancel(wasmos_sys_event_loop_t* loop, int32_t request_id) {
    loop_intent_cancel(loop, request_id);
}

int32_t wasmos_sys_intent_on_reject(wasmos_sys_event_loop_t* loop, int32_t request_id,
                                    wasmos_sys_intent_reject_fn on_reject) {
    return loop_intent_on_reject(loop, request_id, on_reject);
}

void wasmos_sys_event_loop_dispatch(wasmos_sys_event_loop_t* loop,
                                    const wasmos_ipc_message_t* msg) {
    loop_dispatch(loop, 0u, msg);
}

int32_t wasmos_sys_event_loop_poll(wasmos_sys_event_loop_t* loop, int32_t budget) {
    int32_t handled = 0;
    if (!loop) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (budget == 0) {
        budget = 1;
    }
    wasmos_ipc_message_t msg;
    bool have = false;
    int32_t timed_out = 0;
    int32_t by_poll_timeout = 0;
    int32_t timeout = loop_park_timeout(loop, &by_poll_timeout);
    /* The hooks run before the park is bounded again, so a timer a hook arms
     * bounds that park, and one already due means no park. */
    if (loop->select_id > 0 && timeout >= 0 && loop->park_hooks) {
        loop_run_park_hooks(loop);
        timeout = loop_park_timeout(loop, &by_poll_timeout);
    }
    if (loop->select_id > 0 && timeout >= 0) {
        have = loop_park(loop, &msg, timeout, &timed_out);
    } else {
        have = loop_take(loop, 0u, &msg);
    }
    loop_run_timers(loop);
    loop_take_doorbells(loop, 0u);
    if (!have) {
        if (timed_out && by_poll_timeout && loop->on_timeout) {
            loop->on_timeout(loop->timeout_user);
        }
        return 0;
    }
    handled++;
    loop_dispatch(loop, 0u, &msg);
    for (int32_t i = 1; i < budget; ++i) {
        if (!loop_take(loop, 0u, &msg)) {
            break;
        }
        handled++;
        loop_dispatch(loop, 0u, &msg);
    }
    return handled;
}

int32_t wasmos_sys_event_loop_drain(wasmos_sys_event_loop_t* loop, int32_t budget) {
    int32_t handled = 0;
    if (!loop) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (budget == 0) {
        budget = 1;
    }
    loop_run_timers(loop);
    loop_take_doorbells(loop, 0u);
    for (int32_t i = 0; i < budget; ++i) {
        wasmos_ipc_message_t msg;
        if (!loop_take(loop, 0u, &msg)) {
            break;
        }
        handled++;
        loop_dispatch(loop, 0u, &msg);
    }
    return handled;
}
#else
/* ---- the native park and poll ------------------------------------------- */

/* park() builds its select set from the receiver, the added endpoints and the
 * doorbells, which together fit one set (WASMOS_SYS_NATIVE_LOOP_SELECT_EPS),
 * and rebuilds it when endpoint_generation has moved past the generation it
 * was built for. */
static int32_t loop_watch(transport_loop_t* loop, transport_endpoint_t endpoint) {
    (void)endpoint;
    if (1u + loop->extra_count + loop->doorbell_count >= WASMOS_SYS_NATIVE_LOOP_SELECT_EPS) {
        return WASMOS_FULL;
    }
    loop->endpoint_generation++;
    return WASMOS_ERR_NONE;
}

/* The bound of park()'s wait into *out_timeout (0 = unbounded): the earliest
 * timer's deadline or timeout_ms, whichever is sooner. Returns 0 when a timer
 * is already due, so park() must not wait at all; 1 otherwise. */
static int loop_park_bound(const transport_loop_t* loop, uint32_t timeout_ms,
                           uint32_t* out_timeout) {
    uint32_t timeout = timeout_ms;
    uint32_t ms = 0;
    const int bound = loop_timer_bound(loop, &ms);
    if (bound < 0) {
        return 0;
    }
    if (bound > 0 && (timeout == 0u || ms < timeout)) {
        timeout = ms;
    }
    *out_timeout = timeout;
    return 1;
}

void wasmos_sys_native_event_loop_init(wasmos_sys_native_event_loop_t* loop,
                                       wasmos_driver_api_t* api, uint32_t receiver_endpoint,
                                       uint32_t request_id_base) {
    if (!loop) {
        return;
    }
    loop->api = api;
    loop_init_tables(loop, receiver_endpoint, request_id_base);
    /* select_generation differs from endpoint_generation, so the first park
     * builds the set. */
    loop->endpoint_generation = 1u;
    loop->select_generation = 0u;
    loop->select_id = WASMOS_SYS_NATIVE_ENDPOINT_NONE;
}

int32_t wasmos_sys_native_event_set_default(wasmos_sys_native_event_loop_t* loop,
                                            void (*on_message)(void* user,
                                                               const nd_ipc_message_t* msg),
                                            void* user) {
    return loop_set_default(loop, on_message, user);
}

int32_t wasmos_sys_native_event_register(wasmos_sys_native_event_loop_t* loop, uint32_t msg_type,
                                         void (*on_message)(void* user,
                                                            const nd_ipc_message_t* msg),
                                         void* user) {
    return loop_register(loop, msg_type, on_message, user);
}

int32_t wasmos_sys_native_intent_send(wasmos_sys_native_event_loop_t* loop,
                                      uint32_t destination_endpoint, uint32_t source_endpoint,
                                      uint32_t msg_type, uint32_t arg0, uint32_t arg1,
                                      uint32_t arg2, uint32_t arg3,
                                      void (*on_resolve)(void* user, const nd_ipc_message_t* msg),
                                      void* user, uint32_t* out_request_id) {
    return loop_intent_send(loop,
                            destination_endpoint,
                            source_endpoint,
                            msg_type,
                            arg0,
                            arg1,
                            arg2,
                            arg3,
                            on_resolve,
                            user,
                            out_request_id);
}

int32_t wasmos_sys_native_intent_send_with_request_id(
    wasmos_sys_native_event_loop_t* loop, uint32_t destination_endpoint, uint32_t source_endpoint,
    uint32_t request_id, uint32_t msg_type, uint32_t arg0, uint32_t arg1, uint32_t arg2,
    uint32_t arg3, void (*on_resolve)(void* user, const nd_ipc_message_t* msg), void* user) {
    return loop_intent_send_with_request_id(loop,
                                            destination_endpoint,
                                            source_endpoint,
                                            request_id,
                                            msg_type,
                                            arg0,
                                            arg1,
                                            arg2,
                                            arg3,
                                            on_resolve,
                                            user);
}

void wasmos_sys_native_intent_cancel(wasmos_sys_native_event_loop_t* loop, uint32_t request_id) {
    loop_intent_cancel(loop, request_id);
}

int32_t wasmos_sys_native_intent_on_reject(wasmos_sys_native_event_loop_t* loop,
                                           uint32_t request_id,
                                           wasmos_sys_native_intent_reject_fn on_reject) {
    return loop_intent_on_reject(loop, request_id, on_reject);
}

int32_t wasmos_sys_native_event_loop_add_endpoint(wasmos_sys_native_event_loop_t* loop,
                                                  uint32_t endpoint) {
    return loop_add_endpoint(loop, endpoint);
}

int32_t wasmos_sys_native_event_loop_add_doorbell(wasmos_sys_native_event_loop_t* loop,
                                                  uint32_t endpoint,
                                                  wasmos_sys_native_loop_fn on_ring, void* user) {
    return loop_add_doorbell(loop, endpoint, on_ring, user);
}

void wasmos_sys_native_event_loop_cancel_timer(wasmos_sys_native_event_loop_t* loop,
                                               wasmos_sys_native_timer_t* timer) {
    loop_cancel_timer(loop, timer);
}

int32_t wasmos_sys_native_event_loop_add_timer(wasmos_sys_native_event_loop_t* loop,
                                               wasmos_sys_native_timer_t* timer,
                                               uint32_t deadline_ms,
                                               wasmos_sys_native_loop_fn on_expire, void* user) {
    return loop_add_timer(loop, timer, deadline_ms, on_expire, user);
}

int32_t wasmos_sys_native_event_loop_add_hangup_hook(wasmos_sys_native_event_loop_t* loop,
                                                     wasmos_sys_native_hangup_hook_t* hook) {
    return loop_add_hangup_hook(loop, hook);
}

void wasmos_sys_native_event_loop_remove_hangup_hook(wasmos_sys_native_event_loop_t* loop,
                                                     wasmos_sys_native_hangup_hook_t* hook) {
    loop_remove_hangup_hook(loop, hook);
}

int32_t wasmos_sys_native_event_loop_add_park_hook(wasmos_sys_native_event_loop_t* loop,
                                                   wasmos_sys_native_park_hook_t* hook) {
    return loop_add_park_hook(loop, hook);
}

void wasmos_sys_native_event_loop_remove_park_hook(wasmos_sys_native_event_loop_t* loop,
                                                   wasmos_sys_native_park_hook_t* hook) {
    loop_remove_park_hook(loop, hook);
}

int32_t wasmos_sys_native_event_loop_park(wasmos_sys_native_event_loop_t* loop,
                                          uint32_t timeout_ms) {
    if (!loop || !loop->api || !loop->api->sched_current_pid || !loop->api->ipc_select_listen ||
        !loop->api->ipc_select_wait || !loop->api->ipc_select_destroy ||
        (loop->timers && !loop->api->sched_ticks)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    const uint32_t ctx_id = loop->api->sched_current_pid();
    uint32_t timeout = 0;
    if (!loop_park_bound(loop, timeout_ms, &timeout)) {
        return WASMOS_ERR_NONE;
    }
    /* The hooks run before the set is built and the wait is bounded, so an
     * endpoint or doorbell a hook adds is in the set this park waits on, and
     * a timer a hook arms bounds the wait. */
    const bool hooks_ran = loop->park_hooks != 0;
    loop_run_park_hooks(loop);
    if (loop->select_id == WASMOS_SYS_NATIVE_ENDPOINT_NONE ||
        loop->select_generation != loop->endpoint_generation) {
        uint32_t endpoints[1u + WASMOS_SYS_NATIVE_LOOP_EXTRA_ENDPOINTS +
                           WASMOS_SYS_NATIVE_LOOP_DOORBELLS];
        uint32_t count = 0;
        uint32_t select_id = 0;
        if (loop->select_id != WASMOS_SYS_NATIVE_ENDPOINT_NONE) {
            loop->api->ipc_select_destroy(loop->select_id, ctx_id);
            loop->select_id = WASMOS_SYS_NATIVE_ENDPOINT_NONE;
        }
        endpoints[count++] = loop->receiver_endpoint;
        for (uint32_t i = 0; i < loop->extra_count; ++i) {
            endpoints[count++] = loop->extra_endpoints[i];
        }
        for (uint32_t i = 0; i < loop->doorbell_count; ++i) {
            endpoints[count++] = loop->doorbells[i].endpoint;
        }
        const int rc = loop->api->ipc_select_listen(ctx_id, endpoints, count, &select_id);
        if (rc != 0) {
            return rc < 0 ? rc : WASMOS_ERR_LIBSYS_BAD_ARGS;
        }
        loop->select_id = select_id;
        loop->select_generation = loop->endpoint_generation;
    }
    if (hooks_ran && !loop_park_bound(loop, timeout_ms, &timeout)) {
        return WASMOS_ERR_NONE;
    }
    uint32_t ready = 0;
    const int rc = loop->api->ipc_select_wait(loop->select_id, ctx_id, &ready, timeout);
    return rc < 0 ? rc : WASMOS_ERR_NONE;
}

int32_t wasmos_sys_native_event_loop_poll(wasmos_sys_native_event_loop_t* loop, uint32_t budget) {
    uint32_t handled = 0;
    if (!transport_loop_can_receive(loop)) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (budget == 0u) {
        budget = 1u;
    }
    const uint32_t context = transport_loop_context(loop);
    loop_run_timers(loop);
    loop_take_doorbells(loop, context);
    for (uint32_t i = 0; i < budget; ++i) {
        nd_ipc_message_t msg;
        if (!loop_take(loop, context, &msg)) {
            break;
        }
        handled++;
        loop_dispatch(loop, context, &msg);
    }
    return (int32_t)handled;
}
#endif

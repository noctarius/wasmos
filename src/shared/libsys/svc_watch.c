/* svc_watch.c - service-name watches and awaits over a libsys event loop, for
 * the WASM and the native runtime. Contract in wasmos/libsys.h ("service-name
 * watches"), which the native spelling in wasmos/libsys_native.h shares;
 * mechanism in docs/architecture/09-process-and-ipc.md ("Name Watches").
 *
 * Compiled once per runtime. Exactly one define selects the runtime and with
 * it the transport (docs/architecture/14-libsys-and-service-runtime.md,
 * "Shared Sources"):
 *
 *   WASMOS_COROUTINES_RUNTIME_WASM    transport_wasm.h, the wasmos_sys_svc_*
 *                                     records and entry points
 *   WASMOS_COROUTINES_RUNTIME_NATIVE  transport_native.h, the
 *                                     wasmos_sys_native_svc_* ones
 *
 * The define is the coroutine runtime's: an await settles a promise of the
 * coroutine core built for the same runtime, so the two cannot disagree.
 *
 * The public records keep the layouts each runtime's header fixes, and the two
 * differ in how a record says it is unbound or holds no buffer; the record
 * section below maps both onto one set of accessors. Everything after it is
 * the same for both runtimes. */
#if defined(WASMOS_COROUTINES_RUNTIME_WASM) == defined(WASMOS_COROUTINES_RUNTIME_NATIVE)
#error                                                                                             \
    "compile svc_watch.c with exactly one of WASMOS_COROUTINES_RUNTIME_WASM and WASMOS_COROUTINES_RUNTIME_NATIVE"
#endif

/* ---- records ------------------------------------------------------------ */

#if defined(WASMOS_COROUTINES_RUNTIME_WASM)
#include "transport_wasm.h"

typedef wasmos_sys_svc_watch_set_t svc_watch_set_t;
typedef wasmos_sys_svc_watch_t svc_watch_t;
typedef wasmos_sys_svc_await_t svc_await_t;
typedef wasmos_sys_svc_bind_fn svc_bind_fn;
typedef wasmos_sys_svc_fail_fn svc_fail_fn;

/* `endpoint` is -1 until the first bind and after a forget. */
static inline bool svc_watch_bound(const svc_watch_t* watch) {
    return watch->endpoint >= 0;
}
static inline void svc_watch_set_bound(svc_watch_t* watch, transport_endpoint_t endpoint) {
    watch->endpoint = endpoint;
}
static inline void svc_watch_set_unbound(svc_watch_t* watch) {
    watch->endpoint = -1;
}

/* `buffer_id` is -1 while no descriptor buffer is held. */
static inline bool svc_watch_holds_buffer(const svc_watch_t* watch) {
    return watch->buffer_id >= 0;
}
static inline void svc_watch_set_buffer(svc_watch_t* watch, transport_buffer_t buffer) {
    watch->buffer_id = buffer;
}
static inline void svc_watch_set_no_buffer(svc_watch_t* watch) {
    watch->buffer_id = -1;
}
#else
#include "transport_native.h"

typedef wasmos_sys_native_svc_watch_set_t svc_watch_set_t;
typedef wasmos_sys_native_svc_watch_t svc_watch_t;
typedef wasmos_sys_native_svc_await_t svc_await_t;
typedef wasmos_sys_native_svc_bind_fn svc_bind_fn;
typedef wasmos_sys_native_svc_fail_fn svc_fail_fn;

/* `endpoint` is meaningful iff `bound`. */
static inline bool svc_watch_bound(const svc_watch_t* watch) {
    return watch->bound != 0;
}
static inline void svc_watch_set_bound(svc_watch_t* watch, transport_endpoint_t endpoint) {
    watch->endpoint = endpoint;
    watch->bound = 1;
}
static inline void svc_watch_set_unbound(svc_watch_t* watch) {
    watch->bound = 0;
}

/* `buffer_id` is meaningful iff `has_buffer`. */
static inline bool svc_watch_holds_buffer(const svc_watch_t* watch) {
    return watch->has_buffer != 0;
}
static inline void svc_watch_set_buffer(svc_watch_t* watch, transport_buffer_t buffer) {
    watch->buffer_id = buffer;
    watch->has_buffer = 1;
}
static inline void svc_watch_set_no_buffer(svc_watch_t* watch) {
    watch->has_buffer = 0;
}
#endif

/* ---- watches ------------------------------------------------------------ */

/* The packed SVC_IPC_LOOKUP_REQ carries at most this many name bytes. */
#define SVC_WATCH_LOOKUP_NAME_MAX 16u

/* Rounds UP, as the kernel's timer_ms_to_ticks does, so a positive window never
 * becomes a deadline that has already passed. */
static uint32_t svc_watch_ms_to_ticks(int32_t ms) {
    return (uint32_t)(((uint64_t)(uint32_t)ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
}

/* The status a non-RESP reply carries: the packed code in arg1 of an
 * SVC_IPC_ERROR, else SVC_WATCH_BAD_REPLY. */
static int32_t svc_watch_reply_status(const transport_msg_t* msg) {
    if (msg->type == SVC_IPC_ERROR && (int32_t)msg->arg1 < 0) {
        return (int32_t)msg->arg1;
    }
    return WASMOS_ERR_PROC_PM_SVC_WATCH_BAD_REPLY;
}

static void svc_watch_unlink(svc_watch_t* watch) {
    svc_watch_t** link = &watch->set->head;
    while (*link) {
        if (*link == watch) {
            *link = watch->next;
            break;
        }
        link = &(*link)->next;
    }
    watch->next = 0;
}

static void svc_watch_release_buffer(svc_watch_t* watch) {
    if (svc_watch_holds_buffer(watch)) {
        transport_xfer_release(watch->set->loop, watch->buffer_id);
        svc_watch_set_no_buffer(watch);
    }
}

/* Consumes the reply to an UNSUBSCRIBE_NAME, which needs no action. */
static void svc_watch_on_unsubscribed(void* user, const transport_msg_t* msg) {
    (void)user;
    (void)msg;
}

static void svc_watch_stop(svc_watch_t* watch) {
    transport_loop_t* loop;
    if (!watch || !watch->active) {
        return;
    }
    loop = watch->set->loop;
    watch->active = 0;
    svc_watch_unlink(watch);
    if (watch->subscribe_request != 0) {
        transport_intent_cancel(loop, watch->subscribe_request);
        watch->subscribe_request = 0;
    }
    if (watch->lookup_request != 0) {
        transport_intent_cancel(loop, watch->lookup_request);
        watch->lookup_request = 0;
    }
    svc_watch_release_buffer(watch);
    /* Sent even when the subscribe reply has not arrived: the process manager
     * serves one sender's requests in order, so this lands after the subscribe
     * and removes what it created. Unsubscribing a key that does not exist is
     * not an error. A failed send leaves the subscription until this process
     * exits; its events then match no watch and are dropped. */
    (void)transport_intent_send(loop,
                                watch->set->proc_endpoint,
                                loop->receiver_endpoint,
                                SVC_IPC_UNSUBSCRIBE_NAME_REQ,
                                (transport_word_t)loop->receiver_endpoint,
                                (transport_word_t)watch->cookie,
                                0,
                                0,
                                svc_watch_on_unsubscribed,
                                0,
                                0);
}

static void svc_watch_forget(svc_watch_t* watch) {
    if (watch && watch->active) {
        svc_watch_set_unbound(watch);
    }
}

static void svc_watch_fail(svc_watch_t* watch, int32_t status) {
    svc_fail_fn on_fail = watch->on_fail;
    void* user = watch->user;
    svc_watch_stop(watch);
    if (on_fail) {
        on_fail(user, watch, status);
    }
}

/* Reject callback of the subscribe and the lookup: the process manager ended
 * with the request outstanding, so the watch fails with `status`
 * (WASMOS_PEER_GONE). */
static void svc_watch_on_subscribe_rejected(void* user, int32_t status) {
    svc_watch_t* watch = (svc_watch_t*)user;
    watch->subscribe_request = 0;
    svc_watch_fail(watch, status);
}
static void svc_watch_on_lookup_rejected(void* user, int32_t status) {
    svc_watch_t* watch = (svc_watch_t*)user;
    watch->lookup_request = 0;
    svc_watch_fail(watch, status);
}

/* The one path a lookup hit and every name event take: reports `endpoint`
 * when it names an endpoint and differs from the last one reported. */
static void svc_watch_bind(svc_watch_t* watch, transport_endpoint_t endpoint) {
    if (!transport_endpoint_valid(endpoint) ||
        (svc_watch_bound(watch) && endpoint == watch->endpoint)) {
        return;
    }
    svc_watch_set_bound(watch, endpoint);
    watch->has_deadline = 0;
    if (watch->on_bind) {
        watch->on_bind(watch->user, watch, endpoint);
    }
}

static void svc_watch_on_lookup(void* user, const transport_msg_t* msg) {
    svc_watch_t* watch = (svc_watch_t*)user;
    watch->lookup_request = 0;
    if (msg->type != SVC_IPC_LOOKUP_RESP) {
        svc_watch_fail(watch, svc_watch_reply_status(msg));
        return;
    }
    /* An unregistered name is a successful lookup carrying 0xFFFFFFFF; the
     * subscription then reports the first registration. */
    if ((uint32_t)msg->arg0 != 0xFFFFFFFFu) {
        svc_watch_bind(watch, (transport_endpoint_t)msg->arg0);
    }
}

static void svc_watch_on_subscribed(void* user, const transport_msg_t* msg) {
    svc_watch_t* watch = (svc_watch_t*)user;
    transport_loop_t* loop = watch->set->loop;
    transport_word_t args[4];
    transport_request_t request_id = 0;

    watch->subscribe_request = 0;
    svc_watch_release_buffer(watch);
    if (msg->type != SVC_IPC_SUBSCRIBE_NAME_RESP) {
        svc_watch_fail(watch, svc_watch_reply_status(msg));
        return;
    }
    transport_pack_name16(watch->name, args);
    if (transport_intent_send(loop,
                              watch->set->proc_endpoint,
                              loop->receiver_endpoint,
                              SVC_IPC_LOOKUP_REQ,
                              args[0],
                              args[1],
                              args[2],
                              args[3],
                              svc_watch_on_lookup,
                              watch,
                              &request_id) != 0) {
        svc_watch_fail(watch, WASMOS_ERR_PROC_PM_SVC_WATCH_SEND);
        return;
    }
    watch->lookup_request = request_id;
    (void)transport_intent_on_reject(loop, request_id, svc_watch_on_lookup_rejected);
}

/* SVC_IPC_NAME_EVENT handler: routes the event to the watch whose cookie it
 * echoes. An event for no active watch belongs to one that was stopped. Only
 * the process manager sends name events (abi/opcodes.yaml,
 * SVC_IPC_NAME_EVENT): the cookies are small and sequential, so an event from
 * any other source is a stranger's and binds nothing. */
static void svc_watch_on_event(void* user, const transport_msg_t* msg) {
    svc_watch_set_t* set = (svc_watch_set_t*)user;
    if ((transport_endpoint_t)msg->source != set->proc_endpoint ||
        msg->arg0 != SVC_NAME_EVENT_BIND) {
        return;
    }
    for (svc_watch_t* w = set->head; w; w = w->next) {
        if (w->cookie == (uint32_t)msg->arg1) {
            svc_watch_bind(w, (transport_endpoint_t)msg->arg2);
            return;
        }
    }
}

static int32_t svc_watch_set_init(svc_watch_set_t* set, transport_loop_t* loop,
                                  transport_endpoint_t proc_endpoint) {
    if (!set || !loop) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    set->loop = loop;
    set->proc_endpoint = proc_endpoint;
    set->next_cookie = 1;
    set->head = 0;
    return transport_event_register(loop, SVC_IPC_NAME_EVENT, svc_watch_on_event, set);
}

static int32_t svc_watch_start(svc_watch_set_t* set, svc_watch_t* watch, const char* name,
                               int32_t timeout_ms, svc_bind_fn on_bind, svc_fail_fn on_fail,
                               void* user) {
    svc_name_subscribe_desc_t desc;
    transport_loop_t* loop;
    transport_buffer_t buffer = 0;
    transport_request_t request_id = 0;
    uint32_t len;

    if (!set || !transport_ready(set->loop) || !watch || watch->active || !name || timeout_ms < 0) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    len = (uint32_t)strlen(name);
    if (len == 0 || len > SVC_WATCH_LOOKUP_NAME_MAX) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    loop = set->loop;
    memset(watch, 0, sizeof(*watch));
    watch->set = set;
    watch->on_bind = on_bind;
    watch->on_fail = on_fail;
    watch->user = user;
    svc_watch_set_unbound(watch);
    svc_watch_set_no_buffer(watch);
    memcpy(watch->name, name, len + 1u);
    if (set->next_cookie == 0) {
        set->next_cookie = 1;
    }
    watch->cookie = set->next_cookie++;
    /* TODO(#1137): a timed watch is not refused on a native api table without
     * sched_ticks; its clock then reads 0, the deadline never passes, and the
     * watch or await waits forever instead of failing with
     * WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT. */
    if (timeout_ms > 0) {
        watch->deadline_tick = transport_ticks(loop) + svc_watch_ms_to_ticks(timeout_ms);
        watch->has_deadline = 1;
    }

    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_NAME_SUBSCRIBE_DESC_VERSION;
    desc.notify_endpoint = (uint32_t)loop->receiver_endpoint;
    desc.cookie = watch->cookie;
    memcpy(desc.name, name, len + 1u);
    if (transport_xfer_stage(loop, &desc, (uint32_t)sizeof(desc), &buffer) != 0) {
        return WASMOS_ERR_PROC_PM_SVC_WATCH_NO_BUFFER;
    }
    svc_watch_set_buffer(watch, buffer);
    if (transport_intent_send(loop,
                              set->proc_endpoint,
                              loop->receiver_endpoint,
                              SVC_IPC_SUBSCRIBE_NAME_REQ,
                              (transport_word_t)buffer,
                              0,
                              (transport_word_t)sizeof(desc),
                              0,
                              svc_watch_on_subscribed,
                              watch,
                              &request_id) != 0) {
        svc_watch_release_buffer(watch);
        return WASMOS_ERR_PROC_PM_SVC_WATCH_SEND;
    }
    watch->subscribe_request = request_id;
    (void)transport_intent_on_reject(loop, request_id, svc_watch_on_subscribe_rejected);
    watch->active = 1;
    watch->next = set->head;
    set->head = watch;
    return 0;
}

/* Restarts the walk after every failure, because failing a watch unlinks it and
 * its callback may start or stop others. A set whose loop cannot carry the
 * transport never started a watch. */
static void svc_watch_set_expire(svc_watch_set_t* set) {
    uint32_t now;
    int expired;
    if (!set || !transport_ready(set->loop)) {
        return;
    }
    now = transport_ticks(set->loop);
    do {
        expired = 0;
        for (svc_watch_t* w = set->head; w; w = w->next) {
            /* Wrap-safe: the tick counter is 32 bits. */
            if (w->has_deadline && (int32_t)(now - w->deadline_tick) >= 0) {
                svc_watch_fail(w, WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT);
                expired = 1;
                break;
            }
        }
    } while (expired);
}

/* ---- awaits ------------------------------------------------------------- */

static void svc_await_on_bind(void* user, svc_watch_t* watch, transport_endpoint_t endpoint) {
    svc_await_t* await = (svc_await_t*)user;
    svc_watch_stop(watch);
    (void)wasmos_promise_resolve(&await->promise, (uintptr_t)(uint32_t)endpoint);
}

static void svc_await_on_fail(void* user, svc_watch_t* watch, int32_t status) {
    svc_await_t* await = (svc_await_t*)user;
    (void)watch;
    (void)wasmos_promise_reject(&await->promise, status);
}

static wasmos_future_t* svc_await_start(svc_watch_set_t* set, svc_await_t* await, const char* name,
                                        int32_t timeout_ms) {
    int32_t rc;
    if (!set || !await || await->watch.active) {
        return 0;
    }
    wasmos_future_init(&await->future, &await->promise);
    rc = svc_watch_start(
        set, &await->watch, name, timeout_ms, svc_await_on_bind, svc_await_on_fail, await);
    if (rc == WASMOS_ERR_LIBSYS_BAD_ARGS) {
        return 0;
    }
    if (rc != 0) {
        (void)wasmos_promise_reject(&await->promise, rc);
    }
    return &await->future;
}

/* ---- entry points ------------------------------------------------------- */

#if defined(WASMOS_COROUTINES_RUNTIME_WASM)
int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint) {
    return svc_watch_set_init(set, loop, proc_endpoint);
}

int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    return svc_watch_start(set, watch, name, timeout_ms, on_bind, on_fail, user);
}

void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    svc_watch_stop(watch);
}

void wasmos_sys_svc_watch_forget(wasmos_sys_svc_watch_t* watch) {
    svc_watch_forget(watch);
}

void wasmos_sys_svc_watch_set_expire(wasmos_sys_svc_watch_set_t* set) {
    svc_watch_set_expire(set);
}

wasmos_future_t* wasmos_sys_svc_await_start(wasmos_sys_svc_watch_set_t* set,
                                            wasmos_sys_svc_await_t* await, const char* name,
                                            int32_t timeout_ms) {
    return svc_await_start(set, await, name, timeout_ms);
}
#else
int32_t wasmos_sys_native_svc_watch_set_init(wasmos_sys_native_svc_watch_set_t* set,
                                             wasmos_sys_native_event_loop_t* loop,
                                             uint32_t proc_endpoint) {
    return svc_watch_set_init(set, loop, proc_endpoint);
}

int32_t wasmos_sys_native_svc_watch_start(wasmos_sys_native_svc_watch_set_t* set,
                                          wasmos_sys_native_svc_watch_t* watch, const char* name,
                                          int32_t timeout_ms, wasmos_sys_native_svc_bind_fn on_bind,
                                          wasmos_sys_native_svc_fail_fn on_fail, void* user) {
    return svc_watch_start(set, watch, name, timeout_ms, on_bind, on_fail, user);
}

void wasmos_sys_native_svc_watch_stop(wasmos_sys_native_svc_watch_t* watch) {
    svc_watch_stop(watch);
}

void wasmos_sys_native_svc_watch_forget(wasmos_sys_native_svc_watch_t* watch) {
    svc_watch_forget(watch);
}

void wasmos_sys_native_svc_watch_set_expire(wasmos_sys_native_svc_watch_set_t* set) {
    svc_watch_set_expire(set);
}

wasmos_future_t* wasmos_sys_native_svc_await_start(wasmos_sys_native_svc_watch_set_t* set,
                                                   wasmos_sys_native_svc_await_t* await,
                                                   const char* name, int32_t timeout_ms) {
    return svc_await_start(set, await, name, timeout_ms);
}
#endif

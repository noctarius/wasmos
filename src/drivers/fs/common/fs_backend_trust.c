/* fs_backend_trust.c - what an fs backend believes, and from whom. Contract in
 * fs_backend_trust.h; the rule is docs/architecture/33-completion-ports.md,
 * "What a backend believes, and from whom". */
#include "fs_backend_trust.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

void fsbt_init(fs_backend_trust_t* t, const fsbt_ops_t* ops, void* user,
               wasmos_sys_chan_service_t* svc, uint32_t reserve) {
    memset(t, 0, sizeof(*t));
    t->ops = ops;
    t->user = user;
    t->svc = svc;
    t->reserve = reserve ? reserve : FSBT_RESERVE_DEFAULT;
    t->pool = FSBT_POOL;
    t->holder_endpoint = -1;
    t->proc_endpoint = -1;
    t->reply_endpoint = -1;
    t->subscribe_buffer = -1;
    t->next_request = FSBT_HAND_REQUEST_BASE;
}

void fsbt_limits(wasmos_sys_chan_limits_t* out, uint32_t reserve) {
    memset(out, 0, sizeof(*out));
    out->protocol = (uint32_t)CHAN_PROTOCOL_FS;
    out->sq_bytes = FSBT_LIMIT_SQ_BYTES;
    out->cq_entries = FSBT_LIMIT_CQ_ENTRIES;
    out->inline_bytes = FSBT_LIMIT_INLINE_BYTES;
    out->max_request = FSBT_LIMIT_MAX_REQUEST;
    out->channels = reserve ? reserve : FSBT_RESERVE_DEFAULT;
}

int fsbt_bound(const fs_backend_trust_t* t) {
    return t->holder_context != 0u;
}

int fsbt_is_ready(const fs_backend_trust_t* t) {
    return t->ready != 0u;
}

fs_backend_trust_t* fsbt_create(const fsbt_ops_t* ops, void* user, wasmos_sys_chan_service_t* svc,
                                uint32_t reserve) {
    fs_backend_trust_t* t = malloc(sizeof(*t));
    if (t) {
        fsbt_init(t, ops, user, svc, reserve);
    }
    return t;
}

static void fsbt_resume(fs_backend_trust_t* t) {
    if (t->svc) {
        wasmos_sys_chan_service_resume(t->svc);
    }
}

/* Answer `info`, judged against the binding now in force. */
static void fsbt_answer(fs_backend_trust_t* t, const fsbt_info_t* info) {
    int from_holder = t->holder_context != 0u && info->context == t->holder_context;
    if (from_holder) {
        t->mount_owner = info->context;
    }
    if (t->ops && t->ops->answer_info) {
        t->ops->answer_info(t->user, info, from_holder);
    }
    if (from_holder && !t->ready) {
        t->ready = 1;
        if (t->ops && t->ops->ready) {
            t->ops->ready(t->user);
        }
    }
}

/* --- the binding --- */

void fsbt_bind(fs_backend_trust_t* t, int32_t endpoint) {
    if (endpoint < 0 || endpoint == t->holder_endpoint) {
        return;
    }
    /* Names are never removed: a name whose holder died still names its dead
     * endpoint, whose owner query fails. That binds nothing; the next
     * registration's event does. */
    int32_t owner = wasmos_ipc_endpoint_owner(endpoint);
    if (owner <= 0) {
        return;
    }
    t->holder_endpoint = endpoint;
    t->holder_context = (uint32_t)owner;
    /* The mount owner is named again by the new holder's BACKEND_INFO. */
    t->mount_owner = 0;
    /* In arrival order. Answering runs backend code, which may receive and
     * pass in another BACKEND_INFO; bound now, that one is answered at once. */
    while (t->held_count > 0u) {
        fsbt_info_t info = t->held[0];
        memmove(&t->held[0], &t->held[1], (size_t)(t->held_count - 1u) * sizeof(t->held[0]));
        t->held_count--;
        fsbt_answer(t, &info);
    }
    fsbt_resume(t);
}

static void fsbt_hand_restart(fs_backend_trust_t* t);
static void fsbt_watch_restart(fs_backend_trust_t* t);

void fsbt_on_hangup(fs_backend_trust_t* t, uint32_t arg0, uint32_t arg1) {
    if (!fsbt_bound(t)) {
        return;
    }
    int holder = 0;
    if (arg0 == WASMOS_SYS_CHAN_NO_ENDPOINT) {
        /* A former holder's late hangup names a context that is no longer the
         * holder's and changes nothing. */
        holder = arg1 == t->holder_context;
    } else {
        holder = arg0 == (uint32_t)t->holder_endpoint;
    }
    if (!holder) {
        return;
    }
    t->holder_endpoint = -1;
    t->holder_context = 0;
    t->mount_owner = 0;
    if (t->resolve == FSBT_RESOLVE_HAND) {
        fsbt_hand_restart(t);
    } else if (t->resolve == FSBT_RESOLVE_WATCH) {
        fsbt_watch_restart(t);
    }
}

/* --- by hand --- */

static int32_t fsbt_next_request(fs_backend_trust_t* t) {
    int32_t id = t->next_request++;
    if (t->next_request < FSBT_HAND_REQUEST_BASE) {
        t->next_request = FSBT_HAND_REQUEST_BASE;
    }
    return id;
}

static void fsbt_release_subscribe_buffer(fs_backend_trust_t* t) {
    if (t->subscribe_buffer >= 0) {
        (void)wasmos_xfer_buffer_release(t->subscribe_buffer);
        t->subscribe_buffer = -1;
    }
}

/* SVC_IPC_SUBSCRIBE_NAME_REQ for `fs.vfs`, events to the reply endpoint. The
 * process manager reads the descriptor from the backend's own buffer while
 * handling the request; the buffer is released at the answer. Returns 0 when
 * sent. */
static int fsbt_send_subscribe(fs_backend_trust_t* t) {
    svc_name_subscribe_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_NAME_SUBSCRIBE_DESC_VERSION;
    desc.notify_endpoint = (uint32_t)t->reply_endpoint;
    desc.cookie = FSBT_HAND_COOKIE;
    memcpy(desc.name, FSBT_HOLDER_NAME, sizeof(FSBT_HOLDER_NAME));
    int32_t buffer = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (buffer < 0) {
        return -1;
    }
    int32_t id = fsbt_next_request(t);
    if (wasmos_ipc_send(t->proc_endpoint,
                        t->reply_endpoint,
                        SVC_IPC_SUBSCRIBE_NAME_REQ,
                        id,
                        buffer,
                        0,
                        (int32_t)sizeof(desc),
                        0) != 0) {
        (void)wasmos_xfer_buffer_release(buffer);
        return -1;
    }
    t->subscribe_buffer = buffer;
    t->subscribe_request = id;
    return 0;
}

/* SVC_IPC_LOOKUP_REQ for `fs.vfs`: the binding that predates the
 * subscription. Returns 0 when sent. */
static int fsbt_send_lookup(fs_backend_trust_t* t) {
    int32_t name[4];
    wasmos_ipc_pack_name16(FSBT_HOLDER_NAME, name);
    int32_t id = fsbt_next_request(t);
    if (wasmos_ipc_send(t->proc_endpoint,
                        t->reply_endpoint,
                        SVC_IPC_LOOKUP_REQ,
                        id,
                        name[0],
                        name[1],
                        name[2],
                        name[3]) != 0) {
        return -1;
    }
    t->lookup_request = id;
    return 0;
}

void fsbt_hand_turn(fs_backend_trust_t* t) {
    if (t->resolve != FSBT_RESOLVE_HAND) {
        return;
    }
    if (t->hold_turn) {
        t->hold_turn = 0;
        return;
    }
    if (t->subscribe_owed && t->subscribe_request == 0 && fsbt_send_subscribe(t) == 0) {
        t->subscribe_owed = 0;
    }
    if (t->lookup_owed && t->lookup_request == 0 && fsbt_send_lookup(t) == 0) {
        t->lookup_owed = 0;
    }
}

/* Subscribe again, then look up again once that is accepted. The key
 * (reply endpoint, cookie) is the same, so a subscription that still exists
 * is re-targeted, not doubled (abi/opcodes.yaml, SVC_IPC_SUBSCRIBE_NAME_REQ). */
static void fsbt_hand_restart(fs_backend_trust_t* t) {
    t->subscribe_owed = 1;
    t->lookup_owed = 0;
    fsbt_hand_turn(t);
}

void fsbt_hand_start(fs_backend_trust_t* t, int32_t proc_endpoint, int32_t reply_endpoint) {
    t->resolve = FSBT_RESOLVE_HAND;
    t->proc_endpoint = proc_endpoint;
    t->reply_endpoint = reply_endpoint;
    fsbt_hand_restart(t);
}

int fsbt_hand_on_message(fs_backend_trust_t* t, const wasmos_ipc_message_t* msg) {
    if (t->resolve != FSBT_RESOLVE_HAND || !msg) {
        return 0;
    }
    /* Every message of the resolution comes from the process manager: the
     * event's cookie is public and the request ids are predictable, so the
     * source is what tells the process manager's from a stranger's. */
    if (msg->source != t->proc_endpoint) {
        return 0;
    }
    if (msg->type == SVC_IPC_NAME_EVENT) {
        if ((uint32_t)msg->arg1 != FSBT_HAND_COOKIE) {
            return 0;
        }
        if (msg->arg0 == SVC_NAME_EVENT_BIND) {
            fsbt_bind(t, msg->arg2);
        }
        return 1;
    }
    if (t->subscribe_request != 0 && msg->request_id == t->subscribe_request &&
        (msg->type == SVC_IPC_SUBSCRIBE_NAME_RESP || msg->type == SVC_IPC_ERROR)) {
        t->subscribe_request = 0;
        fsbt_release_subscribe_buffer(t);
        if (msg->type == SVC_IPC_SUBSCRIBE_NAME_RESP) {
            /* The lookup follows every accepted (re-)subscription, so a
             * binding made before it is found. */
            t->lookup_owed = 1;
        } else {
            t->subscribe_owed = 1;
            t->hold_turn = 1;
        }
        return 1;
    }
    if (t->lookup_request != 0 && msg->request_id == t->lookup_request &&
        (msg->type == SVC_IPC_LOOKUP_RESP || msg->type == SVC_IPC_ERROR)) {
        t->lookup_request = 0;
        if (msg->type == SVC_IPC_ERROR) {
            t->lookup_owed = 1;
            t->hold_turn = 1;
        } else if ((uint32_t)msg->arg0 != 0xFFFFFFFFu) {
            /* An unregistered name answers 0xFFFFFFFF; the subscription then
             * reports the first registration. */
            fsbt_bind(t, msg->arg0);
        }
        return 1;
    }
    return 0;
}

/* --- through the libsys service watch --- */

static void fsbt_watch_on_bind(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)watch;
    fsbt_bind((fs_backend_trust_t*)user, endpoint);
}

static void fsbt_watch_expired(void* user);

/* The watch is stopped when this runs (libsys.h); it starts again from the
 * loop's timer, not from inside the failure. */
static void fsbt_watch_on_fail(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    fs_backend_trust_t* t = (fs_backend_trust_t*)user;
    (void)watch;
    (void)status;
    (void)wasmos_sys_event_loop_add_timer(
        t->watch_set->loop, &t->watch_retry, FSBT_WATCH_RETRY_MS, fsbt_watch_expired, t);
}

static void fsbt_watch_begin(fs_backend_trust_t* t) {
    memset(&t->watch, 0, sizeof(t->watch));
    if (wasmos_sys_svc_watch_start(t->watch_set,
                                   &t->watch,
                                   FSBT_HOLDER_NAME,
                                   0,
                                   fsbt_watch_on_bind,
                                   fsbt_watch_on_fail,
                                   t) != 0) {
        fsbt_watch_on_fail(t, &t->watch, 0);
    }
}

static void fsbt_watch_expired(void* user) {
    fsbt_watch_begin((fs_backend_trust_t*)user);
}

/* Stop and start: the new watch subscribes and looks up again, and reports
 * whatever it finds, the endpoint the old one last reported included. */
static void fsbt_watch_restart(fs_backend_trust_t* t) {
    wasmos_sys_event_loop_cancel_timer(t->watch_set->loop, &t->watch_retry);
    wasmos_sys_svc_watch_stop(&t->watch);
    fsbt_watch_begin(t);
}

int32_t fsbt_watch_start(fs_backend_trust_t* t, wasmos_sys_svc_watch_set_t* set) {
    if (!t || !set || !set->loop) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    t->resolve = FSBT_RESOLVE_WATCH;
    t->watch_set = set;
    fsbt_watch_begin(t);
    return 0;
}

int32_t fsbt_watch_start_loop(fs_backend_trust_t* t, wasmos_sys_event_loop_t* loop,
                              int32_t proc_endpoint) {
    if (!t || !loop) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    int32_t rc = wasmos_sys_svc_watch_set_init(&t->own_set, loop, proc_endpoint);
    if (rc != 0) {
        return rc;
    }
    return fsbt_watch_start(t, &t->own_set);
}

/* --- channels --- */

int32_t fsbt_on_open(fs_backend_trust_t* t, const wasmos_sys_chan_svc_chan_t* chan,
                     uint32_t context) {
    if (!fsbt_bound(t)) {
        return WASMOS_SYS_CHAN_DEFER;
    }
    uint8_t reserve = 0;
    if (context == t->holder_context) {
        /* A new holder waits for its predecessor's channels to drop: the
         * reserve and the backend's memory are sized for one holder. */
        if (t->reserve_used > 0u && t->reserve_context != context) {
            return WASMOS_SYS_CHAN_DEFER;
        }
        if (t->reserve_used >= t->reserve) {
            return WASMOS_NOMEM;
        }
        reserve = 1;
    } else if (t->pool_used >= t->pool) {
        return WASMOS_NOMEM;
    }
    if (t->chan_count == t->chan_cap) {
        uint32_t cap = t->chan_cap ? t->chan_cap * 2u : 8u;
        void* grown = realloc(t->chans, (size_t)cap * sizeof(t->chans[0]));
        if (!grown) {
            return WASMOS_NOMEM;
        }
        t->chans = grown;
        t->chan_cap = cap;
    }
    t->chans[t->chan_count].chan = chan;
    t->chans[t->chan_count].context = context;
    t->chans[t->chan_count].reserve = reserve;
    t->chan_count++;
    if (reserve) {
        t->reserve_context = context;
        t->reserve_used++;
    } else {
        t->pool_used++;
    }
    return 0;
}

void fsbt_on_drop(fs_backend_trust_t* t, const wasmos_sys_chan_svc_chan_t* chan) {
    for (uint32_t i = 0; i < t->chan_count; ++i) {
        if (t->chans[i].chan != chan) {
            continue;
        }
        uint8_t reserve = t->chans[i].reserve;
        t->chans[i] = t->chans[t->chan_count - 1u];
        t->chan_count--;
        if (!reserve) {
            t->pool_used--;
            return;
        }
        t->reserve_used--;
        if (t->reserve_used == 0u) {
            uint32_t former = t->reserve_context;
            t->reserve_context = 0;
            /* The last channel of a former holder: the new holder's offers
             * deferred behind it go now. */
            if (former != t->holder_context) {
                fsbt_resume(t);
            }
        }
        return;
    }
}

/* --- what is believed --- */

int32_t fsbt_backend_info(fs_backend_trust_t* t, const fsbt_info_t* info) {
    if (fsbt_bound(t)) {
        fsbt_answer(t, info);
        return 0;
    }
    /* One held per context, the newest: the list is bounded by the contexts
     * that ask, not by how often one asks. The one replaced is answered now,
     * as any answer before the bind is (not from the holder). */
    for (uint32_t i = 0; i < t->held_count; ++i) {
        if (t->held[i].context == info->context) {
            fsbt_info_t old = t->held[i];
            memmove(&t->held[i],
                    &t->held[i + 1u],
                    (size_t)(t->held_count - i - 1u) * sizeof(t->held[0]));
            t->held[t->held_count - 1u] = *info;
            if (t->ops && t->ops->answer_info) {
                t->ops->answer_info(t->user, &old, 0);
            }
            return 0;
        }
    }
    if (t->held_count == t->held_cap) {
        uint32_t cap = t->held_cap ? t->held_cap * 2u : 4u;
        void* grown = realloc(t->held, (size_t)cap * sizeof(t->held[0]));
        if (!grown) {
            if (t->ops && t->ops->answer_info) {
                t->ops->answer_info(t->user, info, 0);
            }
            return WASMOS_NOMEM;
        }
        t->held = grown;
        t->held_cap = cap;
    }
    t->held[t->held_count++] = *info;
    return 0;
}

uint32_t fsbt_opener_of(const fs_backend_trust_t* t, uint32_t context, uint32_t claimed) {
    return fsbt_bound(t) && context == t->holder_context ? claimed : 0u;
}

int fsbt_may_unmount(const fs_backend_trust_t* t, uint32_t context) {
    return t->mount_owner != 0u && context == t->mount_owner;
}

int32_t fsbt_may_serve(const fs_backend_trust_t* t, uint32_t context) {
    if (!fsbt_bound(t)) {
        return WASMOS_SYS_CHAN_DEFER;
    }
    return context == t->holder_context ? 0 : WASMOS_ERR_FS_NOT_AUTHORIZED;
}

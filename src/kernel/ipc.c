#include "idtable.h"
#include "serial.h" /* serial_printf_unlocked, for the diagnostics below */
#include "ipc.h"
#include "list.h"
#include "process.h"
#include "thread.h"
#include "sync/spinlock.h"
#include "paging.h"
#include "stdlib.h"
#include "string.h"

#include "sched_event.h"
#include "poll.h"
#include "kpanic.h"
#include "kmem.h"

/*
 * The kernel IPC layer keeps transport deliberately small: fixed-size endpoint
 * tables, bounded queues, context ownership checks, and optional notification
 * counters. Higher-level protocols are built entirely in drivers and services.
 */

/* A kernel message owed to `destination`: a WASMOS_IPC_HANGUP, a child
 * lifecycle event reserved with ipc_owed_reserve, a reply reserved with
 * ipc_reply_reserve, a borrow offer reserved with ipc_offer_reserve, or a
 * kernel request sent with ipc_kernel_send_owed.
 *
 * Allocated when the obligation is created -- an endpoint's first send to a
 * destination, ipc_context_watch[_once], ipc_owed_reserve, ipc_reply_reserve,
 * ipc_offer_reserve or ipc_kernel_send_owed -- and never at delivery,
 * so the message cannot go undelivered for want of memory or queue space. It
 * lives on exactly one list at a time: the owing side's (an endpoint's
 * contacts, the context watches, a process's watch slot, or the server's record
 * of the request a reply answers), then the teardown batch, then the
 * destination's pending list if its ring had no room. It is
 * freed once its message is in a ring, or when the destination itself is gone
 * or has changed owner. */
struct ipc_owed {
    struct ipc_owed* next;
    uint32_t destination;
    /* The context that must still own `destination` at delivery, so a recycled
     * endpoint id never receives another owner's event. 0 accepts any owner. */
    uint32_t destination_owner;
    /* The context whose release delivers a hangup; context watches are matched
     * on it. Unused by a reserved lifecycle event. */
    uint32_t owner_context_id;
    uint32_t type;
    uint32_t source;
    /* The request a reserved reply answers, or a kernel owed request's own id;
     * 0 for every other owed message. */
    uint32_t request_id;
    /* 1 for a reserved reply: counted in the destination's replies_owed until it
     * enters the destination's ring or is cancelled. */
    uint32_t reply;
    /* A borrow offer's lender context, counted in the destination's offers
     * until the offer enters the destination's ring or is cancelled; 0 for
     * every other owed message. */
    uint32_t offer_lender;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
};

typedef struct {
    /* First, as idtable requires: id, owner_context_id and in_use live here. */
    idtable_header_t header;
    ipc_endpoint_type_t type;
    ksync_spinlock_t lock;
    ipc_message_t queue[IPC_QUEUE_SLOTS];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t notify_count;
    /* Sends this endpoint refused because its queue was full, and the last one.
     * Written under this endpoint's own lock by the refusing send, read by the
     * diagnostics.  Kept here rather than in a global ring so a busy endpoint
     * cannot evict a quiet one's record -- and so the write needs no atomics. */
    uint32_t refused_count;
    uint32_t last_refused_type;
    uint32_t last_refused_request_id;
    uint32_t last_refused_source;
    sched_event_t event;        /* supports N waiters */
    poll_struct_t* poll_struct; /* lazily allocated; notified on send */
    /* NOTIFICATION endpoints only: the contexts besides the owner and the
     * kernel that may raise it (ipc_notify_grant), one uint32_t context id per
     * element, at most IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX. Initialised by the
     * first grant (ops is NULL before), destroyed by the endpoint's teardown,
     * and pruned of a released context by ipc_endpoints_drop_dead_peers_locked.
     * grants and grant_count are read and written under this endpoint's lock
     * (docs/architecture/09-process-and-ipc.md, "Notify Grants: Peer
     * Doorbells"). */
    list_t grants;
    uint32_t grant_count;
    /* MESSAGE endpoints only: the borrow offers reserved toward this endpoint
     * that have not entered its ring, one ipc_offer_count_t per lender context
     * with a non-zero count, each count at most IPC_OFFERS_OWED_MAX.
     * Initialised by the first offer (ops is NULL before), destroyed by the
     * endpoint's teardown; read and written under this endpoint's lock
     * (docs/architecture/33-completion-ports.md, "What bounds offers"). */
    list_t offers;
    /* The hangups this endpoint's teardown owes, one per live destination it
     * has sent to; a destination's release drops its records here
     * (ipc_endpoints_drop_dead_peers_locked). Recording it under the DESTINATION's lock is
     * impossible -- that would need two endpoint locks -- so it is recorded under this endpoint's
     * own lock by ipc_endpoint_note_contact, after the send completes. */
    ipc_owed_t* contacts;
    uint32_t contact_count;
    /* Set when a destination could not be recorded because its record could
     * not be allocated. Reported at teardown, because the
     * consequence -- that destination never hears this endpoint die, and holds
     * its state -- is otherwise invisible. */
    uint32_t contacts_overflowed;
    /* Owed messages (ipc_owed_t) to this endpoint that found its ring full,
     * oldest first. Non-empty only while the ring holds IPC_QUEUE_SLOTS
     * messages: each receive moves the oldest into the slot it freed, so a
     * pending message still arrives after everything queued before it. */
    ipc_owed_t* pending_head;
    ipc_owed_t* pending_tail;
    /* Reserved replies owed TO this endpoint that have not entered its ring:
     * held by a server for a request it has not answered yet, or posted and
     * waiting on pending_head. Written under this endpoint's lock; read by
     * ipc_send_from under the table lock alone, when this endpoint is the
     * source of a request to a reply-reserving server, so every access is
     * atomic. */
    uint32_t replies_owed;
    /* Set by ipc_endpoint_reserve_replies: the types this endpoint's server
     * answers with reserved replies, so a request of one from a sender owed
     * IPC_REPLIES_OWED_MAX of them is refused. NULL for an ordinary endpoint.
     * Written and read under this endpoint's lock. */
    ipc_reply_request_fn reply_requests;
} ipc_endpoint_t;

/* Select-set: watches up to IPC_SELECT_EPS_MAX endpoints simultaneously. */
typedef struct ipc_select {
    /* First, as idtable requires: id, owner_context_id and in_use live here. */
    idtable_header_t header;
    sched_event_t event;
    /* ready_ep is protected by event.lock, not a separate lock.  Keeping
     * event.lock as the single authority for both the wait_list and ready_ep
     * prevents the SMP lost-wakeup: ipc_select_signal() sets ready_ep and
     * calls sched_event_wake_one() under the same event.lock that
     * ipc_select_wait() holds across the "check ready_ep → add to wait_list"
     * critical section, so a signal can never slip between the check and the
     * enqueue. */
    uint32_t ready_ep; /* endpoint that triggered the wake */
    uint32_t ep_ids[IPC_SELECT_EPS_MAX];
    uint32_t ep_count;
    /* Where the next readiness scan starts, so a permanently readable endpoint
     * cannot monopolise every report and starve the rest of the set.  Protected
     * by g_select_table_lock, the lock the scan itself runs under. */
    uint32_t scan_cursor;
} ipc_select_t;

/* One lender's offers in flight toward one endpoint (ipc_endpoint_t.offers). */
typedef struct {
    uint32_t lender;
    uint32_t in_flight;
} ipc_offer_count_t;

static idtable_t g_select_table;
static ksync_spinlock_t g_select_table_lock;
static void ipc_select_teardown(void* elem, void* user);

static idtable_t g_endpoint_table;
static ksync_spinlock_t g_endpoint_table_lock;

/* Hangups owed by contexts rather than by one of their endpoints
 * (ipc_context_watch, ipc_context_watch_once). A record's destination_owner is
 * 0 for ipc_context_watch and the destination's owner for
 * ipc_context_watch_once, whose release discards it. Protected by
 * g_endpoint_table_lock, under which ipc_endpoints_release_owner already
 * runs. */
static ipc_owed_t* g_context_watches;
/* Callers' awaits (ipc_peer_await): one record per (waiter, awaited endpoint)
 * pair, its destination the waiter, arg0 the awaited endpoint and
 * owner_context_id that endpoint's owner. It grows with the pairs whose two
 * sides both live, as the contact lists grow with live destinations: the
 * release of either side takes the record out. Protected by
 * g_endpoint_table_lock. */
static ipc_owed_t* g_peer_awaits;

/* Describe the wait a blocked thread is sitting in, from its event alone.
 *
 * A thread's wait_event points INTO the object that owns it -- an endpoint's or
 * a select-set's embedded sched_event_t -- and sched_event_t::type says which,
 * so the owner is recoverable without walking the id table.  That matters
 * because the caller is the NMI diagnostic path, which must take no locks.
 *
 * Fills out_id with the endpoint or select id and out_count with the endpoint's
 * queued-message count (0 for a select).  For a select set, up to `watch_max`
 * watched endpoint ids and their queue counts are written to out_watch_ids /
 * out_watch_counts and the number written is returned through out_watched.
 *
 * Returns IPC_DIAG_WAIT_ENDPOINT, IPC_DIAG_WAIT_SELECT, or -1 when the event is
 * neither (a join, futex, mutex or timer wait).
 *
 * The point of the queue count: a blocked owner whose endpoint holds a message
 * is a lost wake -- the send happened and the receiver was never made runnable.
 * An empty queue everywhere means nobody sent, which is a deadlock instead. */
int ipc_diag_wait_info(const void* event, uint32_t* out_id, uint32_t* out_count,
                       uint32_t* out_owner, uint32_t watch_max, uint32_t* out_watch_ids,
                       uint32_t* out_watch_counts, uint32_t* out_watched) {
    const sched_event_t* ev = (const sched_event_t*)event;
    if (out_watched) {
        *out_watched = 0;
    }
    if (!ev) {
        return -1;
    }
    if (ev->type == SCHED_EVENT_TYPE_IPC) {
        const ipc_endpoint_t* ep =
            (const ipc_endpoint_t*)(const void*)((const char*)ev - offsetof(ipc_endpoint_t, event));
        if (out_id) {
            *out_id = ep->header.id;
        }
        if (out_count) {
            *out_count = ep->count;
        }
        if (out_owner) {
            *out_owner = ep->header.owner_context_id;
        }
        return IPC_DIAG_WAIT_ENDPOINT;
    }
    if (ev->type == SCHED_EVENT_TYPE_SELECT) {
        const ipc_select_t* sel =
            (const ipc_select_t*)(const void*)((const char*)ev - offsetof(ipc_select_t, event));
        if (out_id) {
            *out_id = sel->header.id;
        }
        if (out_count) {
            *out_count = 0;
        }
        if (out_owner) {
            *out_owner = sel->header.owner_context_id;
        }
        uint32_t written = 0;
        for (uint32_t i = 0; i < sel->ep_count && written < watch_max; ++i) {
            uint32_t id = sel->ep_ids[i];
            if (id == IPC_ENDPOINT_NONE) {
                continue;
            }
            const ipc_endpoint_t* ep = (const ipc_endpoint_t*)idtable_get(&g_endpoint_table, id);
            if (out_watch_ids) {
                out_watch_ids[written] = id;
            }
            if (out_watch_counts) {
                out_watch_counts[written] = ep ? ep->count : 0u;
            }
            written++;
        }
        if (out_watched) {
            *out_watched = written;
        }
        return IPC_DIAG_WAIT_SELECT;
    }
    return -1;
}

/*
 * Returns the endpoint with ep->lock held.  The caller must call
 * ksync_spinlock_unlock(&ep->lock) when done.  Lock order: g_endpoint_table_lock ->
 * ep->lock.  ep->lock is acquired under g_endpoint_table_lock so that
 * ipc_endpoints_release_owner cannot remove the endpoint between the lookup
 * and the caller's first use.
 */
static ipc_endpoint_t* ipc_endpoint_get(uint32_t endpoint_id) {
    if (endpoint_id == 0 || endpoint_id == IPC_ENDPOINT_NONE) {
        return 0;
    }
    ksync_spinlock_lock(&g_endpoint_table_lock);
    ipc_endpoint_t* ep = (ipc_endpoint_t*)idtable_get(&g_endpoint_table, endpoint_id);
    if (ep) {
        /* ep->lock is taken while the table lock is still held, which is the
         * ordering that stops a release from removing the endpoint between the
         * lookup and the caller's first use. idtable does not do this for us on
         * purpose: the order is this file's to decide. */
        ksync_spinlock_lock(&ep->lock);
    }
    ksync_spinlock_unlock(&g_endpoint_table_lock);
    return ep; /* returned with ep->lock held, or NULL */
}

/*
 * Reads the owner context ID of an endpoint, and the reserved replies it is
 * owed, under the table lock only. Used by ipc_send_from for source checks that
 * must not hold ep->lock simultaneously (which would require a second nested
 * endpoint lock). The table lock keeps the element from being freed while it is
 * read; replies_owed is read atomically because its writers hold ep->lock
 * instead. Returns 0 for an endpoint that does not exist.
 */
static uint32_t ipc_endpoint_owner_context(uint32_t endpoint_id, uint32_t* out_replies_owed) {
    *out_replies_owed = 0;
    if (endpoint_id == 0 || endpoint_id == IPC_ENDPOINT_NONE) {
        return 0;
    }
    ksync_spinlock_lock(&g_endpoint_table_lock);
    ipc_endpoint_t* ep = (ipc_endpoint_t*)idtable_get(&g_endpoint_table, endpoint_id);
    const uint32_t ctx = ep ? ep->header.owner_context_id : 0u;
    if (ep) {
        *out_replies_owed = __atomic_load_n(&ep->replies_owed, __ATOMIC_RELAXED);
    }
    ksync_spinlock_unlock(&g_endpoint_table_lock);
    return ctx;
}

/* Brings both object tables up.  Call once, before any other entry point in this
 * file; a table that fails to initialise is a kpanic rather than an error return
 * because every IPC path below would otherwise dereference an unbuilt store. */
void ipc_init(void) {
    ksync_spinlock_init(&g_endpoint_table_lock);
    /* idtable owns id allocation (including skipping live ids after a wrap),
     * the per-context quota and release-by-owner; see
     * docs/architecture/35-kernel-object-tables.md. The table lock stays here,
     * because the ordering below it -- table lock, then ep->lock -- is this
     * file's to decide. */
    if (idtable_init(&g_endpoint_table,
                     (uint32_t)sizeof(ipc_endpoint_t),
                     IPC_ENDPOINT_TABLE_CHUNK,
                     IPC_ENDPOINT_PER_CONTEXT_MAX) != WASMOS_OK) {
        kpanic("ipc: endpoint table init failed",
               (uint64_t)sizeof(ipc_endpoint_t),
               IPC_ENDPOINT_TABLE_CHUNK);
    }
    ksync_spinlock_init(&g_select_table_lock);
    /* Grows on demand, so the number of parked services is bounded by memory and
     * the per-context quota rather than by a fixed table size. */
    if (idtable_init(&g_select_table,
                     (uint32_t)sizeof(ipc_select_t),
                     IPC_SELECT_TABLE_CHUNK,
                     IPC_SELECT_PER_CONTEXT_MAX) != WASMOS_OK) {
        kpanic("ipc: select table init failed",
               (uint64_t)sizeof(ipc_select_t),
               IPC_SELECT_TABLE_CHUNK);
    }
}

/*
 * Look up `endpoint` and check it is of `type`.  Returns it with ep->lock HELD,
 * or 0 with *out_rc set and no lock held.  Every operation that names an
 * endpoint opens with exactly this, so it lives here once.
 */
static ipc_endpoint_t* ipc_endpoint_acquire(uint32_t endpoint, ipc_endpoint_type_t type,
                                            int* out_rc) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    if (!ep) {
        *out_rc = IPC_ERR_NOENT;
        return 0;
    }
    if (ep->type != type) {
        ksync_spinlock_unlock(&ep->lock);
        *out_rc = IPC_ERR_UNSUPPORTED;
        return 0;
    }
    *out_rc = IPC_OK;
    return ep;
}

/*
 * As above, plus the ownership check every operation other than send performs:
 * only the owning context -- or the kernel -- may receive from, wait on, or
 * signal an endpoint.  Send is the exception (any context may send to any
 * message endpoint), which is why it stays on the plain acquire.
 */
static ipc_endpoint_t* ipc_endpoint_acquire_owned(uint32_t endpoint, ipc_endpoint_type_t type,
                                                  uint32_t context_id, int* out_rc) {
    ipc_endpoint_t* ep = ipc_endpoint_acquire(endpoint, type, out_rc);
    if (!ep) {
        return 0;
    }
    if (context_id != IPC_CONTEXT_KERNEL && ep->header.owner_context_id != context_id) {
        ksync_spinlock_unlock(&ep->lock);
        *out_rc = IPC_ERR_PERM;
        return 0;
    }
    return ep;
}

/* The two endpoint kinds differ only in ep->type; everything else -- id
 * allocation, the zeroed queue state, the embedded event -- is identical. */
static int ipc_endpoint_create_typed(uint32_t owner_context_id, ipc_endpoint_type_t type,
                                     uint32_t* out_endpoint) {
    if (!out_endpoint) {
        return IPC_ERR_INVALID;
    }
    ksync_spinlock_lock(&g_endpoint_table_lock);
    /* Both endpoint kinds come from this table, so the per-context quota covers
     * both and a context cannot get a second allowance by asking for
     * notifications. */
    int status = WASMOS_OK;
    ipc_endpoint_t* ep =
        (ipc_endpoint_t*)idtable_alloc(&g_endpoint_table, owner_context_id, &status);
    if (!ep) {
        ksync_spinlock_unlock(&g_endpoint_table_lock);
        return status == WASMOS_INVAL ? IPC_ERR_INVALID : IPC_ERR_FULL;
    }
    ep->type = type;
    ep->head = 0;
    ep->tail = 0;
    ep->count = 0;
    ep->notify_count = 0;
    ksync_spinlock_init(&ep->lock);
    sched_event_init(&ep->event, SCHED_EVENT_TYPE_IPC);
    ep->poll_struct = 0;
    ep->contacts = 0;
    ep->contact_count = 0;
    ep->contacts_overflowed = 0;
    ep->pending_head = 0;
    ep->pending_tail = 0;
    __atomic_store_n(&ep->replies_owed, 0u, __ATOMIC_RELAXED);
    ep->reply_requests = 0;
    memset(&ep->grants, 0, sizeof(ep->grants));
    ep->grant_count = 0;
    memset(&ep->offers, 0, sizeof(ep->offers));
    uint32_t id = ep->header.id;
    ksync_spinlock_unlock(&g_endpoint_table_lock);
    *out_endpoint = id;
    return IPC_OK;
}

int ipc_endpoint_create(uint32_t owner_context_id, uint32_t* out_endpoint) {
    return ipc_endpoint_create_typed(owner_context_id, IPC_ENDPOINT_TYPE_MESSAGE, out_endpoint);
}

int ipc_notification_create(uint32_t owner_context_id, uint32_t* out_endpoint) {
    return ipc_endpoint_create_typed(
        owner_context_id, IPC_ENDPOINT_TYPE_NOTIFICATION, out_endpoint);
}

/* Reports who owns `endpoint`.  IPC_OK with *out_owner_context_id set,
 * IPC_ERR_NOENT if the id does not resolve, IPC_ERR_INVALID for a NULL out
 * pointer.  Deliberately performs NO ownership check of its own — resolving an
 * endpoint's owner is how callers (syscall reply authentication, PM handlers)
 * establish identity, so refusing non-owners would defeat the purpose.  Unlike
 * the static ipc_endpoint_owner_context this takes ep->lock, so it must not be
 * called with an endpoint lock already held. */
int ipc_endpoint_owner(uint32_t endpoint, uint32_t* out_owner_context_id) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    if (!ep) {
        return IPC_ERR_NOENT;
    }
    if (!out_owner_context_id) {
        ksync_spinlock_unlock(&ep->lock);
        return IPC_ERR_INVALID;
    }
    *out_owner_context_id = ep->header.owner_context_id;
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

/* Fill `out` from `ep`. Caller holds ep->lock. */
static void ipc_endpoint_info_locked(ipc_endpoint_t* ep, ipc_endpoint_info_t* out) {
    uint32_t waiters = 0;
    uint32_t pending = 0;

    ksync_spinlock_lock(&ep->event.lock);
    for (list_head_t* n = ep->event.wait_list.next; n != &ep->event.wait_list; n = n->next) {
        waiters++;
    }
    ksync_spinlock_unlock(&ep->event.lock);
    for (const ipc_owed_t* h = ep->pending_head; h; h = h->next) {
        pending++;
    }
    out->id = ep->header.id;
    out->owner_context_id = ep->header.owner_context_id;
    out->type = (uint32_t)ep->type;
    out->queued = ep->count;
    out->notify_count = ep->notify_count;
    out->waiters = waiters;
    /* The hub outlives its watchers (it is freed only with the endpoint), so
     * a watch is a watcher on it, not the hub's existence. */
    out->watched = (ep->poll_struct && ep->poll_struct->watchers[POLL_EV_IN]) ? 1u : 0u;
    out->contact_count = ep->contact_count;
    out->refused_count = ep->refused_count;
    out->pending_hangups = pending;
}

int ipc_endpoint_info(uint32_t endpoint, ipc_endpoint_info_t* out) {
    if (!out) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    if (!ep) {
        return IPC_ERR_NOENT;
    }
    ipc_endpoint_info_locked(ep, out);
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

int ipc_endpoint_info_next(uint32_t after, uint32_t owner_context_id, int any_owner,
                           ipc_endpoint_info_t* out) {
    list_iter_t it;
    ipc_endpoint_t* best = 0;

    if (!out) {
        return IPC_ERR_INVALID;
    }
    ksync_spinlock_lock(&g_endpoint_table_lock);
    for (ipc_endpoint_t* ep = (ipc_endpoint_t*)idtable_first(&g_endpoint_table, &it); ep;
         ep = (ipc_endpoint_t*)idtable_next(&it)) {
        if (ep->header.id <= after) {
            continue;
        }
        if (!any_owner && ep->header.owner_context_id != owner_context_id) {
            continue;
        }
        if (!best || ep->header.id < best->header.id) {
            best = ep;
        }
    }
    if (!best) {
        ksync_spinlock_unlock(&g_endpoint_table_lock);
        return IPC_ERR_NOENT;
    }
    ksync_spinlock_lock(&best->lock);
    ksync_spinlock_unlock(&g_endpoint_table_lock);
    ipc_endpoint_info_locked(best, out);
    ksync_spinlock_unlock(&best->lock);
    return IPC_OK;
}

int ipc_endpoint_contacts(uint32_t endpoint, uint32_t start, uint32_t* out, uint32_t cap,
                          uint32_t* out_copied, uint32_t* out_total) {
    uint32_t index = 0;
    uint32_t copied = 0;

    if ((!out && cap) || !out_copied || !out_total) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    if (!ep) {
        return IPC_ERR_NOENT;
    }
    for (const ipc_owed_t* h = ep->contacts; h && copied < cap; h = h->next, ++index) {
        if (index >= start) {
            out[copied++] = h->destination;
        }
    }
    *out_total = ep->contact_count;
    ksync_spinlock_unlock(&ep->lock);
    *out_copied = copied;
    return IPC_OK;
}

/* Queue depth of `endpoint` right now, in messages (0..IPC_QUEUE_DEPTH).  A
 * snapshot: it is stale as soon as ep->lock is dropped, so acting on a non-zero
 * answer with a receive that assumes a message is there is a race — the receive
 * primitives already report IPC_EMPTY for that.  Type is not checked, so a
 * notification endpoint answers 0 (its counter is notify_count, not count). */
int ipc_endpoint_count(uint32_t endpoint, uint32_t* out_count) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    if (!ep) {
        return IPC_ERR_NOENT;
    }
    if (!out_count) {
        ksync_spinlock_unlock(&ep->lock);
        return IPC_ERR_INVALID;
    }
    *out_count = ep->count;
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

/* Enqueues a COPY of `message` on `endpoint` and wakes at most one parked
 * receiver plus every poll watcher.  Never blocks: a full queue is refused with
 * IPC_ERR_FULL rather than waiting, so back-pressure is the sender's problem.
 *
 * `message` is borrowed for the duration of the call.  message->destination is
 * overwritten with `endpoint` in the stored copy; message->source is the
 * caller's claimed reply endpoint and is what the permission check below
 * validates.  Any context may send to any message endpoint — send is the one
 * operation without an ownership requirement on the destination — so the
 * spoofing defence is entirely on the source side. */
/* The messages this endpoint most recently DELIVERED, newest first.
 *
 * No ring is needed for these: ipc_recv_for advances head without clearing the
 * slot, so queue[] already holds the last IPC_QUEUE_DEPTH messages that passed
 * through -- per endpoint, which a global trace cannot match. On a machine that
 * exchanges thousands of messages a second, a shared ring holds only whichever
 * endpoint is chattiest; here a quiet endpoint keeps its own last words however
 * long the rest of the system talks over it, which is exactly the situation a
 * stalled request leaves behind.
 *
 * Entries behind the live queue are consumed and may be arbitrarily old; a slot
 * never written reads as type 0 and is skipped. Takes no lock (NMI path) and
 * tolerates a torn read. */
void ipc_diag_dump_endpoint_history(uint32_t endpoint, uint32_t want) {
    const ipc_endpoint_t* ep = (const ipc_endpoint_t*)idtable_get(&g_endpoint_table, endpoint);
    if (!ep) {
        return;
    }
    uint32_t refused = __atomic_load_n(&ep->refused_count, __ATOMIC_RELAXED);
    if (refused != 0u) {
        /* Marked, because unlike the history below its presence is the finding:
         * a send this endpoint turned away is a message its sender may have
         * assumed delivered. */
        serial_printf_unlocked(
            "[diag]!    refused %u send(s); last type=0x%x req=%u from ep=%u\n",
            (unsigned)refused,
            (unsigned)__atomic_load_n(&ep->last_refused_type, __ATOMIC_RELAXED),
            (unsigned)__atomic_load_n(&ep->last_refused_request_id, __ATOMIC_RELAXED),
            (unsigned)__atomic_load_n(&ep->last_refused_source, __ATOMIC_RELAXED));
    }
    uint32_t head = __atomic_load_n(&ep->head, __ATOMIC_RELAXED);
    for (uint32_t back = 1u; back <= want && back <= IPC_QUEUE_SLOTS; ++back) {
        const ipc_message_t* m = &ep->queue[(head + IPC_QUEUE_SLOTS - back) % IPC_QUEUE_SLOTS];
        /* Read atomically: a sender may be writing this slot right now, and a
         * plain load beside it is a data race regardless of how tolerable the
         * value would be. */
        uint32_t type = __atomic_load_n(&m->type, __ATOMIC_RELAXED);
        if (type == 0u) {
            continue;
        }
        serial_printf_unlocked("[diag]     last[-%u] type=0x%x req=%u src_ep=%u\n",
                               (unsigned)back,
                               (unsigned)type,
                               (unsigned)__atomic_load_n(&m->request_id, __ATOMIC_RELAXED),
                               (unsigned)__atomic_load_n(&m->source, __ATOMIC_RELAXED));
    }
}

/* Endpoint ids to probe in the reverse scan below.  Endpoint ids are dense and
 * small (a full desktop boot reaches ~130), and the scan runs once on a machine
 * that has already stopped, so a fixed ceiling costs nothing and needs no
 * iteration API on the id table. */
#define IPC_DIAG_SCAN_MAX_ENDPOINT 512u

void ipc_diag_dump_requests_from(uint32_t source_endpoint, ipc_diag_name_fn name_of) {
    if (source_endpoint == IPC_ENDPOINT_NONE) {
        return;
    }
    for (uint32_t id = 1u; id <= IPC_DIAG_SCAN_MAX_ENDPOINT; ++id) {
        const ipc_endpoint_t* ep = (const ipc_endpoint_t*)idtable_get(&g_endpoint_table, id);
        if (!ep || id == source_endpoint) {
            continue;
        }
        uint32_t head = __atomic_load_n(&ep->head, __ATOMIC_RELAXED);
        for (uint32_t back = 1u; back <= IPC_QUEUE_SLOTS; ++back) {
            const ipc_message_t* m = &ep->queue[(head + IPC_QUEUE_SLOTS - back) % IPC_QUEUE_SLOTS];
            if (__atomic_load_n(&m->type, __ATOMIC_RELAXED) == 0u) {
                continue;
            }
            if (__atomic_load_n(&m->source, __ATOMIC_RELAXED) != source_endpoint) {
                continue;
            }
            const char* svc = name_of ? name_of(id) : 0;
            serial_printf_unlocked("[diag]     sent -> ep:%u (%s) type=0x%x req=%u (age %u)\n",
                                   (unsigned)id,
                                   svc ? svc : "private",
                                   (unsigned)__atomic_load_n(&m->type, __ATOMIC_RELAXED),
                                   (unsigned)__atomic_load_n(&m->request_id, __ATOMIC_RELAXED),
                                   (unsigned)back);
            break; /* newest per endpoint is enough to name the peer */
        }
    }
}

/* Fill `record` as the hangup `owner_context_id`'s end owes `destination`.
 * It comes from no endpoint: the owning process is gone by delivery, so none of
 * its endpoints can be the source, and the kernel sends it on nobody's behalf.
 * arg0 names the endpoint that was the peer (IPC_ENDPOINT_NONE for a context
 * watch), arg1 the context that ended. */
static void ipc_owed_init_hangup(ipc_owed_t* record, uint32_t destination, uint32_t dead_endpoint,
                                 uint32_t owner_context_id) {
    record->next = 0;
    record->destination = destination;
    record->destination_owner = 0;
    record->owner_context_id = owner_context_id;
    record->type = WASMOS_IPC_HANGUP;
    record->source = IPC_ENDPOINT_NONE;
    record->request_id = 0;
    record->reply = 0;
    record->offer_lender = 0;
    record->arg0 = dead_endpoint;
    record->arg1 = owner_context_id;
    record->arg2 = 0;
    record->arg3 = 0;
}

/* Whether `ep` already owes `destination` a hangup. Caller holds ep->lock. */
static int ipc_endpoint_has_contact(const ipc_endpoint_t* ep, uint32_t destination) {
    for (const ipc_owed_t* h = ep->contacts; h; h = h->next) {
        if (h->destination == destination) {
            return 1;
        }
    }
    return 0;
}

/* Remember that `source` has sent to `destination`, so tearing `source` down can
 * tell `destination` it is gone.
 *
 * Idempotent per pair and unbounded: the list holds one record per LIVE
 * destination, because ipc_endpoints_release_owner drops the records naming
 * the endpoints it releases. A record that cannot be allocated sets
 * contacts_overflowed, because that destination will never learn this endpoint
 * died. Takes the SOURCE endpoint's lock and no other, and allocates with no
 * lock held.
 *
 * A destination released between the send and the record's insertion would
 * leave a record that release already looked for and missed, so the insertion
 * is followed by a check that the destination still exists; a record for one
 * that does not is taken back out.
 *
 * Kernel-owned endpoints are skipped: they are never torn down
 * (ipc_endpoints_release_owner ignores context 0), so a record would never be
 * used, and kernel senders include paths that must not allocate.
 *
 * A destination is remembered even if the receiver never keeps state for the
 * sender: the kernel cannot know which peers care, and an unwanted hangup is a
 * message a receiver ignores, while a missing one is state held forever. */
static void ipc_endpoint_note_contact(uint32_t source, uint32_t destination) {
    int rc = IPC_OK;
    ipc_endpoint_t* src = 0;
    ipc_owed_t* record = 0;

    if (source == IPC_ENDPOINT_NONE || destination == IPC_ENDPOINT_NONE || source == destination) {
        return;
    }
    src = ipc_endpoint_acquire(source, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!src) {
        return;
    }
    if (src->header.owner_context_id == IPC_CONTEXT_KERNEL ||
        ipc_endpoint_has_contact(src, destination)) {
        ksync_spinlock_unlock(&src->lock);
        return;
    }
    ksync_spinlock_unlock(&src->lock);

    record = (ipc_owed_t*)kmem_alloc(sizeof(*record));
    src = ipc_endpoint_acquire(source, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!src) {
        kmem_free(record);
        return;
    }
    if (!record) {
        src->contacts_overflowed = 1u;
        ksync_spinlock_unlock(&src->lock);
        kmem_free(record);
        return;
    }
    /* Re-checked: another send from this endpoint may have recorded the same
     * destination while the lock was dropped. */
    if (ipc_endpoint_has_contact(src, destination)) {
        ksync_spinlock_unlock(&src->lock);
        kmem_free(record);
        return;
    }
    ipc_owed_init_hangup(record, destination, source, src->header.owner_context_id);
    record->next = src->contacts;
    src->contacts = record;
    src->contact_count++;
    ksync_spinlock_unlock(&src->lock);

#ifdef WASMOS_IPC_TEST_SEAMS
    if (g_ipc_test_after_contact_insert) {
        g_ipc_test_after_contact_insert(source, destination);
    }
#endif
    /* The destination's release either ran after the insertion, and dropped the
     * record itself, or before this lookup, which then fails. */
    ipc_endpoint_t* dst = ipc_endpoint_get(destination);
    if (dst) {
        ksync_spinlock_unlock(&dst->lock);
        return;
    }
    src = ipc_endpoint_acquire(source, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!src) {
        /* The source's own teardown took the record into its batch, whose
         * delivery discards a hangup with no destination. */
        return;
    }
    /* Found by its destination, never by `record`: once the lock was dropped,
     * the destination's release may have freed that record and a send to a live
     * peer may have been handed the same address. A record naming an endpoint
     * that no longer exists is owed to no one, whichever record it is. */
    for (ipc_owed_t** link = &src->contacts; *link; link = &(*link)->next) {
        ipc_owed_t* found = *link;
        if (found->destination == destination) {
            *link = found->next;
            src->contact_count--;
            ksync_spinlock_unlock(&src->lock);
            kmem_free(found);
            return;
        }
    }
    ksync_spinlock_unlock(&src->lock);
}

/* Append `msg` to `ep`'s ring and wake a receiver. Caller holds ep->lock and has
 * checked there is room.
 *
 * poll_notify runs under ep->lock. Reading ep->poll_struct here and notifying
 * after the unlock would race ipc_endpoints_release_owner, which takes ep->lock
 * and frees the poll_struct -- the notify would then walk freed watcher nodes.
 * The file-wide lock order is g_select_table_lock -> g_endpoint_table_lock ->
 * ep->lock -> an event lock (ep->event.lock or, via poll_notify ->
 * ipc_select_signal, sel->event.lock), so holding ep->lock across the notify is
 * consistent with every path. */
static void ipc_endpoint_enqueue_locked(ipc_endpoint_t* ep, const ipc_message_t* msg) {
    ep->queue[ep->tail] = *msg;
    ep->queue[ep->tail].destination = ep->header.id;
    ep->tail = (ep->tail + 1u) % IPC_QUEUE_SLOTS;
    ep->count++;
    ksync_spinlock_lock(&ep->event.lock);
    sched_event_wake_one(&ep->event, 0, SCHED_PEND_OK);
    ksync_spinlock_unlock(&ep->event.lock);
    if (ep->poll_struct) {
        poll_notify(ep->poll_struct, POLL_EV_IN, ep->header.id);
    }
}

/* One reserved reply of `ep`'s has entered its ring or been given up. Caller
 * holds ep->lock. Saturates at 0: a cancel that finds the id reissued to the
 * same owner must not wrap the new endpoint's count. */
static void ipc_endpoint_reply_settled_locked(ipc_endpoint_t* ep) {
    const uint32_t owed = __atomic_load_n(&ep->replies_owed, __ATOMIC_RELAXED);
    if (owed != 0u) {
        __atomic_store_n(&ep->replies_owed, owed - 1u, __ATOMIC_RELAXED);
    }
}

/* `lender`'s count of offers toward `ep`, or NULL when it has none. Caller
 * holds ep->lock. */
static ipc_offer_count_t* ipc_endpoint_find_offer_locked(ipc_endpoint_t* ep, uint32_t lender) {
    list_iter_t it;
    if (!ep->offers.ops) {
        return 0;
    }
    for (ipc_offer_count_t* c = (ipc_offer_count_t*)list_first(&ep->offers, &it); c;
         c = (ipc_offer_count_t*)list_next(&it)) {
        if (c->lender == lender) {
            return c;
        }
    }
    return 0;
}

/* One of `lender`'s offers toward `ep` has entered its ring or been given up.
 * Caller holds ep->lock. An entry exists only while its count is non-zero, so
 * the last one goes; a settle that finds no entry (the endpoint was torn down
 * and its id reissued) changes nothing. */
static void ipc_endpoint_offer_settled_locked(ipc_endpoint_t* ep, uint32_t lender) {
    ipc_offer_count_t* c = ipc_endpoint_find_offer_locked(ep, lender);
    if (!c) {
        return;
    }
    if (c->in_flight > 1u) {
        c->in_flight--;
        return;
    }
    (void)list_remove(&ep->offers, c);
}

/* A record has entered `ep`'s ring or been given up: what it counted toward
 * settles. Caller holds ep->lock. */
static void ipc_endpoint_owed_settled_locked(ipc_endpoint_t* ep, const ipc_owed_t* record) {
    if (record->reply) {
        ipc_endpoint_reply_settled_locked(ep);
    }
    if (record->offer_lender) {
        ipc_endpoint_offer_settled_locked(ep, record->offer_lender);
    }
}

static void ipc_owed_message(const ipc_owed_t* record, ipc_message_t* out) {
    out->type = record->type;
    out->source = record->source;
    out->destination = record->destination;
    out->request_id = record->request_id;
    out->arg0 = record->arg0;
    out->arg1 = record->arg1;
    out->arg2 = record->arg2;
    out->arg3 = record->arg3;
}

/* Take the oldest message off `ep`'s ring. Caller holds ep->lock and has checked
 * the ring is not empty.
 *
 * The slot it frees goes to the oldest pending owed message, if any, which keeps
 * it behind everything queued before it and keeps the ring readable
 * for as long as one is pending. The moved record is handed back through
 * `out_spent` to be freed once the caller has dropped ep->lock. */
static void ipc_endpoint_dequeue_locked(ipc_endpoint_t* ep, ipc_message_t* out,
                                        ipc_owed_t** out_spent) {
    *out = ep->queue[ep->head];
    ep->head = (ep->head + 1u) % IPC_QUEUE_SLOTS;
    ep->count--;
    *out_spent = 0;
    if (ep->pending_head) {
        ipc_owed_t* record = ep->pending_head;
        ipc_message_t ev;
        ep->pending_head = record->next;
        if (!ep->pending_head) {
            ep->pending_tail = 0;
        }
        ipc_owed_message(record, &ev);
        ipc_endpoint_enqueue_locked(ep, &ev);
        ipc_endpoint_owed_settled_locked(ep, record);
        *out_spent = record;
    }
}

/* Count a send `ep` refuses, under the lock already held -- no ring, no
 * atomics, nothing a reader can tear. A refused send lands in no queue, so
 * unlike a delivered message it leaves no other trace, and it is the leading
 * explanation for a requester waiting forever on an endpoint that is empty by
 * the time anyone looks. */
static void ipc_endpoint_note_refusal_locked(ipc_endpoint_t* ep, const ipc_message_t* message) {
    ep->refused_count++;
    ep->last_refused_type = message->type;
    ep->last_refused_request_id = message->request_id;
    ep->last_refused_source = message->source;
}

int ipc_send_from(uint32_t sender_context_id, uint32_t endpoint, const ipc_message_t* message) {
    uint32_t source_replies_owed = 0;

    if (!message) {
        return IPC_ERR_INVALID;
    }

    /*
     * Source permission check is done before acquiring ep->lock to avoid
     * holding two endpoint locks at once.  ipc_endpoint_owner_context uses
     * g_endpoint_table_lock only, which is compatible with the lock order.
     * It also reads the reserved replies the source is owed, which bound its
     * requests to a reply-reserving endpoint below.
     */
    if (sender_context_id != IPC_CONTEXT_KERNEL) {
        if (message->source == IPC_ENDPOINT_NONE) {
            return IPC_ERR_PERM;
        }
        /* The types marked `sender: kernel` in abi/opcodes.yaml. Only the
         * kernel knows a peer has gone: a service releases a client's state on
         * WASMOS_IPC_HANGUP, so a forged one would release a live client's.
         * Child lifecycle events are delivered only through ipc_owed_post: a
         * supervisor restarts or gives up on a unit when it reads one, so a
         * forged one would stop or restart a live service. */
        if (wasmos_opcode_kernel_only(message->type)) {
            return IPC_ERR_PERM;
        }
        uint32_t src_owner = ipc_endpoint_owner_context(message->source, &source_replies_owed);
        if (src_owner == 0 || src_owner != sender_context_id) {
            return IPC_ERR_PERM;
        }
    }

    int rc = IPC_OK;
    ipc_endpoint_t* ep = ipc_endpoint_acquire(endpoint, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!ep) {
        return rc;
    }

    /* IPC_QUEUE_DEPTH, not IPC_QUEUE_SLOTS: the slot past it is filled only by
     * owed kernel messages, which reach the ring through ipc_owed_deliver.
     *
     * A reply-reserving server admits no request from a source it may already
     * owe IPC_REPLIES_OWED_MAX replies (docs/architecture/09-process-and-ipc.md,
     * "Reserved Replies"); replies and notices to it are not requests and are
     * admitted. The count was read before this lock was taken, so a
     * reservation made meanwhile is not seen: what slips past is bounded by the
     * requests that fit in this queue. Kernel senders were not looked up and
     * read 0. */
    if (ep->count >= IPC_QUEUE_DEPTH || (source_replies_owed >= IPC_REPLIES_OWED_MAX &&
                                         ep->reply_requests && ep->reply_requests(message->type))) {
        ipc_endpoint_note_refusal_locked(ep, message);
        ksync_spinlock_unlock(&ep->lock);
        return IPC_ERR_FULL;
    }

    const uint32_t note_source = message->source;
    ipc_endpoint_enqueue_locked(ep, message);
    ksync_spinlock_unlock(&ep->lock);
    /* Recorded AFTER the destination's lock is dropped: noting the contact takes
     * the SOURCE endpoint's lock, and the file's lock order permits only one
     * endpoint lock at a time. */
    ipc_endpoint_note_contact(note_source, endpoint);
    return IPC_OK;
}

int ipc_recv_for(uint32_t receiver_context_id, uint32_t endpoint, ipc_message_t* out_message) {
    int rc = IPC_OK;
    if (!out_message) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep =
        ipc_endpoint_acquire_owned(endpoint, IPC_ENDPOINT_TYPE_MESSAGE, receiver_context_id, &rc);
    if (!ep) {
        return rc;
    }

    if (ep->count == 0) {
        /* Non-blocking poll must not register a waiter. On SMP a sender can
         * otherwise "wake" a thread that never actually blocked, turning a
         * still-running thread back into READY on another CPU. */
        ksync_spinlock_unlock(&ep->lock);
        return IPC_EMPTY;
    }

    ipc_owed_t* spent = 0;
    ipc_endpoint_dequeue_locked(ep, out_message, &spent);
    ksync_spinlock_unlock(&ep->lock);
    kmem_free(spent);
    return IPC_OK;
}

int ipc_recv_blocking_for(uint32_t receiver_context_id, uint32_t endpoint,
                          ipc_message_t* out_message) {
    int rc = IPC_OK;
    if (!out_message) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep =
        ipc_endpoint_acquire_owned(endpoint, IPC_ENDPOINT_TYPE_MESSAGE, receiver_context_id, &rc);
    if (!ep) {
        return rc;
    }
    if (ep->count == 0) {
        /* Hand off from ep->lock to ep->event.lock without a gap, then block:
         * a sender must not be able to enqueue and wake between the emptiness
         * test and this thread joining the wait list. */
        ksync_spinlock_lock(&ep->event.lock);
        ksync_spinlock_unlock(&ep->lock);
        sched_event_wait(&ep->event, 0);
        ep = ipc_endpoint_get(endpoint);
        if (!ep) {
            /* Released while the caller was parked -- distinct from a bad
             * endpoint name: the handle WAS valid when the caller blocked. */
            return IPC_ERR_PEER_GONE;
        }
        if (ep->count == 0) {
            ksync_spinlock_unlock(&ep->lock);
            return IPC_EMPTY; /* spurious wake; caller should retry */
        }
    }
    ipc_owed_t* spent = 0;
    ipc_endpoint_dequeue_locked(ep, out_message, &spent);
    ksync_spinlock_unlock(&ep->lock);
    kmem_free(spent);
    return IPC_OK;
}

/* Block until `endpoint` has at least one queued message, or timeout_ms elapses
 * (0 = wait forever). Does NOT dequeue — the caller drains with ipc_recv_for
 * afterwards. Lets a service sleep at idle instead of yield-spinning its poll
 * loop. Returns IPC_OK once woken (message may already have been drained by a
 * racing waiter, so the caller must re-poll and tolerate an empty read). */
int ipc_endpoint_wait_for(uint32_t receiver_context_id, uint32_t endpoint, uint32_t timeout_ms) {
    int rc = IPC_OK;
    ipc_endpoint_t* ep =
        ipc_endpoint_acquire_owned(endpoint, IPC_ENDPOINT_TYPE_MESSAGE, receiver_context_id, &rc);
    if (!ep) {
        return rc;
    }
    if (ep->count != 0) {
        ksync_spinlock_unlock(&ep->lock);
        return IPC_OK; /* already readable */
    }
    /* Arm and block under event.lock (single authority), mirroring
     * ipc_recv_blocking_for's lost-wakeup-safe handoff. */
    ksync_spinlock_lock(&ep->event.lock);
    ksync_spinlock_unlock(&ep->lock);
    sched_event_wait(&ep->event, timeout_ms);
    return IPC_OK;
}

/* The grant list element of `context_id` on notification endpoint `ep`, or
 * NULL. Caller holds ep->lock. The walk is bounded by
 * IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX. */
static uint32_t* ipc_endpoint_find_grant_locked(ipc_endpoint_t* ep, uint32_t context_id) {
    list_iter_t it;
    if (ep->grant_count == 0) {
        return 0;
    }
    for (uint32_t* g = (uint32_t*)list_first(&ep->grants, &it); g; g = (uint32_t*)list_next(&it)) {
        if (*g == context_id) {
            return g;
        }
    }
    return 0;
}

/* Remove `context_id`'s grant from `ep`, if it holds one. Caller holds
 * ep->lock. A context holds at most one element (ipc_notify_grant is
 * idempotent), so the walk stops at the first match, before list_remove
 * invalidates the iterator. */
static void ipc_endpoint_drop_grant_locked(ipc_endpoint_t* ep, uint32_t context_id) {
    uint32_t* g = ipc_endpoint_find_grant_locked(ep, context_id);
    if (g && list_remove(&ep->grants, g) == 0) {
        ep->grant_count--;
    }
}

int ipc_notify_from(uint32_t sender_context_id, uint32_t endpoint) {
    int rc = IPC_OK;
    /* A notification is raised by its owner, the kernel, or a context the owner
     * granted (ipc_notify_grant) -- unlike a message send, which any context
     * may perform against any endpoint. */
    ipc_endpoint_t* ep = ipc_endpoint_acquire(endpoint, IPC_ENDPOINT_TYPE_NOTIFICATION, &rc);
    if (!ep) {
        return rc;
    }
    if (sender_context_id != IPC_CONTEXT_KERNEL &&
        ep->header.owner_context_id != sender_context_id &&
        !ipc_endpoint_find_grant_locked(ep, sender_context_id)) {
        ksync_spinlock_unlock(&ep->lock);
        return IPC_ERR_PERM;
    }

    if (ep->notify_count != UINT32_MAX) {
        ep->notify_count++;
    }
    /*
     * Signal the poll hub, exactly as a message send does.  ipc_select_add takes
     * any endpoint that resolves, so a set may watch a notification endpoint,
     * and this is the only path by which such a set is ever woken.
     *
     * Nothing can be parked on a notification endpoint's own sched_event: both
     * blocking receives demand a MESSAGE endpoint, and ipc_wait_for polls and
     * returns IPC_EMPTY rather than blocking.  A blocking notification wait, if
     * one is ever added, belongs alongside this notify -- not instead of it.
     *
     * Held under ep->lock for the same reason ipc_send_from does: notifying
     * after the unlock would race ipc_endpoints_release_owner freeing the hub.
     */
    if (ep->poll_struct) {
        poll_notify(ep->poll_struct, POLL_EV_IN, ep->header.id);
    }
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

int ipc_wait_for(uint32_t receiver_context_id, uint32_t endpoint) {
    int rc = IPC_OK;
    ipc_endpoint_t* ep = ipc_endpoint_acquire_owned(
        endpoint, IPC_ENDPOINT_TYPE_NOTIFICATION, receiver_context_id, &rc);
    if (!ep) {
        return rc;
    }

    if (ep->notify_count == 0) {
        /* Non-blocking notify poll must not arm event wake state for a thread
         * that is still running. */
        ksync_spinlock_unlock(&ep->lock);
        return IPC_EMPTY;
    }
    ep->notify_count--;
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

/* Insert `grantee_context` into `endpoint`'s grant list, owner checked. Takes
 * the endpoint's lock and no other; the list grows under it (container_alloc,
 * as poll_struct_alloc does under ep->lock in ipc_select_add). Returns IPC_OK
 * (also when the grant was already held), the acquire's code, or IPC_ERR_FULL
 * at the quota or when the list cannot grow. */
static int ipc_endpoint_insert_grant(uint32_t owner_context_id, uint32_t endpoint,
                                     uint32_t grantee_context) {
    int rc = IPC_OK;
    ipc_endpoint_t* ep =
        ipc_endpoint_acquire_owned(endpoint, IPC_ENDPOINT_TYPE_NOTIFICATION, owner_context_id, &rc);
    if (!ep) {
        return rc;
    }
    if (ipc_endpoint_find_grant_locked(ep, grantee_context)) {
        ksync_spinlock_unlock(&ep->lock);
        return IPC_OK;
    }
    if (ep->grant_count >= IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX) {
        ksync_spinlock_unlock(&ep->lock);
        return IPC_ERR_FULL;
    }
    if (!ep->grants.ops &&
        list_init(&ep->grants, (uint32_t)sizeof(uint32_t), LIST_IMPL_LINKED, 0) != 0) {
        ksync_spinlock_unlock(&ep->lock);
        return IPC_ERR_FULL;
    }
    uint32_t* g = (uint32_t*)list_alloc(&ep->grants);
    if (!g) {
        ksync_spinlock_unlock(&ep->lock);
        return IPC_ERR_FULL;
    }
    *g = grantee_context;
    ep->grant_count++;
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

/* The grant names its grantee by an endpoint and records that endpoint's owner,
 * and closes the race with the grantee's release the way
 * ipc_endpoint_note_contact closes the one with a destination's: insert, drop
 * the lock, then look the grantee endpoint up again. ipc_endpoints_release_owner
 * releases all of a context's endpoints and prunes its grants in one pass under
 * g_endpoint_table_lock, so a grantee endpoint that still resolves to the same
 * owner after the insertion means that pass has not run and will drop the
 * grant itself; one that does not means it may have run before the insertion,
 * and the grant is taken back out. No two endpoint locks are held at once
 * (docs/architecture/09-process-and-ipc.md, "Notify Grants: Peer Doorbells"). */
int ipc_notify_grant(uint32_t owner_context_id, uint32_t endpoint, uint32_t grantee_endpoint) {
    int rc = IPC_OK;
    uint32_t grantee_context = 0;
    uint32_t again = 0;

    /* The endpoint is judged first, so a caller learns of a bad endpoint
     * before anything about the grantee. */
    ipc_endpoint_t* ep =
        ipc_endpoint_acquire_owned(endpoint, IPC_ENDPOINT_TYPE_NOTIFICATION, owner_context_id, &rc);
    if (!ep) {
        return rc;
    }
    ksync_spinlock_unlock(&ep->lock);

    if (ipc_endpoint_owner(grantee_endpoint, &grantee_context) != IPC_OK) {
        return IPC_ERR_NOENT;
    }
    /* The kernel and the owner may always raise the endpoint; a grant would add
     * nothing, and a kernel context is never released to prune it. */
    if (grantee_context == IPC_CONTEXT_KERNEL || grantee_context == owner_context_id) {
        return IPC_OK;
    }
#ifdef WASMOS_IPC_TEST_SEAMS
    if (g_ipc_test_before_grant_insert) {
        g_ipc_test_before_grant_insert(endpoint, grantee_endpoint);
    }
#endif
    rc = ipc_endpoint_insert_grant(owner_context_id, endpoint, grantee_context);
    if (rc != IPC_OK) {
        return rc;
    }

#ifdef WASMOS_IPC_TEST_SEAMS
    if (g_ipc_test_after_grant_insert) {
        g_ipc_test_after_grant_insert(endpoint, grantee_endpoint);
    }
#endif
    if (ipc_endpoint_owner(grantee_endpoint, &again) == IPC_OK && again == grantee_context) {
        return IPC_OK;
    }
    ep = ipc_endpoint_acquire(endpoint, IPC_ENDPOINT_TYPE_NOTIFICATION, &rc);
    if (ep) {
        /* Found by context: the grantee is dead, so whichever element names it
         * is owed to no one. */
        ipc_endpoint_drop_grant_locked(ep, grantee_context);
        ksync_spinlock_unlock(&ep->lock);
    }
    return IPC_ERR_NOENT;
}

int ipc_notify_revoke(uint32_t owner_context_id, uint32_t endpoint, uint32_t grantee_context) {
    int rc = IPC_OK;
    ipc_endpoint_t* ep =
        ipc_endpoint_acquire_owned(endpoint, IPC_ENDPOINT_TYPE_NOTIFICATION, owner_context_id, &rc);
    if (!ep) {
        return rc;
    }
    ipc_endpoint_drop_grant_locked(ep, grantee_context);
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

int ipc_notification_take(uint32_t owner_context_id, uint32_t endpoint, uint32_t* out_count) {
    int rc = IPC_OK;
    if (!out_count) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep =
        ipc_endpoint_acquire_owned(endpoint, IPC_ENDPOINT_TYPE_NOTIFICATION, owner_context_id, &rc);
    if (!ep) {
        return rc;
    }
    /* Read and cleared under the lock every raise takes, so a raise is either
     * counted here or left for the next take, never lost; and the lock's
     * acquire orders every store the raiser made before its ring before the
     * caller's scan. */
    *out_count = ep->notify_count;
    ep->notify_count = 0;
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

int ipc_send(uint32_t endpoint, const ipc_message_t* message) {
    return ipc_send_from(IPC_CONTEXT_KERNEL, endpoint, message);
}

int ipc_recv(uint32_t endpoint, ipc_message_t* out_message) {
    return ipc_recv_for(IPC_CONTEXT_KERNEL, endpoint, out_message);
}

int ipc_notify(uint32_t endpoint) {
    return ipc_notify_from(IPC_CONTEXT_KERNEL, endpoint);
}

int ipc_wait(uint32_t endpoint) {
    return ipc_wait_for(IPC_CONTEXT_KERNEL, endpoint);
}

/* Hangups collected during a teardown pass, to be delivered after the
 * endpoint-table lock is released.
 *
 * Two phases are forced by the lock order. ipc_endpoints_release_owner holds
 * g_endpoint_table_lock across the whole pass, and delivery acquires that same
 * lock to find each destination -- delivering from inside the callback would
 * self-deadlock.
 *
 * Both lists are linked through the records themselves, so collecting cannot
 * fail. Passed to the callback through idtable's `user` pointer, so it is
 * per-pass and two CPUs tearing down two contexts cannot share it. */
typedef struct {
    ipc_owed_t* deliver;
    /* Hangups that were owed TO a dying endpoint and are now owed to no one. */
    ipc_owed_t* discard;
    /* Endpoints that could not record a destination, so peers keep their state. */
    uint32_t overflowed;
} ipc_hangup_batch_t;

/* What an endpoint owns, undone. Runs from idtable_release_owner with the table
 * lock held and the element still intact: the hangups it owes are collected,
 * waiters are woken (they are blocked on an endpoint that is about to stop
 * existing), and the lazily allocated poll hub is returned.
 *
 * Takes ep->lock under the caller's table lock, which is the documented order:
 * table -> endpoint. */
static void ipc_endpoint_teardown(void* elem, void* user) {
    ipc_endpoint_t* ep = (ipc_endpoint_t*)elem;
    ipc_hangup_batch_t* batch = (ipc_hangup_batch_t*)user;

    ksync_spinlock_lock(&ep->lock);
    while (ep->contacts) {
        ipc_owed_t* record = ep->contacts;
        ep->contacts = record->next;
        record->next = batch->deliver;
        batch->deliver = record;
    }
    ep->contact_count = 0;
    if (ep->contacts_overflowed) {
        batch->overflowed++;
        ep->contacts_overflowed = 0;
    }
    if (ep->pending_tail) {
        ep->pending_tail->next = batch->discard;
        batch->discard = ep->pending_head;
        ep->pending_head = 0;
        ep->pending_tail = 0;
    }
    ksync_spinlock_lock(&ep->event.lock);
    sched_event_abort_all(&ep->event);
    ksync_spinlock_unlock(&ep->event.lock);
    if (ep->poll_struct) {
        poll_struct_free(ep->poll_struct);
        ep->poll_struct = 0;
    }
    /* A grant ends with its endpoint; a grant records no contact and owes no
     * hangup, so nothing is delivered for it. */
    list_destroy(&ep->grants);
    ep->grant_count = 0;
    /* The offer counts go with the endpoint; the pending offers they counted
     * were moved to the discard batch above, and a later settle of a reserved
     * one finds no entry. */
    list_destroy(&ep->offers);
    ksync_spinlock_unlock(&ep->lock);
}

/* Hand one owed message to its destination. Called with no lock held.
 *
 * It goes into the ring when the ring has room and no older owed message is
 * waiting, and otherwise joins the destination's pending list, where receives
 * move it into the ring in order. Neither can fail. A destination that no longer
 * exists, or now belongs to another context than the one recorded, holds nothing
 * for anyone, so the record is simply freed.
 *
 * Runs on the reap path, which is one of: the process manager's thread, a
 * waiting parent's syscall, or the scheduler after a dispatch has released its
 * claim (process_schedule_once_impl); for a child's READY event, from the
 * child's own host call or the process manager's dispatch; and, for a reserved
 * reply, from the process manager's dispatch. None holds a scheduler lock, and
 * the wake it performs (ipc_endpoint_enqueue_locked -> sched_event_wake_one) is
 * the same cross-CPU wake every send performs; endpoint teardown aborts waiters
 * from the same place.
 *
 * A reserved reply stops counting toward the destination's replies_owed, and an
 * offer toward its lender's count, when it enters the ring, here or from the
 * pending list (ipc_endpoint_dequeue_locked). One dropped with a destination
 * that changed owner was counted on the previous owner's endpoint, which is
 * gone, and took its counts with it. */
static void ipc_owed_deliver(ipc_owed_t* record) {
    int rc = IPC_OK;
    ipc_endpoint_t* ep = ipc_endpoint_acquire(record->destination, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!ep) {
        kmem_free(record);
        return;
    }
    if (record->destination_owner != 0 &&
        ep->header.owner_context_id != record->destination_owner) {
        ksync_spinlock_unlock(&ep->lock);
        kmem_free(record);
        return;
    }
    if (!ep->pending_head && ep->count < IPC_QUEUE_SLOTS) {
        ipc_message_t ev;
        ipc_owed_message(record, &ev);
        ipc_endpoint_enqueue_locked(ep, &ev);
        ipc_endpoint_owed_settled_locked(ep, record);
        ksync_spinlock_unlock(&ep->lock);
        kmem_free(record);
        return;
    }
    record->next = 0;
    if (ep->pending_tail) {
        ep->pending_tail->next = record;
    } else {
        ep->pending_head = record;
    }
    ep->pending_tail = record;
    ksync_spinlock_unlock(&ep->lock);
}

/* Releases every select set and endpoint owned by `owner_context_id`: each set
 * as ipc_select_destroy would, each endpoint through the teardown above. Then
 * delivers the hangups that context owed: one to every
 * destination its endpoints sent to, and one per ipc_context_watch on it.
 * Called from the process reap path, so the owner is already dead and cannot
 * race its own endpoints. A thread blocked on one of these endpoints is aborted
 * by the teardown and its ipc_recv_blocking_for re-resolve then answers
 * IPC_ERR_PEER_GONE. Context 0 is ignored, since it is the "no context"
 * sentinel and matching on it would release endpoints indiscriminately. */
/* Drop, from every surviving endpoint, the hangup records whose destination no
 * longer exists, and the notify grant of `released_context`. Caller holds
 * g_endpoint_table_lock and has just released that context's endpoints.
 *
 * A server records each client it replies to, so without this its list would
 * grow by one record per client it ever served, and every send would scan
 * them. Run at each release, it keeps each list to the destinations that are
 * alive, at the cost of one walk over all contacts per ended context. A grant
 * ends when its grantee context is released; pruning it in the same pass, under
 * the table lock that released the context's endpoints, is what
 * ipc_notify_grant's re-check relies on. The lock order is table -> endpoint,
 * so each ep->lock nests inside the table lock. */
static void ipc_endpoints_drop_dead_peers_locked(ipc_hangup_batch_t* batch,
                                                 uint32_t released_context) {
    list_iter_t it;
    for (ipc_endpoint_t* ep = (ipc_endpoint_t*)idtable_first(&g_endpoint_table, &it); ep;
         ep = (ipc_endpoint_t*)idtable_next(&it)) {
        ksync_spinlock_lock(&ep->lock);
        ipc_endpoint_drop_grant_locked(ep, released_context);
        for (ipc_owed_t** link = &ep->contacts; *link;) {
            ipc_owed_t* record = *link;
            if (idtable_get(&g_endpoint_table, record->destination)) {
                link = &record->next;
                continue;
            }
            *link = record->next;
            ep->contact_count--;
            record->next = batch->discard;
            batch->discard = record;
        }
        ksync_spinlock_unlock(&ep->lock);
    }
}

void ipc_endpoints_release_owner(uint32_t owner_context_id) {
    ipc_hangup_batch_t batch = {0};

    if (owner_context_id == 0) {
        return;
    }
    /* The context's select sets first, while the endpoints they watch still
     * exist to have their watchers removed, and before the endpoint table lock:
     * the file-wide order is select table -> endpoint table. */
    ksync_spinlock_lock(&g_select_table_lock);
    (void)idtable_release_owner(&g_select_table, owner_context_id, ipc_select_teardown, 0);
    ksync_spinlock_unlock(&g_select_table_lock);
    ksync_spinlock_lock(&g_endpoint_table_lock);
    (void)idtable_release_owner(&g_endpoint_table, owner_context_id, ipc_endpoint_teardown, &batch);
    ipc_endpoints_drop_dead_peers_locked(&batch, owner_context_id);
    /* Watches on the ended context are owed to their destinations; watches
     * recorded for it as the destination's owner (ipc_context_watch_once: the
     * offers a service received) are owed to no one any more. */
    for (ipc_owed_t** link = &g_context_watches; *link;) {
        ipc_owed_t* record = *link;
        if (record->owner_context_id == owner_context_id) {
            *link = record->next;
            record->next = batch.deliver;
            batch.deliver = record;
        } else if (record->destination_owner == owner_context_id) {
            *link = record->next;
            record->next = batch.discard;
            batch.discard = record;
        } else {
            link = &record->next;
        }
    }
    /* Awaits on the ended context are owed to their waiters; awaits whose
     * waiter was one of its endpoints are owed to no one any more. */
    for (ipc_owed_t** link = &g_peer_awaits; *link;) {
        ipc_owed_t* record = *link;
        if (record->owner_context_id == owner_context_id) {
            *link = record->next;
            record->next = batch.deliver;
            batch.deliver = record;
        } else if (record->destination_owner == owner_context_id) {
            *link = record->next;
            record->next = batch.discard;
            batch.discard = record;
        } else {
            link = &record->next;
        }
    }
    ksync_spinlock_unlock(&g_endpoint_table_lock);

    /* Outside the lock: every delivery needs it to resolve its destination. */
    while (batch.deliver) {
        ipc_owed_t* record = batch.deliver;
        batch.deliver = record->next;
        ipc_owed_deliver(record);
    }
    while (batch.discard) {
        ipc_owed_t* record = batch.discard;
        batch.discard = record->next;
        kmem_free(record);
    }
    if (batch.overflowed) {
        /* serial_printf_unlocked, not klog: this file is linked into the host
         * unit tests, which provide the serial shim and not the kernel log. */
        serial_printf_unlocked("[ipc] context %u: %u endpoint(s) could not record a hangup "
                               "destination; some peers keep the client's state\n",
                               (unsigned)owner_context_id,
                               (unsigned)batch.overflowed);
    }
}

int ipc_context_watch(uint32_t context_id, uint32_t destination) {
    ipc_owed_t* record = 0;

    if (context_id == IPC_CONTEXT_KERNEL || destination == IPC_ENDPOINT_NONE) {
        return IPC_ERR_INVALID;
    }
    record = (ipc_owed_t*)kmem_alloc(sizeof(*record));
    if (!record) {
        return IPC_ERR_FULL;
    }
    ipc_owed_init_hangup(record, destination, IPC_ENDPOINT_NONE, context_id);
    ksync_spinlock_lock(&g_endpoint_table_lock);
    record->next = g_context_watches;
    g_context_watches = record;
    ksync_spinlock_unlock(&g_endpoint_table_lock);
    return IPC_OK;
}

/* The pair's record is looked for first and allocated only on a miss, outside
 * the table lock, so the second pass repeats every check: the destination, the
 * watched context's endpoints and the pair may all have changed meanwhile. */
/* TODO(#1155): neither the second pass nor the duplicate check compares
 * destination_owner, so after an endpoint id wrap a stale watch for the
 * previous owner suppresses the new owner's, which then never gets its
 * hangup. */
int ipc_context_watch_once(uint32_t context_id, uint32_t destination, uint32_t destination_owner) {
    ipc_owed_t* record = 0;

    if (context_id == IPC_CONTEXT_KERNEL || destination == IPC_ENDPOINT_NONE) {
        return IPC_ERR_INVALID;
    }
    for (;;) {
        int rc = IPC_OK;
        int done = 0;

        ksync_spinlock_lock(&g_endpoint_table_lock);
        if (!idtable_get(&g_endpoint_table, destination)) {
            rc = IPC_ERR_NOENT;
            done = 1;
        } else if (idtable_count_for_owner(&g_endpoint_table, context_id) == 0u) {
            /* Its release has run (it frees every endpoint in the pass that
             * takes the watches), so a watch inserted now would never be
             * delivered. */
            rc = IPC_ERR_PEER_GONE;
            done = 1;
        } else {
            for (const ipc_owed_t* held = g_context_watches; held && !done; held = held->next) {
                done = held->owner_context_id == context_id && held->destination == destination;
            }
            if (!done && record) {
                ipc_owed_init_hangup(record, destination, IPC_ENDPOINT_NONE, context_id);
                record->destination_owner = destination_owner;
                record->next = g_context_watches;
                g_context_watches = record;
                record = 0;
                done = 1;
            }
        }
        ksync_spinlock_unlock(&g_endpoint_table_lock);
        if (done) {
            kmem_free(record);
            return rc;
        }
        record = (ipc_owed_t*)kmem_alloc(sizeof(*record));
        if (!record) {
            return IPC_ERR_FULL;
        }
#ifdef WASMOS_IPC_TEST_SEAMS
        if (g_ipc_test_before_watch_insert) {
            g_ipc_test_before_watch_insert(context_id, destination);
        }
#endif
    }
}

int ipc_peer_await(uint32_t caller_context, uint32_t waiter, uint32_t awaited) {
    ipc_owed_t* record = 0;

    if (caller_context == IPC_CONTEXT_KERNEL || waiter == IPC_ENDPOINT_NONE ||
        awaited == IPC_ENDPOINT_NONE) {
        return IPC_ERR_INVALID;
    }
    /* A pair already held is the common case (every IPC-future send registers
     * again), so the checks and the scan run first and the record is allocated
     * only on a miss. The allocation happens outside the table lock, so the
     * second pass repeats everything: either endpoint, or the pair, may have
     * changed meanwhile. */
    for (;;) {
        const ipc_endpoint_t* w = 0;
        const ipc_endpoint_t* a = 0;
        uint32_t owner = 0;
        int rc = IPC_OK;
        int done = 0;

        ksync_spinlock_lock(&g_endpoint_table_lock);
        w = (const ipc_endpoint_t*)idtable_get(&g_endpoint_table, waiter);
        a = (const ipc_endpoint_t*)idtable_get(&g_endpoint_table, awaited);
        if (!w || w->type != IPC_ENDPOINT_TYPE_MESSAGE) {
            rc = w ? IPC_ERR_INVALID : IPC_ERR_NOENT;
            done = 1;
        } else if (w->header.owner_context_id != caller_context) {
            rc = IPC_ERR_PERM;
            done = 1;
        } else if (!a) {
            rc = IPC_ERR_NOENT;
            done = 1;
        } else {
            owner = a->header.owner_context_id;
            done = owner == IPC_CONTEXT_KERNEL;
            /* Endpoints are released only with their owner, and that release
             * takes the pair's record out, so a record already held names
             * awaited's owner now. */
            for (const ipc_owed_t* held = g_peer_awaits; held && !done; held = held->next) {
                done = held->destination == waiter && held->arg0 == awaited;
            }
            if (!done && record) {
                ipc_owed_init_hangup(record, waiter, awaited, owner);
                record->destination_owner = caller_context;
                record->next = g_peer_awaits;
                g_peer_awaits = record;
                record = 0;
                done = 1;
            }
        }
        ksync_spinlock_unlock(&g_endpoint_table_lock);
        if (done) {
            kmem_free(record);
            return rc;
        }
        record = (ipc_owed_t*)kmem_alloc(sizeof(*record));
        if (!record) {
            return IPC_ERR_FULL;
        }
    }
}

int ipc_owed_reserve(uint32_t destination, uint32_t source, uint32_t type, ipc_owed_t** out_owed) {
    int rc = IPC_OK;
    uint32_t owner = 0;
    ipc_owed_t* record = 0;

    if (!out_owed) {
        return IPC_ERR_INVALID;
    }
    *out_owed = 0;
    if (destination == IPC_ENDPOINT_NONE) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep = ipc_endpoint_acquire(destination, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!ep) {
        return rc;
    }
    owner = ep->header.owner_context_id;
    ksync_spinlock_unlock(&ep->lock);

    record = (ipc_owed_t*)kmem_alloc(sizeof(*record));
    if (!record) {
        return IPC_ERR_FULL;
    }
    record->next = 0;
    record->destination = destination;
    record->destination_owner = owner;
    record->owner_context_id = 0;
    record->type = type;
    record->source = source;
    record->request_id = 0;
    record->reply = 0;
    record->offer_lender = 0;
    record->arg0 = 0;
    record->arg1 = 0;
    record->arg2 = 0;
    record->arg3 = 0;
    *out_owed = record;
    return IPC_OK;
}

void ipc_owed_post(ipc_owed_t* owed, uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    if (!owed) {
        return;
    }
    owed->arg0 = arg0;
    owed->arg1 = arg1;
    owed->arg2 = arg2;
    owed->arg3 = arg3;
    ipc_owed_deliver(owed);
}

void ipc_owed_cancel(ipc_owed_t* owed) {
    int rc = IPC_OK;

    if (!owed) {
        return;
    }
    if (owed->reply || owed->offer_lender) {
        ipc_endpoint_t* ep =
            ipc_endpoint_acquire(owed->destination, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
        if (ep) {
            /* Counted at reservation on the endpoint its owner then held; an
             * endpoint that changed owner since is another endpoint. */
            if (owed->destination_owner == 0 ||
                ep->header.owner_context_id == owed->destination_owner) {
                ipc_endpoint_owed_settled_locked(ep, owed);
            }
            ksync_spinlock_unlock(&ep->lock);
        }
    }
    kmem_free(owed);
}

void ipc_offer_cancel(ipc_owed_t* offer) {
    ipc_owed_cancel(offer);
}

/* The owner is read under the destination's lock and the record allocated
 * with no lock held; ipc_owed_deliver checks the owner again at delivery, so a
 * destination released and issued again in between drops the record. */
int ipc_kernel_send_owed(uint32_t destination, const ipc_message_t* message) {
    int rc = IPC_OK;
    uint32_t owner = 0;
    ipc_owed_t* record = 0;

    if (!message || destination == IPC_ENDPOINT_NONE) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep = ipc_endpoint_acquire(destination, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!ep) {
        return rc;
    }
    owner = ep->header.owner_context_id;
    ksync_spinlock_unlock(&ep->lock);

    record = (ipc_owed_t*)kmem_alloc(sizeof(*record));
    if (!record) {
        return WASMOS_NOMEM;
    }
    record->next = 0;
    record->destination = destination;
    record->destination_owner = owner;
    record->owner_context_id = 0;
    record->type = message->type;
    record->source = message->source;
    record->request_id = message->request_id;
    record->reply = 0;
    record->offer_lender = 0;
    record->arg0 = message->arg0;
    record->arg1 = message->arg1;
    record->arg2 = message->arg2;
    record->arg3 = message->arg3;
#ifdef WASMOS_IPC_TEST_SEAMS
    if (g_ipc_test_before_owed_deliver) {
        g_ipc_test_before_owed_deliver(destination);
    }
#endif
    ipc_owed_deliver(record);
    /* After delivery, with the destination's lock dropped: noting the contact
     * takes the source's lock (one endpoint lock at a time). */
    ipc_endpoint_note_contact(message->source, destination);
    return IPC_OK;
}

/* Take one of `lender`'s IPC_OFFERS_OWED_MAX places toward `grantee_endpoint`,
 * under that endpoint's lock, and report its owner. Returns IPC_OK, the
 * acquire's code, WASMOS_FULL at the bound, or WASMOS_NOMEM when the count
 * entry cannot be allocated. The list grows under the lock (container_alloc),
 * as the grant list does. */
static int ipc_offer_count_take(uint32_t grantee_endpoint, uint32_t lender,
                                uint32_t* out_grantee_context) {
    int rc = IPC_OK;
    ipc_endpoint_t* ep = ipc_endpoint_acquire(grantee_endpoint, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!ep) {
        return rc;
    }
    *out_grantee_context = ep->header.owner_context_id;
    ipc_offer_count_t* c = ipc_endpoint_find_offer_locked(ep, lender);
    if (c) {
        if (c->in_flight >= IPC_OFFERS_OWED_MAX) {
            ksync_spinlock_unlock(&ep->lock);
            return WASMOS_FULL;
        }
        c->in_flight++;
        ksync_spinlock_unlock(&ep->lock);
        return IPC_OK;
    }
    if (!ep->offers.ops &&
        list_init(&ep->offers, (uint32_t)sizeof(ipc_offer_count_t), LIST_IMPL_LINKED, 0) != 0) {
        ksync_spinlock_unlock(&ep->lock);
        return WASMOS_NOMEM;
    }
    c = (ipc_offer_count_t*)list_alloc(&ep->offers);
    if (!c) {
        ksync_spinlock_unlock(&ep->lock);
        return WASMOS_NOMEM;
    }
    c->lender = lender;
    c->in_flight = 1u;
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

/* The count is taken first, under the endpoint's lock, so concurrent
 * reservations at the bound serialise there and nothing is allocated for a
 * refused one. The record is allocated with no lock held and then names the
 * owner seen when the count was taken; the watch's own pass re-checks that the
 * endpoint still exists. Every refusal after the count gives it back through
 * ipc_owed_cancel, which settles it on the endpoint that owner still holds. */
int ipc_offer_reserve(uint32_t grantee_endpoint, uint32_t lender_context,
                      uint32_t* out_grantee_context, ipc_owed_t** out_offer) {
    uint32_t grantee_context = 0;
    ipc_owed_t* record = 0;

    if (!out_offer || !out_grantee_context) {
        return IPC_ERR_INVALID;
    }
    *out_offer = 0;
    *out_grantee_context = 0;
    if (lender_context == IPC_CONTEXT_KERNEL || grantee_endpoint == IPC_ENDPOINT_NONE) {
        return IPC_ERR_INVALID;
    }
    int rc = ipc_offer_count_take(grantee_endpoint, lender_context, &grantee_context);
    if (rc != IPC_OK) {
        return rc;
    }
    record = (ipc_owed_t*)kmem_alloc(sizeof(*record));
    if (!record) {
        ipc_endpoint_t* ep = ipc_endpoint_acquire(grantee_endpoint, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
        if (ep) {
            if (ep->header.owner_context_id == grantee_context) {
                ipc_endpoint_offer_settled_locked(ep, lender_context);
            }
            ksync_spinlock_unlock(&ep->lock);
        }
        return WASMOS_NOMEM;
    }
    record->next = 0;
    record->destination = grantee_endpoint;
    record->destination_owner = grantee_context;
    record->owner_context_id = 0;
    record->type = WASMOS_IPC_BORROW_OFFER;
    record->source = IPC_ENDPOINT_NONE;
    record->request_id = 0;
    record->reply = 0;
    record->offer_lender = lender_context;
    record->arg0 = 0;
    record->arg1 = 0;
    record->arg2 = 0;
    record->arg3 = 0;
    /* TODO(#1155): the watch is taken before xfer_buffer_offer.c's refusals
     * (grantee owned by context 0, a self-borrow, a buffer not the lender's)
     * run, and a refused offer leaves it: the lender's exit then sends the
     * grantee endpoint a stray hangup. */
    rc = ipc_context_watch_once(lender_context, grantee_endpoint, grantee_context);
    if (rc != IPC_OK) {
        ipc_owed_cancel(record);
        return rc == IPC_ERR_FULL ? WASMOS_NOMEM : rc;
    }
    *out_grantee_context = grantee_context;
    *out_offer = record;
    return IPC_OK;
}

int ipc_endpoint_reserve_replies(uint32_t owner_context_id, uint32_t endpoint,
                                 ipc_reply_request_fn is_request) {
    int rc = IPC_OK;
    if (!is_request) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep =
        ipc_endpoint_acquire_owned(endpoint, IPC_ENDPOINT_TYPE_MESSAGE, owner_context_id, &rc);
    if (!ep) {
        return rc;
    }
    ep->reply_requests = is_request;
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

/* The record is allocated with no lock held and counted under the
 * destination's lock afterwards; a destination that went or changed owner in
 * between is refused as gone, since its owner at reservation is the one the
 * reply may reach. */
int ipc_reply_reserve(uint32_t destination, uint32_t source, uint32_t request_id,
                      ipc_owed_t** out_owed) {
    int rc = IPC_OK;
    uint32_t owner = 0;
    ipc_owed_t* record = 0;

    if (!out_owed) {
        return IPC_ERR_INVALID;
    }
    *out_owed = 0;
    if (destination == IPC_ENDPOINT_NONE) {
        return IPC_ERR_INVALID;
    }
    ipc_endpoint_t* ep = ipc_endpoint_acquire(destination, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (!ep) {
        return rc;
    }
    owner = ep->header.owner_context_id;
    ksync_spinlock_unlock(&ep->lock);

    record = (ipc_owed_t*)kmem_alloc(sizeof(*record));
    if (!record) {
        return IPC_ERR_FULL;
    }
    ep = ipc_endpoint_acquire(destination, IPC_ENDPOINT_TYPE_MESSAGE, &rc);
    if (ep && ep->header.owner_context_id != owner) {
        ksync_spinlock_unlock(&ep->lock);
        ep = 0;
        rc = IPC_ERR_NOENT;
    }
    if (!ep) {
        kmem_free(record);
        return rc;
    }
    __atomic_store_n(&ep->replies_owed,
                     __atomic_load_n(&ep->replies_owed, __ATOMIC_RELAXED) + 1u,
                     __ATOMIC_RELAXED);
    ksync_spinlock_unlock(&ep->lock);

    record->next = 0;
    record->destination = destination;
    record->destination_owner = owner;
    record->owner_context_id = 0;
    record->type = 0;
    record->source = source;
    record->request_id = request_id;
    record->reply = 1u;
    record->offer_lender = 0;
    record->arg0 = 0;
    record->arg1 = 0;
    record->arg2 = 0;
    record->arg3 = 0;
    *out_owed = record;
    return IPC_OK;
}

void ipc_reply_post(ipc_owed_t* owed, uint32_t type, uint32_t arg0, uint32_t arg1, uint32_t arg2,
                    uint32_t arg3) {
    if (!owed) {
        return;
    }
    owed->type = type;
    ipc_owed_post(owed, arg0, arg1, arg2, arg3);
}

/* -------------------------------------------------------------------------
 * Select-set API
 * ------------------------------------------------------------------------- */

/*
 * Caller holds g_select_table_lock.  *out_rc separates the two reasons a lookup
 * fails: there is no such set (IPC_ERR_NOENT) versus there is one and it
 * belongs to somebody else (IPC_ERR_PERM).  The distinction is what tells a
 * caller whether re-resolving the handle could ever help.
 */
static ipc_select_t* ipc_select_find(uint32_t select_id, uint32_t owner_context_id, int* out_rc) {
    ipc_select_t* sel = (ipc_select_t*)idtable_get(&g_select_table, select_id);
    if (!sel) {
        *out_rc = IPC_ERR_NOENT;
        return 0;
    }
    if (owner_context_id != IPC_CONTEXT_KERNEL &&
        sel->header.owner_context_id != owner_context_id) {
        *out_rc = IPC_ERR_PERM;
        return 0;
    }
    *out_rc = IPC_OK;
    return sel;
}

/* Allocates an empty select set owned by `owner_context_id`.  IPC_OK with
 * *out_select_id set, IPC_ERR_INVALID for a NULL out pointer or a context the
 * store rejects, IPC_ERR_FULL when the per-context quota is reached or the store
 * cannot grow.  The set watches nothing until ipc_select_add is called, and a
 * wait on an empty set therefore blocks until its timeout.  The caller owns the
 * id and destroys it with ipc_select_destroy; whatever it still holds when its
 * process is reaped goes with ipc_endpoints_release_owner. */
int ipc_select_create(uint32_t owner_context_id, uint32_t* out_select_id) {
    if (!out_select_id) {
        return IPC_ERR_INVALID;
    }
    ksync_spinlock_lock(&g_select_table_lock);
    /* The per-context quota is the component's: a context at its ceiling is
     * refused before the store is asked to grow, so it cannot take the memory
     * another context would have used. */
    int status = WASMOS_OK;
    ipc_select_t* sel = (ipc_select_t*)idtable_alloc(&g_select_table, owner_context_id, &status);
    if (!sel) {
        ksync_spinlock_unlock(&g_select_table_lock);
        return status == WASMOS_INVAL ? IPC_ERR_INVALID : IPC_ERR_FULL;
    }
    sel->ready_ep = IPC_ENDPOINT_NONE;
    sel->ep_count = 0;
    sel->scan_cursor = 0;
    sched_event_init(&sel->event, SCHED_EVENT_TYPE_SELECT);
    *out_select_id = sel->header.id;
    ksync_spinlock_unlock(&g_select_table_lock);
    return IPC_OK;
}

int ipc_select_add(uint32_t select_id, uint32_t endpoint_id, uint32_t owner_context_id) {
    int rc = IPC_OK;
    ksync_spinlock_lock(&g_select_table_lock);
    ipc_select_t* sel = ipc_select_find(select_id, owner_context_id, &rc);
    if (!sel) {
        ksync_spinlock_unlock(&g_select_table_lock);
        return rc;
    }
    /*
     * Adding an endpoint the set already watches is a no-op, not a second
     * registration.  Callers routinely build a set from several handles that
     * can legitimately coincide -- a service whose reply and event endpoints
     * are the same -- so refusing would fail them at startup for a harmless
     * call.  Registering twice is worse than refusing: it burns one of only
     * IPC_SELECT_EPS_MAX watch slots and leaves two poll watchers, so a single
     * send runs ipc_select_signal twice (invisibly, since the second signal
     * only rewrites the latch, and readiness comes from the queue anyway).
     *
     * Checked before the capacity test on purpose: re-adding an endpoint to a
     * full set is still correct, because it is already being watched.
     */
    for (uint32_t i = 0; i < sel->ep_count; ++i) {
        if (sel->ep_ids[i] == endpoint_id) {
            ksync_spinlock_unlock(&g_select_table_lock);
            return IPC_OK;
        }
    }
    if (sel->ep_count >= IPC_SELECT_EPS_MAX) {
        ksync_spinlock_unlock(&g_select_table_lock);
        return IPC_ERR_FULL;
    }
    /*
     * Register the push watcher on the endpoint.  A failure here has to be
     * reported: without a watcher the endpoint can never signal this set, so
     * reporting IPC_OK would hand the caller a set that blocks forever on an
     * endpoint it believes it is watching.
     *
     * An endpoint_id that does not resolve is refused rather than recorded, for
     * the same reason: recording it yields the same silent-never-ready set,
     * with the caller told the endpoint is watched.  Reachable from a guest --
     * WARP's hostcall shim casts a negative handle to IPC_ENDPOINT_NONE and
     * passes it through (tests/unit/test_hostcall_ipc.cpp covers it).
     */
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint_id);
    if (!ep) {
        ksync_spinlock_unlock(&g_select_table_lock);
        return IPC_ERR_NOENT;
    }
    if (!ep->poll_struct) {
        ep->poll_struct = poll_struct_alloc();
    }
    if (!ep->poll_struct || poll_struct_add(ep->poll_struct, POLL_EV_IN, sel) != 0) {
        ksync_spinlock_unlock(&ep->lock);
        ksync_spinlock_unlock(&g_select_table_lock);
        return IPC_ERR_FULL;
    }
    ksync_spinlock_unlock(&ep->lock);

    sel->ep_ids[sel->ep_count++] = endpoint_id;
    ksync_spinlock_unlock(&g_select_table_lock);
    return IPC_OK;
}

/* Is this endpoint readable right now?  A message endpoint with a queued
 * message and a notification endpoint with an unconsumed count are the two
 * forms readiness takes, and ipc_select_add accepts both kinds. */
static int ipc_endpoint_is_ready(uint32_t endpoint_id) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint_id);
    if (!ep) {
        return 0;
    }
    int ready =
        (ep->type == IPC_ENDPOINT_TYPE_NOTIFICATION) ? (ep->notify_count != 0) : (ep->count != 0);
    ksync_spinlock_unlock(&ep->lock);
    return ready;
}

/* Report the first watched endpoint that holds something, starting from
 * sel->scan_cursor and advancing it past whatever is found.
 *
 * This is what makes a select set level-triggered.  ready_ep alone is an edge:
 * a single latch, written by every signal, so readiness that is not consumed
 * one-for-one is lost -- a send that lands before ipc_select_add registers the
 * watcher raises no signal at all, and two signals before a wait collapse into
 * one.  Either way the message stays queued on an endpoint nobody is told
 * about, and the set's owner parks until some unrelated later send happens to
 * re-arm it.  Scanning the queues makes the queues themselves the authority,
 * so no reactor has to re-poll its endpoints by hand to be correct.
 *
 * Caller holds g_select_table_lock; this takes ep->lock per endpoint, which is
 * the file-wide order (g_select_table_lock -> g_endpoint_table_lock ->
 * ep->lock).  It must therefore run BEFORE sel->event.lock is taken, since an
 * event lock is last in that order. */
static int ipc_select_scan_ready(ipc_select_t* sel, uint32_t* out_ready_ep) {
    if (sel->ep_count == 0) {
        return 0;
    }
    if (sel->scan_cursor >= sel->ep_count) {
        sel->scan_cursor = 0;
    }
    for (uint32_t n = 0; n < sel->ep_count; ++n) {
        uint32_t i = (sel->scan_cursor + n) % sel->ep_count;
        if (ipc_endpoint_is_ready(sel->ep_ids[i])) {
            sel->scan_cursor = (i + 1u) % sel->ep_count;
            *out_ready_ep = sel->ep_ids[i];
            return 1;
        }
    }
    return 0;
}

/* Drop the wake hint after a scan has answered the wait.
 *
 * Safe only on the path that returns to the caller, never on the path that goes
 * on to block: the latch is the sole record of a signal that lands after the
 * scan, so clearing it before parking would lose that wake.  On the returning
 * path it carries nothing the queues do not -- whatever it names is either
 * still queued, and so found by the next scan, or already drained.  Clearing it
 * is what keeps a drained set from reporting one stale endpoint per idle
 * transition.
 *
 * Caller holds g_select_table_lock and no endpoint lock, so taking event.lock
 * here follows the file-wide order. */
static void ipc_select_clear_latch(ipc_select_t* sel) {
    ksync_spinlock_lock(&sel->event.lock);
    sel->ready_ep = IPC_ENDPOINT_NONE;
    ksync_spinlock_unlock(&sel->event.lock);
}

/* Consume the readiness latch.  Caller holds sel->event.lock, which the struct
 * comment names as the single authority for ready_ep.  Returns 1 if an
 * endpoint was taken. */
static int ipc_select_take_ready(ipc_select_t* sel, uint32_t* out_ready_ep) {
    if (sel->ready_ep == IPC_ENDPOINT_NONE) {
        return 0;
    }
    *out_ready_ep = sel->ready_ep;
    sel->ready_ep = IPC_ENDPOINT_NONE;
    return 1;
}

int ipc_select_wait(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_ready_ep,
                    uint32_t timeout_ms) {
    if (!out_ready_ep) {
        return IPC_ERR_INVALID;
    }

    int find_rc = IPC_OK;
    ipc_select_t* sel = 0;
    for (;;) {
        ksync_spinlock_lock(&g_select_table_lock);
        sel = ipc_select_find(select_id, owner_context_id, &find_rc);
        if (!sel) {
            ksync_spinlock_unlock(&g_select_table_lock);
            return find_rc;
        }

        /* Readiness is a property of the watched queues, so ask them first.
         * The latch below is only a wake hint; it can be stale, collapsed, or
         * never have been written (see ipc_select_scan_ready).  Running the scan
         * here, under the table lock and before any event lock, keeps the
         * file-wide lock order and opens no lost-wakeup window: a signal that
         * lands between this scan and the event.lock acquisition below writes
         * ready_ep under that lock, so the take below still sees it. */
        if (ipc_select_scan_ready(sel, out_ready_ep)) {
            ipc_select_clear_latch(sel);
            ksync_spinlock_unlock(&g_select_table_lock);
            return IPC_OK;
        }

        /* Acquire event.lock BEFORE releasing g_select_table_lock.  It does two
         * jobs at once, and both are required.
         *
         * It closes the SMP lost-wakeup window around the block:
         * ipc_select_signal holds event.lock while it writes ready_ep and calls
         * sched_event_wake_one, so any signal firing after this point must wait
         * until this thread is already in the wait_list inside sched_event_wait.
         *
         * It also puts the take below on the same lock the signal writes under.
         * Reading ready_ep under g_select_table_lock instead races a concurrent
         * signal and can overwrite the endpoint that signal just published with
         * IPC_ENDPOINT_NONE, dropping that readiness entirely: the set then
         * blocks until some *later* message arrives, and the queued one is never
         * looked at. */
        ksync_spinlock_lock(&sel->event.lock);
        ksync_spinlock_unlock(&g_select_table_lock);

        /* A latch found after an empty scan is never reported as it stands.  It
         * is either a signal that landed after the scan, whose message the next
         * scan finds (a send enqueues before it signals, both under ep->lock),
         * or a stale one whose message was drained elsewhere -- typically
         * through another set watching the same endpoint, since every set on an
         * endpoint latches on every send.  Reporting a stale latch makes the
         * wait return at once on an empty endpoint; a caller that answers that
         * by sending a request whose reply re-arms the latch never parks again.
         * So the latch is consumed and the queues are asked once more.  Each
         * extra pass consumes a signal raised after the previous scan. */
        uint32_t hint = IPC_ENDPOINT_NONE;
        if (!ipc_select_take_ready(sel, &hint)) {
            break;
        }
        ksync_spinlock_unlock(&sel->event.lock);
    }

    /* sched_event_wait releases sel->event.lock before yielding. A non-zero
     * timeout_ms wakes the caller after the deadline (returning IPC_EMPTY). */
    sched_event_wait(&sel->event, timeout_ms);

    /* `sel` cannot be trusted after the wake. A concurrent destroy wakes its
     * waiters and then RELEASES the set's storage, so the parked-on pointer may
     * be freed or reused. Re-resolve by id under the table lock; gone means
     * IPC_EMPTY, the same answer a timeout gives, because there is nothing to
     * report either way.
     *
     * Re-resolving by id goes through ipc_select_find, which re-checks the owner
     * context.  idtable only recycles a freed id after the id space has wrapped,
     * and even then the owner check is what guarantees this waiter cannot be
     * handed a set that now belongs to somebody else. */
    ksync_spinlock_lock(&g_select_table_lock);
    sel = ipc_select_find(select_id, owner_context_id, &find_rc);
    if (!sel) {
        ksync_spinlock_unlock(&g_select_table_lock);
        return IPC_EMPTY;
    }
    if (ipc_select_scan_ready(sel, out_ready_ep)) {
        ipc_select_clear_latch(sel);
        ksync_spinlock_unlock(&g_select_table_lock);
        return IPC_OK;
    }
    /* Nothing queued after the wake: a timeout, a teardown, or a signal whose
     * message another receiver took first.  The latch is dropped rather than
     * reported, for the reason given above; a message that arrives after this
     * scan is still queued, so the caller's next wait finds it. */
    ipc_select_clear_latch(sel);
    ksync_spinlock_unlock(&g_select_table_lock);
    return IPC_EMPTY; /* EMPTY = spurious/timeout; caller retries */
}

/* Convenience: create a select set watching `endpoints[0..count)`. Avoids each
 * in-kernel service repeating the create + add-loop boilerplate. On failure the
 * partially-built set is destroyed. */
int ipc_select_listen(uint32_t owner_context_id, const uint32_t* endpoints, uint32_t count,
                      uint32_t* out_select_id) {
    uint32_t sel = 0;
    int rc;
    if (!endpoints || !out_select_id || count == 0) {
        return IPC_ERR_INVALID;
    }
    rc = ipc_select_create(owner_context_id, &sel);
    if (rc != IPC_OK) {
        return rc;
    }
    for (uint32_t i = 0; i < count; ++i) {
        rc = ipc_select_add(sel, endpoints[i], owner_context_id);
        if (rc != IPC_OK) {
            ipc_select_destroy(sel, owner_context_id);
            return rc;
        }
    }
    *out_select_id = sel;
    return IPC_OK;
}

/* Convenience: block until any endpoint in the set has a message, then dequeue
 * it.  Returns IPC_OK with *out_endpoint / *out_message set, IPC_EMPTY on a
 * spurious wake or a lost race for the message (caller should loop), or an
 * error code.  This is the standard select-style receive loop body for
 * in-kernel services (process-manager, ...). */
int ipc_select_recv(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_endpoint,
                    ipc_message_t* out_message, uint32_t timeout_ms) {
    uint32_t ready = IPC_ENDPOINT_NONE;
    int rc;
    if (!out_message) {
        return IPC_ERR_INVALID;
    }
    rc = ipc_select_wait(select_id, owner_context_id, &ready, timeout_ms);
    if (rc != IPC_OK) {
        return rc; /* IPC_EMPTY (spurious) or error */
    }
    if (out_endpoint) {
        *out_endpoint = ready;
    }
    return ipc_recv_for(owner_context_id, ready, out_message);
}

/* What a select set holds, undone, short of freeing its slot: its watcher on
 * every endpoint it watches is removed and anyone parked on it is woken with
 * ABORT.  Runs from ipc_select_destroy and, through idtable_release_owner, from
 * ipc_endpoints_release_owner; both hold g_select_table_lock and free the slot
 * afterwards.  Takes each endpoint's lock through ipc_endpoint_get and then the
 * set's event lock, the file-wide order. */
static void ipc_select_teardown(void* elem, void* user) {
    ipc_select_t* sel = (ipc_select_t*)elem;
    (void)user;
    for (uint32_t i = 0; i < sel->ep_count; i++) {
        ipc_endpoint_t* ep = ipc_endpoint_get(sel->ep_ids[i]);
        if (ep) {
            if (ep->poll_struct) {
                poll_struct_remove(ep->poll_struct, sel);
            }
            ksync_spinlock_unlock(&ep->lock);
        }
    }
    ksync_spinlock_lock(&sel->event.lock);
    sched_event_abort_all(&sel->event);
    ksync_spinlock_unlock(&sel->event.lock);
    sel->ep_count = 0;
}

/* Unregisters the set from every endpoint it watches, aborts anyone parked on
 * it, and frees the id.  Silent on failure by design — there is nothing a caller
 * could do about "the set was already gone" or "it is not yours", and both leave
 * the system in the state the caller wanted.
 *
 * Takes g_select_table_lock and then, per watched endpoint, ep->lock via
 * ipc_endpoint_get: the file-wide order (see ipc_send_from), so it must not be
 * called with an endpoint lock held.  A waiter woken by the abort here re-
 * resolves the id under the table lock and finds it gone; that re-resolve is why
 * the free is safe while a thread still holds a stale `sel` pointer. */
void ipc_select_destroy(uint32_t select_id, uint32_t owner_context_id) {
    int rc = IPC_OK;
    ksync_spinlock_lock(&g_select_table_lock);
    ipc_select_t* sel = ipc_select_find(select_id, owner_context_id, &rc);
    if (!sel) {
        ksync_spinlock_unlock(&g_select_table_lock);
        return;
    }
    ipc_select_teardown(sel, 0);
    (void)idtable_free(&g_select_table, select_id);
    ksync_spinlock_unlock(&g_select_table_lock);
}

#ifdef WASMOS_IPC_TEST_SEAMS
void ipc_test_set_next_endpoint_id(uint32_t next_id, int wrapped) {
    ksync_spinlock_lock(&g_endpoint_table_lock);
    idtable_test_set_next_id(&g_endpoint_table, next_id, wrapped);
    ksync_spinlock_unlock(&g_endpoint_table_lock);
}

int ipc_test_set_notify_count(uint32_t endpoint, uint32_t value) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    if (!ep) {
        return IPC_ERR_NOENT;
    }
    ep->notify_count = value;
    ksync_spinlock_unlock(&ep->lock);
    return IPC_OK;
}

void (*g_ipc_test_after_contact_insert)(uint32_t source, uint32_t destination) = 0;
void (*g_ipc_test_before_grant_insert)(uint32_t endpoint, uint32_t grantee_endpoint) = 0;
void (*g_ipc_test_after_grant_insert)(uint32_t endpoint, uint32_t grantee_endpoint) = 0;

void (*g_ipc_test_before_watch_insert)(uint32_t context_id, uint32_t destination) = 0;
void (*g_ipc_test_before_owed_deliver)(uint32_t destination) = 0;

uint32_t ipc_test_offers_in_flight(uint32_t endpoint, uint32_t lender) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    uint32_t count = 0;
    if (!ep) {
        return 0;
    }
    const ipc_offer_count_t* c = ipc_endpoint_find_offer_locked(ep, lender);
    count = c ? c->in_flight : 0u;
    ksync_spinlock_unlock(&ep->lock);
    return count;
}

uint32_t ipc_test_offer_lenders(uint32_t endpoint) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    uint32_t count = 0;
    list_iter_t it;
    if (!ep) {
        return 0;
    }
    if (ep->offers.ops) {
        for (void* c = list_first(&ep->offers, &it); c; c = list_next(&it)) {
            count++;
        }
    }
    ksync_spinlock_unlock(&ep->lock);
    return count;
}

uint32_t ipc_test_context_watch_count(uint32_t context_id, uint32_t destination) {
    uint32_t count = 0;
    ksync_spinlock_lock(&g_endpoint_table_lock);
    for (const ipc_owed_t* h = g_context_watches; h; h = h->next) {
        if (h->owner_context_id == context_id && h->destination == destination) {
            count++;
        }
    }
    ksync_spinlock_unlock(&g_endpoint_table_lock);
    return count;
}

uint32_t ipc_test_grant_count(uint32_t endpoint) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    uint32_t count = 0;
    if (!ep) {
        return 0;
    }
    count = ep->grant_count;
    ksync_spinlock_unlock(&ep->lock);
    return count;
}

uint32_t ipc_test_contact_count(uint32_t endpoint) {
    ipc_endpoint_t* ep = ipc_endpoint_get(endpoint);
    uint32_t count = 0;
    if (!ep) {
        return 0;
    }
    count = ep->contact_count;
    ksync_spinlock_unlock(&ep->lock);
    return count;
}
#endif

void ipc_select_signal(struct ipc_select* sel, uint32_t ep_id) {
    if (!sel) {
        return;
    }
    /* event.lock protects both ready_ep and the wait_list, matching
     * ipc_select_wait()'s critical section.  A separate lock for ready_ep would
     * reopen the SMP lost-wakeup window described on the struct. */
    ksync_spinlock_lock(&sel->event.lock);
    sel->ready_ep = ep_id;
    sched_event_wake_one(&sel->event, ep_id, SCHED_PEND_OK);
    ksync_spinlock_unlock(&sel->event.lock);
}

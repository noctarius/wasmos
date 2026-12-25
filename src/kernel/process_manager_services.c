/* process_manager_services.c - PM service registration and discovery.
 * Maintains the name -> endpoint table (pm_service_set / pm_service_lookup) plus
 * the SVC_IPC_* handlers over it, the virtual-class registry bridge (class
 * register/lookup/subscribe and the exit-driven reap that fires REMOVE events),
 * and the subsystem broker / exec-handler registrations. */
#include "process_manager_internal.h"
#include "capability.h"
#include "klog.h"
#include "process.h"
#include "process_manager.h"
#include "service_class_registry.h"
#include "service_name_watch.h"
#include "string.h"
#include "subsystem_registry.h"

/* PM context that owns the endpoints class-event pushes are sent from, plus a
 * one-time event-sink install. Set lazily by any class handler / the reap tick,
 * all of which carry the PM context id. */
static uint32_t g_svc_class_ctx;
static uint8_t g_svc_class_sink_set;

/* Push an SVC_IPC_CLASS_EVENT to a subscriber's notify endpoint. */
static void pm_service_class_event_sink(void* user, uint32_t notify_endpoint, uint32_t event,
                                        const char* class_name, uint32_t instance,
                                        uint32_t endpoint, uint32_t pid) {
    ipc_message_t ev;
    (void)user;
    (void)class_name;
    ev.type = SVC_IPC_CLASS_EVENT;
    ev.source = g_pm.proc_endpoint;
    ev.destination = notify_endpoint;
    ev.request_id = 0;
    ev.arg0 = event;
    ev.arg1 = instance;
    ev.arg2 = endpoint;
    ev.arg3 = pid;
    (void)ipc_send_from(g_svc_class_ctx, notify_endpoint, &ev);
}

/* A provider/subscriber owner is alive while its process exists and has not
 * exited (process_get_exit_status returns 0 only once a status is available). */
int pm_service_owner_alive(uint32_t owner_context_id) {
    process_t* p = process_find_by_context(owner_context_id);
    int32_t status = 0;
    if (!p) {
        return 0;
    }
    return process_get_exit_status(p->pid, &status) != 0;
}

static int pm_service_class_alive(void* user, uint32_t owner_ctx) {
    (void)user;
    return pm_service_owner_alive(owner_ctx);
}

/* Push an SVC_IPC_NAME_EVENT to a name subscriber's notify endpoint. A full
 * queue asks for a retry: the watcher learns the binding from this event alone. */
static int pm_service_name_event_sink(void* user, uint32_t notify_endpoint, uint32_t event,
                                      uint32_t cookie, uint32_t endpoint, uint32_t pid) {
    int rc;
    ipc_message_t ev;
    (void)user;
    ev.type = SVC_IPC_NAME_EVENT;
    ev.source = g_pm.proc_endpoint;
    ev.destination = notify_endpoint;
    ev.request_id = 0;
    ev.arg0 = event;
    ev.arg1 = cookie;
    ev.arg2 = endpoint;
    ev.arg3 = pid;
    rc = ipc_send_from(g_svc_class_ctx, notify_endpoint, &ev);
    if (rc == IPC_OK) {
        return SERVICE_NAME_WATCH_DELIVERED;
    }
    return rc == IPC_ERR_FULL ? SERVICE_NAME_WATCH_RETRY : SERVICE_NAME_WATCH_DROPPED;
}

static void pm_service_class_ensure(uint32_t pm_context_id) {
    g_svc_class_ctx = pm_context_id;
    if (!g_svc_class_sink_set) {
        service_class_registry_set_event_sink(pm_service_class_event_sink, 0);
        service_name_watch_set_event_sink(pm_service_name_event_sink, 0);
        g_svc_class_sink_set = 1;
    }
}

/* Reports a name binding to its subscribers. Events are sent FROM the PM's
 * context, which is known only once the PM has dispatched; a bind before that
 * (the in-kernel framebuffer's "fb") has no subscriber to tell, since
 * subscribing is itself a PM request. */
static void pm_service_name_bound(const char* name, uint32_t endpoint, uint32_t owner_context_id) {
    process_t* provider;
    if (g_svc_class_ctx == 0) {
        return;
    }
    provider = process_find_by_context(owner_context_id);
    service_name_watch_bound(
        name, endpoint, provider ? provider->pid : 0u, pm_service_class_alive, 0);
}

/* Periodic exit-driven sweep: purge class providers/subscribers whose owner has
 * died, firing REMOVE events. Called from the PM run loop's reap path.
 *
 * The flat NAME table is deliberately NOT swept here. It is reclaimed lazily, by
 * pm_service_set when a new owner claims a name a dead one held -- see the note
 * there. A sweep would walk every entry and resolve every owner on EVERY
 * dispatch, and that cost is not theoretical: it starved the bring-up it was
 * sweeping for, and tests/test_volume_manager.py caught it as a broker self-test
 * that never finished. That test exists because the same shape -- re-reading the
 * process table once per dispatch -- had already been removed from the broker
 * once. */
void pm_services_reap(uint32_t pm_context_id) {
    pm_service_class_ensure(pm_context_id);
    service_class_registry_reap_dead(pm_service_class_alive, 0);
    service_name_watch_retry_pending();
}

/* Inverse of pm_pack_name_args: reassembles up to 16 bytes of name from four IPC
 * argument words, little-endian within each word, into `out`.
 *
 * Always NUL-terminates within out_len, stopping at the first NUL byte or when
 * out_len-1 characters have been written — so a name that filled all 16 bytes
 * with no terminator comes back truncated to out_len-1 rather than overrunning.
 * A NULL `out` or out_len 0 is a no-op, which leaves the caller's buffer
 * untouched; every caller here passes a stack buffer and then tests out[0]. */
void pm_unpack_name_args(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, char* out,
                         uint32_t out_len) {
    uint32_t args[4] = {arg0, arg1, arg2, arg3};
    uint32_t pos = 0;
    if (!out || out_len == 0) {
        return;
    }
    for (uint32_t i = 0; i < 4 && pos + 1 < out_len; ++i) {
        uint32_t v = args[i];
        for (uint32_t b = 0; b < 4 && pos + 1 < out_len; ++b) {
            char c = (char)(v & 0xFF);
            if (c == '\0') {
                out[pos] = '\0';
                return;
            }
            out[pos++] = c;
            v >>= 8;
        }
    }
    out[pos] = '\0';
}

/* Packs a service name into the four IPC argument words, little-endian within
 * each word.  out[] is zeroed first, so a short name is implicitly NUL-padded.
 *
 * Capacity is exactly 16 bytes and the excess is DROPPED SILENTLY: a 16-byte
 * name carries no terminator, and anything longer is truncated to 16 with no
 * indication.  Callers that need longer names use the descriptor form
 * (SVC_IPC_REGISTER_DESC_REQ) instead.  A NULL out is a no-op; a NULL name
 * yields four zero words, which unpacks to the empty string. */
void pm_pack_name_args(const char* name, uint32_t out[4]) {
    if (!out) {
        return;
    }
    for (uint32_t i = 0; i < 4; ++i) {
        out[i] = 0;
    }
    if (!name) {
        return;
    }
    uint32_t idx = 0;
    for (uint32_t i = 0; name[i] && idx < 16; ++i, ++idx) {
        uint32_t slot = idx / 4;
        uint32_t shift = (idx % 4) * 8;
        out[slot] |= ((uint32_t)(uint8_t)name[i]) << shift;
    }
}

/* Mirrors a just-registered service into the g_pm cache the kernel reads
 * directly, for the handful of names PM itself and other kernel code need
 * without a lookup round trip.  A name outside that set is ignored, so this is
 * always safe to call after pm_service_set.
 *
 * "fs" is the one conditional case: it only fills the slot while it is still
 * empty, so a "fs.vfs" registration keeps priority and a plain FS backend
 * registering later cannot displace VFS as the spawn path's file source. */
void pm_update_well_known_service_endpoint(const char* name, uint32_t endpoint) {
    if (!name) {
        return;
    }
    if (strcmp(name, "fs.vfs") == 0) {
        pm_atomic_store_u32(&g_pm.fs_endpoint, endpoint);
        return;
    }
    if (strcmp(name, "fs") == 0) {
        /* Keep path-based process spawns on VFS once it is available. */
        if (pm_atomic_load_u32(&g_pm.fs_endpoint) == IPC_ENDPOINT_NONE) {
            pm_atomic_store_u32(&g_pm.fs_endpoint, endpoint);
        }
        return;
    }
    if (strcmp(name, "block") == 0) {
        pm_atomic_store_u32(&g_pm.block_endpoint, endpoint);
        return;
    }
    if (strcmp(name, "fb") == 0) {
        pm_atomic_store_u32(&g_pm.fb_endpoint, endpoint);
        return;
    }
}

/* Binds `name` to `endpoint` in the flat service table.  Returns 0 on success
 * (whether the entry was created or an existing one re-pointed), -1 when the
 * name is already held by a DIFFERENT context or the table cannot grow.
 *
 * Re-registration by the owner is how a service moves its endpoint; a name is
 * never stolen, and there is no unregister — an entry outlives its owning
 * process, so a lookup can return an endpoint whose owner is gone (callers see
 * that as IPC_ERR_NOENT on first use).  Free slots are reused before the list is
 * grown.  `name` is borrowed and copied into the entry.
 *
 * A name that does not fit the entry is REFUSED rather than truncated: two names
 * sharing a truncated prefix would otherwise collide onto one entry, silently
 * rebinding an unrelated service.
 *
 * A call that changes the binding -- a new entry, a new endpoint, or a new
 * owner -- reports it to the name's subscribers (SVC_IPC_NAME_EVENT); one that
 * changes nothing does not. */
int pm_service_set(const char* name, uint32_t endpoint, uint32_t owner_context_id, uint32_t flags) {
    pm_service_entry_t* empty = 0;
    list_iter_t it;
    pm_service_entry_t* entry = (pm_service_entry_t*)list_first(&g_pm.services, &it);
    while (entry) {
        if (!entry->in_use) {
            if (!empty) {
                empty = entry;
            }
            entry = (pm_service_entry_t*)list_next(&it);
            continue;
        }
        if (strcmp(entry->name, name) != 0) {
            entry = (pm_service_entry_t*)list_next(&it);
            continue;
        }
        if (entry->owner_context_id != owner_context_id) {
            /* A name is owned, and refusing one held by a DIFFERENT context is
             * what stops a service being impersonated by something registering
             * its name. That protection only means anything while the owner is
             * ALIVE: held against a dead one it protects nothing and burns the
             * name for the rest of the boot, so the next process to serve that
             * role could never register and would never report ready.
             *
             * Reclaimed HERE rather than by a sweep, because this is the only
             * place the difference is observable -- a lookup of a dead service
             * already returns an endpoint that fails on first use, which is the
             * documented behaviour either way. One owner resolution on a
             * contended registration, against one per entry per dispatch. */
            if (pm_service_class_alive(0, entry->owner_context_id)) {
                return -1;
            }
            entry->flags = 0;
            /* A new owner is a new service under the old name: a token
             * /sys/services gave out for the dead one names nothing. */
            entry->serial = ++g_pm.next_service_serial;
        }
        int rebound = entry->owner_context_id != owner_context_id || entry->endpoint != endpoint;
        entry->owner_context_id = owner_context_id;
        entry->endpoint = endpoint;
        /* Flags ACCUMULATE across re-registrations rather than being replaced.
         * The packed-name path carries no flags and passes 0, so replacing would
         * let a service that declared WANTS_SHUTDOWN through the descriptor path
         * silently drop out of the shutdown sequence by re-registering its name.
         * Nothing retracts a flag today, so there is no case this loses. */
        entry->flags |= flags & WASMOS_SVC_FLAG_MASK;
        if (rebound) {
            pm_service_name_bound(entry->name, endpoint, owner_context_id);
        }
        return 0;
    }
    if (!empty) {
        empty = (pm_service_entry_t*)list_alloc(&g_pm.services);
        if (!empty) {
            return -1;
        }
    }
    if (str_copy_bytes(empty->name, sizeof(empty->name), (const uint8_t*)name, strlen(name)) != 0) {
        return -1;
    }
    empty->in_use = 1;
    empty->endpoint = endpoint;
    empty->flags = flags & WASMOS_SVC_FLAG_MASK;
    empty->owner_context_id = owner_context_id;
    empty->serial = ++g_pm.next_service_serial;
    pm_service_name_bound(empty->name, endpoint, owner_context_id);
    return 0;
}

/* Resolves a service name to its endpoint, or IPC_ENDPOINT_NONE if no live entry
 * matches.  A hit only means the binding exists, not that the provider is still
 * running: entries are never removed, so a stale endpoint is possible and the
 * caller learns of it from the first send failing IPC_ERR_NOENT. */
/* Reverse of pm_service_lookup: the registered name an endpoint serves, or NULL
 * for a private one (a reply endpoint, a select-set's members, anything never
 * published).  Walks the table WITHOUT a lock because its caller is the NMI
 * diagnostic path, which must not block on a machine that may be wedged holding
 * one; the entries are stable once registered, and a torn read costs a wrong
 * name in a diagnostic rather than anything else.
 *
 * The distinction it exists to make: a service blocked on its own published
 * endpoint is idle and waiting for work, while one blocked on a private
 * endpoint is mid-request, waiting for a reply that has not come. Those look
 * identical without the name. */
const char* pm_service_name_for_endpoint(uint32_t endpoint) {
    list_iter_t it;
    if (endpoint == IPC_ENDPOINT_NONE) {
        return 0;
    }
    pm_service_entry_t* entry = (pm_service_entry_t*)list_first(&g_pm.services, &it);
    while (entry) {
        if (entry->in_use && entry->endpoint == endpoint) {
            return entry->name;
        }
        entry = (pm_service_entry_t*)list_next(&it);
    }
    return 0;
}

uint32_t pm_service_lookup(const char* name) {
    list_iter_t it;
    pm_service_entry_t* entry = (pm_service_entry_t*)list_first(&g_pm.services, &it);
    while (entry) {
        if (entry->in_use && strcmp(entry->name, name) == 0) {
            return entry->endpoint;
        }
        entry = (pm_service_entry_t*)list_next(&it);
    }
    return IPC_ENDPOINT_NONE;
}

/* Packed-args service registration (SVC_IPC_REGISTER_REQ): arg0..arg3 carry the
 * name, and msg->source is BOTH the endpoint being registered and the reply
 * endpoint.  Returns 0 once the SVC_IPC_REGISTER_RESP is sent, else a packed
 * WASMOS_ERR_PROC_PM_* code the PM run loop carries in SVC_IPC_ERROR.arg1:
 * INVALID_NAME for an empty name, BAD_ENDPOINT for an unresolvable source,
 * SVC_NAME_TAKEN for a refused binding, REPLY_SEND when only the reply failed.
 *
 * Limited to 16-character names by the packing; longer ones need the descriptor
 * form.  Because the registered endpoint IS the reply endpoint, a registrant
 * that blocks for this reply on the endpoint it is about to serve risks the
 * confusion pm_handle_service_register_desc's dedicated reply endpoint avoids. */
int pm_handle_service_register(uint32_t pm_context_id, const ipc_message_t* msg) {
    char name[17];
    uint32_t owner_context_id = 0;
    uint32_t endpoint_owner = 0;
    int track_fs = 0;
    ipc_message_t resp;
    pm_unpack_name_args((uint32_t)msg->arg0,
                        (uint32_t)msg->arg1,
                        (uint32_t)msg->arg2,
                        (uint32_t)msg->arg3,
                        name,
                        sizeof(name));
    if (name[0] == '\0') {
        return WASMOS_ERR_PROC_PM_INVALID_NAME;
    }
    track_fs = (strcmp(name, "fs") == 0) || (strcmp(name, "fs.vfs") == 0);
    if (ipc_endpoint_owner(msg->source, &owner_context_id) != IPC_OK) {
        if (track_fs)
            klog_write("[pm] fs register owner lookup failed\n");
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (ipc_endpoint_owner(msg->source, &endpoint_owner) != IPC_OK ||
        endpoint_owner != owner_context_id) {
        if (track_fs)
            klog_write("[pm] fs register endpoint owner mismatch\n");
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    pm_service_class_ensure(pm_context_id);
    /* The packed-name registration carries no flags; a service that needs
     * one registers through the descriptor path. */
    if (pm_service_set(name, msg->source, owner_context_id, 0u) != 0) {
        if (track_fs)
            klog_write("[pm] fs register service set failed\n");
        return WASMOS_ERR_PROC_PM_SVC_NAME_TAKEN;
    }
    pm_update_well_known_service_endpoint(name, msg->source);
    resp.type = SVC_IPC_REGISTER_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = 0;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

/* Descriptor-based service registration (SVC_IPC_REGISTER_DESC_REQ).
 *
 * Unlike pm_handle_service_register(), the request carries a svc_register_desc_t
 * in the caller's xfer buffer (arg1 = byte length, arg2 = buffer_id), and the
 * reply goes to msg->source, which must belong to the same context as the
 * service endpoint being registered (desc->service_endpoint).  A registrant that
 * BLOCKS for the reply must send from a dedicated reply endpoint, not the live
 * service endpoint: blocking on the endpoint it is simultaneously serving, it can
 * consume the reply as request traffic, or serve a request in place of the
 * reply, and deadlock.  An asynchronous registrant whose dispatcher matches the
 * reply by request_id may send from its service endpoint (the Zig
 * `driver.ClassRegister`). */
/* Answer a REFUSED descriptor registration with `code`.
 *
 * Returns 0 once the refusal is sent, because the request IS then handled: the
 * dispatcher sends its own SVC_IPC_ERROR for any non-zero return
 * (process_manager.cpp), so returning a failure here would put a SECOND error on
 * the same request_id -- with a different argument layout, arriving after the
 * caller has already consumed the first, where it can be taken for the reply to
 * a later request that reuses the id.
 *
 * Returns -1 only when the reply could not be SENT, which leaves the
 * dispatcher's attempt as the fallback.
 *
 * A refusal is owed at all because the registrant is blocked in a request/reply:
 * no reply is not an error it can see, it is a wait that never ends. A driver
 * whose name or class was already held hung with nothing in the log, and the
 * service it was replacing stayed missing.
 *
 * SVC_IPC_ERROR rather than a RESP carrying a negative arg0: the guest helper
 * treats any non-RESP as failure, so this needs no change on the registrant's
 * side to unblock it. */
static int pm_service_register_refuse(uint32_t pm_context_id, const ipc_message_t* msg,
                                      wasmos_error_code_t code) {
    ipc_message_t resp;
    resp.type = SVC_IPC_ERROR;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = (int32_t)code;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

int pm_handle_service_register_desc(uint32_t pm_context_id, const ipc_message_t* msg) {
    char name[WASMOS_SVC_NAME_MAX];
    uint32_t reply_owner = 0;
    uint32_t service_owner = 0;
    uint32_t service_ep = IPC_ENDPOINT_NONE;
    uint32_t len = (uint32_t)msg->arg1;
    uint32_t buffer_size = 0;
    int track_fs = 0;
    ipc_message_t resp;
    svc_register_desc_t desc;
    uint32_t i;

    if (ipc_endpoint_owner(msg->source, &reply_owner) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (len < WASMOS_SVC_REGISTER_DESC_V1_BYTES) {
        return WASMOS_ERR_PROC_PM_INVALID_MODULE;
    }
    /* The descriptor is the first `len` bytes of the caller's transfer buffer
     * (arg2), copied out of it: a v1 descriptor leaves the v2 fields zero. */
    memset(&desc, 0, sizeof(desc));
    if (pm_client_buffer_size(reply_owner, (uint32_t)msg->arg2, &buffer_size) != WASMOS_ERR_NONE ||
        len > buffer_size ||
        pm_client_buffer_read(reply_owner,
                              (uint32_t)msg->arg2,
                              0u,
                              len < (uint32_t)sizeof(desc) ? len : (uint32_t)sizeof(desc),
                              &desc) != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    if (desc.version < 1u || desc.version > WASMOS_SVC_REGISTER_DESC_VERSION) {
        return WASMOS_ERR_PROC_PM_INVALID_MODULE;
    }
    for (i = 0; i + 1u < sizeof(name) && desc.name[i] != '\0'; ++i) {
        name[i] = desc.name[i];
    }
    name[i] = '\0';
    if (name[0] == '\0') {
        return WASMOS_ERR_PROC_PM_INVALID_NAME;
    }
    pm_service_class_ensure(pm_context_id);
    service_ep = desc.service_endpoint;
    track_fs = (strcmp(name, "fs") == 0) || (strcmp(name, "fs.vfs") == 0);
    /* The endpoint being registered must belong to the same context as the
     * reply endpoint — a caller may only register its own endpoints. */
    if (ipc_endpoint_owner(service_ep, &service_owner) != IPC_OK || service_owner != reply_owner) {
        if (track_fs)
            klog_write("[pm] fs register endpoint owner mismatch\n");
        return pm_service_register_refuse(pm_context_id, msg, WASMOS_ERR_PROC_PM_NOT_AUTHORIZED);
    }
    if (pm_service_set(name, service_ep, reply_owner, desc.flags) != 0) {
        if (track_fs)
            klog_write("[pm] fs register service set failed\n");
        return pm_service_register_refuse(pm_context_id, msg, WASMOS_ERR_PROC_PM_SVC_NAME_TAKEN);
    }
    pm_update_well_known_service_endpoint(name, service_ep);
    /* v2+ descriptors may additionally register the service under a virtual
     * class; only holders of CAP_SVC_CLASS_REGISTER may claim a class. */
    if (desc.version >= 2u && len >= sizeof(svc_register_desc_t) && desc.class_name[0] != '\0') {
        char class_name[WASMOS_SVC_CLASS_MAX];
        process_t* provider;
        uint32_t provider_pid;
        if (!capability_has(reply_owner, CAP_SVC_CLASS_REGISTER)) {
            return pm_service_register_refuse(
                pm_context_id, msg, WASMOS_ERR_PROC_PM_NOT_AUTHORIZED);
        }
        desc.class_name[sizeof(desc.class_name) - 1u] = '\0';
        str_copy(class_name, sizeof(class_name), desc.class_name);
        pm_service_class_ensure(pm_context_id);
        provider = process_find_by_context(reply_owner);
        provider_pid = provider ? provider->pid : 0;
        if (service_class_registry_add(
                class_name, desc.instance, service_ep, reply_owner, provider_pid) != 0) {
            return pm_service_register_refuse(
                pm_context_id, msg, WASMOS_ERR_PROC_PM_SVC_CLASS_TAKEN);
        }
    }
    resp.type = SVC_IPC_REGISTER_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = 0;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

/* Packed-args service lookup (SVC_IPC_LOOKUP_REQ): arg0..arg3 carry the name.
 * Returns 0 once the SVC_IPC_LOOKUP_RESP is sent, else INVALID_NAME for an
 * empty name or REPLY_SEND for a failed reply.
 *
 * A name that is not registered is a SUCCESSFUL lookup, not an error: the reply
 * carries (uint32_t)-1 in arg0 instead of an endpoint, so the caller can retry
 * later without treating it as a protocol failure.  No permission check — any
 * context may resolve any service name. */
int pm_handle_service_lookup(uint32_t pm_context_id, const ipc_message_t* msg) {
    char name[17];
    ipc_message_t resp;
    uint32_t endpoint = IPC_ENDPOINT_NONE;
    pm_unpack_name_args((uint32_t)msg->arg0,
                        (uint32_t)msg->arg1,
                        (uint32_t)msg->arg2,
                        (uint32_t)msg->arg3,
                        name,
                        sizeof(name));
    if (name[0] == '\0') {
        return WASMOS_ERR_PROC_PM_INVALID_NAME;
    }
    endpoint = pm_service_lookup(name);
    resp.type = SVC_IPC_LOOKUP_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = (endpoint == IPC_ENDPOINT_NONE) ? (uint32_t)-1 : endpoint;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

_Static_assert(sizeof(service_class_provider_t) == sizeof(svc_class_entry_t),
               "the registry's provider record is the wire svc_class_entry_t");

/* Entries a class lookup stages on the stack per write into the caller's
 * buffer. */
#define PM_LOOKUP_CLASS_CHUNK 32u

/* Enumerate providers of a virtual class. The caller's transfer buffer (arg0)
 * carries the class name NUL-terminated at offset 0 on input; PM overwrites it
 * with a svc_class_entry_t[] and replies with the total match count. arg1 caps
 * how many entries PM writes, and so does the buffer's own size: PM writes at
 * most min(arg1, size / sizeof(svc_class_entry_t), total) entries, so a reply
 * count above what the caller can hold means more providers exist than were
 * written. Failures are BAD_ENDPOINT, CALLER_FSBUF (the buffer cannot be read
 * or written by the caller) and REPLY_SEND. */
int pm_handle_service_lookup_class(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner = 0;
    uint32_t buffer_id = (uint32_t)msg->arg0;
    uint32_t max_entries = (uint32_t)msg->arg1;
    char class_name[WASMOS_SVC_CLASS_MAX];
    service_class_provider_t chunk[PM_LOOKUP_CLASS_CHUNK];
    uint32_t buffer_size = 0;
    uint32_t cap_entries;
    uint32_t count;
    uint32_t written;
    ipc_message_t resp;

    if (ipc_endpoint_owner(msg->source, &owner) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (pm_client_buffer_size(owner, buffer_id, &buffer_size) != WASMOS_ERR_NONE ||
        pm_client_buffer_read_string(owner, buffer_id, class_name, sizeof(class_name)) !=
            WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    cap_entries = buffer_size / (uint32_t)sizeof(svc_class_entry_t);
    if (max_entries > cap_entries) {
        max_entries = cap_entries;
    }
    count = service_class_registry_lookup_from(
        class_name,
        0u,
        chunk,
        max_entries < PM_LOOKUP_CLASS_CHUNK ? max_entries : PM_LOOKUP_CLASS_CHUNK);
    written = count < max_entries ? count : max_entries;
    for (uint32_t first = 0; first < written;) {
        uint32_t n =
            written - first < PM_LOOKUP_CLASS_CHUNK ? written - first : PM_LOOKUP_CLASS_CHUNK;
        if (first != 0u) {
            (void)service_class_registry_lookup_from(class_name, first, chunk, n);
        }
        if (pm_client_buffer_write(owner,
                                   buffer_id,
                                   first * (uint32_t)sizeof(svc_class_entry_t),
                                   n * (uint32_t)sizeof(svc_class_entry_t),
                                   chunk) != WASMOS_ERR_NONE) {
            return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
        }
        first += n;
    }
    resp.type = SVC_IPC_LOOKUP_CLASS_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = count;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

/* Resolves the context behind msg->source and checks that it also owns
 * notify_endpoint -- a caller may only point events at its own endpoints. Writes
 * the owner and returns 0, or BAD_ENDPOINT / NOT_AUTHORIZED. */
static int pm_service_notify_owner(const ipc_message_t* msg, uint32_t notify_endpoint,
                                   uint32_t* out_owner) {
    uint32_t owner = 0;
    uint32_t ne_owner = 0;
    if (ipc_endpoint_owner(msg->source, &owner) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (ipc_endpoint_owner(notify_endpoint, &ne_owner) != IPC_OK || ne_owner != owner) {
        return WASMOS_ERR_PROC_PM_NOT_AUTHORIZED;
    }
    *out_owner = owner;
    return 0;
}

/* Sends the zero-status RESP of type `type` for `msg`; REPLY_SEND on failure. */
static int pm_service_reply_ok(uint32_t pm_context_id, const ipc_message_t* msg, uint32_t type) {
    ipc_message_t resp;
    resp.type = type;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = 0;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

/* Subscribe to existence events for a class. arg0 is the caller's notify
 * endpoint (must belong to the caller); arg1 is a transfer buffer holding the
 * class name NUL-terminated at offset 0. Failures are BAD_ENDPOINT,
 * NOT_AUTHORIZED, CALLER_FSBUF, INVALID_NAME (a name the registry refuses),
 * and REPLY_SEND. */
int pm_handle_class_subscribe(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner = 0;
    uint32_t notify_endpoint = (uint32_t)msg->arg0;
    uint32_t buffer_id = (uint32_t)msg->arg1;
    char class_name[WASMOS_SVC_CLASS_MAX];
    int rc;

    rc = pm_service_notify_owner(msg, notify_endpoint, &owner);
    if (rc != 0) {
        return rc;
    }
    if (pm_client_buffer_read_string(owner, buffer_id, class_name, sizeof(class_name)) !=
        WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    pm_service_class_ensure(pm_context_id);
    if (service_class_registry_subscribe(class_name, notify_endpoint, owner) != 0) {
        return WASMOS_ERR_PROC_PM_INVALID_NAME;
    }
    return pm_service_reply_ok(pm_context_id, msg, SVC_IPC_SUBSCRIBE_CLASS_RESP);
}

/* Drop a class subscription (SVC_IPC_UNSUBSCRIBE_CLASS_REQ): the request has the
 * same shape as SVC_IPC_SUBSCRIBE_CLASS_REQ. Idempotent. Failures are those of
 * pm_handle_class_subscribe. */
int pm_handle_class_unsubscribe(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner = 0;
    uint32_t notify_endpoint = (uint32_t)msg->arg0;
    char class_name[WASMOS_SVC_CLASS_MAX];
    int rc;

    rc = pm_service_notify_owner(msg, notify_endpoint, &owner);
    if (rc != 0) {
        return rc;
    }
    if (pm_client_buffer_read_string(owner, (uint32_t)msg->arg1, class_name, sizeof(class_name)) !=
        WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    if (service_class_registry_unsubscribe(class_name, notify_endpoint) != 0) {
        return WASMOS_ERR_PROC_PM_INVALID_NAME;
    }
    return pm_service_reply_ok(pm_context_id, msg, SVC_IPC_UNSUBSCRIBE_CLASS_RESP);
}

/* Subscribe to the binding of a service name (SVC_IPC_SUBSCRIBE_NAME_REQ): arg0
 * is the caller's transfer buffer, arg1 the byte offset and arg2 the size of a
 * svc_name_subscribe_desc_t in it. The descriptor's notify_endpoint must belong
 * to the caller.
 *
 * Failures: BAD_ENDPOINT, NOT_AUTHORIZED, CALLER_FSBUF when the buffer cannot
 * be read or [offset, offset + size) leaves it, SVC_SUB_BAD_DESC for a short
 * descriptor, an unknown version or an empty name, SVC_SUB_NO_SPACE when the
 * subscription table cannot grow, REPLY_SEND. */
int pm_handle_name_subscribe(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner = 0;
    uint32_t buffer_id = (uint32_t)msg->arg0;
    uint32_t offset = (uint32_t)msg->arg1;
    uint32_t size = (uint32_t)msg->arg2;
    uint32_t buffer_size = 0;
    svc_name_subscribe_desc_t desc;
    char name[WASMOS_SVC_NAME_MAX];
    uint32_t i;
    int rc;

    if (ipc_endpoint_owner(msg->source, &owner) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (size < (uint32_t)sizeof(desc)) {
        return WASMOS_ERR_PROC_PM_SVC_SUB_BAD_DESC;
    }
    if (pm_client_buffer_size(owner, buffer_id, &buffer_size) != WASMOS_ERR_NONE ||
        offset > buffer_size || size > buffer_size - offset ||
        pm_client_buffer_read(owner, buffer_id, offset, (uint32_t)sizeof(desc), &desc) !=
            WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    if (desc.version != WASMOS_SVC_NAME_SUBSCRIBE_DESC_VERSION) {
        return WASMOS_ERR_PROC_PM_SVC_SUB_BAD_DESC;
    }
    for (i = 0; i + 1u < sizeof(name) && desc.name[i] != '\0'; ++i) {
        name[i] = desc.name[i];
    }
    name[i] = '\0';
    if (name[0] == '\0') {
        return WASMOS_ERR_PROC_PM_SVC_SUB_BAD_DESC;
    }
    rc = pm_service_notify_owner(msg, desc.notify_endpoint, &owner);
    if (rc != 0) {
        return rc;
    }
    pm_service_class_ensure(pm_context_id);
    if (service_name_watch_subscribe(name, desc.notify_endpoint, desc.cookie, owner) != 0) {
        return WASMOS_ERR_PROC_PM_SVC_SUB_NO_SPACE;
    }
    return pm_service_reply_ok(pm_context_id, msg, SVC_IPC_SUBSCRIBE_NAME_RESP);
}

/* Drop a name subscription (SVC_IPC_UNSUBSCRIBE_NAME_REQ): arg0 is the notify
 * endpoint, arg1 the cookie. Idempotent. Failures: BAD_ENDPOINT, NOT_AUTHORIZED,
 * REPLY_SEND. */
int pm_handle_name_unsubscribe(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner = 0;
    int rc = pm_service_notify_owner(msg, (uint32_t)msg->arg0, &owner);
    if (rc != 0) {
        return rc;
    }
    service_name_watch_unsubscribe((uint32_t)msg->arg0, (uint32_t)msg->arg1);
    return pm_service_reply_ok(pm_context_id, msg, SVC_IPC_UNSUBSCRIBE_NAME_RESP);
}

/* Retires a class registration the caller itself made
 * (SVC_IPC_UNREGISTER_CLASS_REQ): arg0 is the caller's transfer buffer holding
 * the class name NUL-terminated at offset 0, arg1 the instance.
 *
 * The owner is the context behind msg->source, never anything the request names,
 * which is what makes "only the owner may retire it" enforceable here rather
 * than merely asserted: a caller cannot claim to be somebody else by filling in
 * a field.
 *
 * Returns 0 once the SVC_IPC_UNREGISTER_CLASS_RESP is sent, else a packed code
 * the dispatcher carries in SVC_IPC_ERROR.arg1: BAD_ENDPOINT when the source has
 * no resolvable owner, CALLER_FSBUF when the class name could not be read out of
 * the caller's buffer, SVC_CLASS_NOT_OWNED when the registry refused, and
 * REPLY_SEND when only the reply failed. */
int pm_handle_class_unregister(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner = 0;
    uint32_t buffer_id = (uint32_t)msg->arg0;
    uint32_t instance = (uint32_t)msg->arg1;
    char class_name[WASMOS_SVC_CLASS_MAX];
    ipc_message_t resp;

    if (ipc_endpoint_owner(msg->source, &owner) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (pm_client_buffer_read_string(owner, buffer_id, class_name, sizeof(class_name)) !=
        WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    pm_service_class_ensure(pm_context_id);
    if (service_class_registry_remove(class_name, instance, owner) != 0) {
        return WASMOS_ERR_PROC_PM_SVC_CLASS_NOT_OWNED;
    }
    resp.type = SVC_IPC_UNREGISTER_CLASS_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = 0;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

/* 1 when the fixed-size character field `field` of `size` bytes holds a NUL,
 * so the registries' C-string reads of it stay inside it. */
static int pm_field_terminated(const char* field, uint32_t size) {
    return strnlen(field, size) < size;
}

/* Registers a subsystem broker (PROC_IPC_SUBSYSTEM_REGISTER_BROKER): arg1 is the
 * descriptor byte length, arg2 the caller's transfer-buffer id holding a
 * wasmos_subsystem_broker_register_desc_t.  Returns 0 once the PROC_IPC_RESP is
 * sent, or a packed WASMOS_ERR_PROC_PM_* code.
 *
 * Requires CAP_SUBSYSTEM_REGISTER, and the broker endpoint named in the
 * descriptor must belong to the same context as the request's source endpoint —
 * a caller may only nominate its own endpoint as a broker.  The length must
 * match sizeof exactly (no forward-compatible growth on this opcode), the
 * descriptor version must match exactly, and each of the three tags must be
 * NUL-terminated inside its field. */
int pm_handle_subsystem_register_broker(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    uint32_t endpoint_owner = 0;
    uint32_t len = (uint32_t)msg->arg1;
    wasmos_subsystem_broker_register_desc_t desc;
    ipc_message_t resp;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (!capability_has(owner_context, CAP_SUBSYSTEM_REGISTER)) {
        return WASMOS_ERR_PROC_PM_NOT_AUTHORIZED;
    }
    if (len != sizeof(desc) ||
        pm_client_buffer_read(owner_context, (uint32_t)msg->arg2, 0u, len, &desc) !=
            WASMOS_ERR_NONE ||
        desc.version != WASMOS_SUBSYSTEM_REGISTER_BROKER_DESC_VERSION ||
        desc.broker_endpoint == IPC_ENDPOINT_NONE ||
        !pm_field_terminated(desc.request_tag, (uint32_t)sizeof(desc.request_tag)) ||
        !pm_field_terminated(desc.runtime_tag, (uint32_t)sizeof(desc.runtime_tag)) ||
        !pm_field_terminated(desc.broker_name, (uint32_t)sizeof(desc.broker_name))) {
        return WASMOS_ERR_PROC_PM_BAD_BROKER;
    }
    if (ipc_endpoint_owner(desc.broker_endpoint, &endpoint_owner) != IPC_OK ||
        endpoint_owner != owner_context) {
        return WASMOS_ERR_PROC_PM_BAD_BROKER;
    }
    if (wasmos_subsystem_registry_register_broker(desc.request_tag,
                                                  desc.runtime_tag,
                                                  desc.broker_name,
                                                  desc.broker_endpoint,
                                                  owner_context,
                                                  desc.uses_wasm_payload,
                                                  desc.needs_runtime_lock,
                                                  desc.gates_ready_for_services) != 0) {
        return WASMOS_ERR_PROC_PM_SUBSYSTEM_REG;
    }
    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = 0;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

/* Registers an exec-format handler (PROC_IPC_EXEC_HANDLER_REGISTER): arg1 is the
 * total payload length, arg2 the caller's transfer-buffer id holding a
 * wasmos_exec_handler_register_desc_t immediately followed by node_count
 * wasmos_exec_match_node_t entries.  Returns 0 once the PROC_IPC_RESP is sent,
 * or a packed WASMOS_ERR_PROC_PM_* code.
 *
 * Requires CAP_SUBSYSTEM_REGISTER, and the caller must already own the BROKER
 * registered under desc->request_tag — a handler can only be attached to a
 * subsystem the same context registered.  node_count must be in
 * [1, WASMOS_EXEC_MATCH_MAX_NODES] and the length must equal the header plus
 * exactly that many nodes, so a truncated or over-long payload is refused rather
 * than partially read.  request_tag and handler_name must be NUL-terminated
 * inside their fields.  The header and the nodes are copied out of the caller's
 * buffer before anything reads them, so the registry validates and stores the
 * same nodes, whatever the caller writes to its buffer meanwhile. */
int pm_handle_exec_handler_register(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    uint32_t broker_owner = 0;
    uint32_t buffer_id = (uint32_t)msg->arg2;
    uint32_t len = (uint32_t)msg->arg1;
    uint32_t node_bytes = 0;
    wasmos_exec_handler_register_desc_t desc;
    wasmos_subsystem_registry_entry_t owner;
    wasmos_exec_match_node_t nodes[WASMOS_EXEC_MATCH_MAX_NODES];
    ipc_message_t resp;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (!capability_has(owner_context, CAP_SUBSYSTEM_REGISTER)) {
        return WASMOS_ERR_PROC_PM_NOT_AUTHORIZED;
    }
    if (len < sizeof(desc) || len > sizeof(desc) + sizeof(nodes) ||
        pm_client_buffer_read(owner_context, buffer_id, 0u, (uint32_t)sizeof(desc), &desc) !=
            WASMOS_ERR_NONE ||
        desc.version != WASMOS_EXEC_HANDLER_REGISTER_DESC_VERSION || desc.node_count == 0u ||
        desc.node_count > WASMOS_EXEC_MATCH_MAX_NODES ||
        !pm_field_terminated(desc.request_tag, (uint32_t)sizeof(desc.request_tag)) ||
        !pm_field_terminated(desc.handler_name, (uint32_t)sizeof(desc.handler_name))) {
        return WASMOS_ERR_PROC_PM_BAD_HANDLER;
    }
    node_bytes = desc.node_count * (uint32_t)sizeof(wasmos_exec_match_node_t);
    if (len != sizeof(desc) + node_bytes ||
        pm_client_buffer_read(
            owner_context, buffer_id, (uint32_t)sizeof(desc), node_bytes, nodes) !=
            WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_BAD_HANDLER;
    }
    if (wasmos_subsystem_registry_find(desc.request_tag, &owner) != 0 ||
        owner.kind != WASMOS_SUBSYSTEM_HANDLER_BROKER) {
        return WASMOS_ERR_PROC_PM_BAD_HANDLER;
    }
    if (ipc_endpoint_owner(owner.broker_endpoint, &broker_owner) != IPC_OK ||
        broker_owner != owner_context) {
        return WASMOS_ERR_PROC_PM_BAD_HANDLER;
    }
    if (wasmos_subsystem_registry_register_exec_handler(desc.handler_name,
                                                        desc.request_tag,
                                                        owner_context,
                                                        desc.priority,
                                                        desc.max_probe_bytes,
                                                        nodes,
                                                        desc.node_count,
                                                        desc.root_index) != 0) {
        return WASMOS_ERR_PROC_PM_HANDLER_REG;
    }
    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = 0;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return ipc_send_from(pm_context_id, msg->source, &resp) == IPC_OK
               ? 0
               : WASMOS_ERR_PROC_PM_REPLY_SEND;
}

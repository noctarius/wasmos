#ifndef WASMOS_SERVICE_CLASS_REGISTRY_H
#define WASMOS_SERVICE_CLASS_REGISTRY_H

/* service_class_registry - (class, instance) -> {endpoint, owner, pid} table
 * plus per-class subscribers, beside the PM name table
 * (docs/architecture/09-process-and-ipc.md). Environment coupling (IPC event
 * delivery, owner liveness) is injected via callbacks; the tables are dynamic
 * list_t. */

#include <stdint.h>

/* SVC_CLASS_EVENT_* -- the existence-event kinds this registry emits -- are wire
 * values a subscriber in any language decodes out of SVC_IPC_CLASS_EVENT arg0,
 * so they are generated from abi/constants.yaml rather than declared here. */
#include "../../../abi/generated/c/wasmos_constants.h"

#define SVC_CLASS_NAME_MAX 16u /* incl. NUL; keep == WASMOS_SVC_CLASS_MAX */

/* Layout matches the wire svc_class_entry_t. */
typedef struct {
    uint32_t instance;
    uint32_t endpoint;
    uint32_t pid;
} service_class_provider_t;

/* Called when a provider is added to / removed from a class with subscribers.
 * The PM pushes an SVC_IPC_CLASS_EVENT to notify_endpoint. */
typedef void (*service_class_event_fn)(void* user, uint32_t notify_endpoint, uint32_t event,
                                       const char* class_name, uint32_t instance, uint32_t endpoint,
                                       uint32_t pid);

/* Nonzero iff owner_ctx still has a live process. */
typedef int (*service_class_alive_fn)(void* user, uint32_t owner_ctx);

/* Clear all providers, subscribers, and the event sink. No events are fired for
 * the entries it drops. */
void service_class_registry_reset(void);

/* Install the callback used to deliver ADD/REMOVE events, replacing any
 * previous one; `fn` may be NULL to stop delivering them (registrations still
 * proceed). `user` is passed through unchanged and is borrowed -- it must
 * outlive the sink. The sink is invoked synchronously from add / reap_dead, so
 * it must not block or re-enter the registry. */
void service_class_registry_set_event_sink(service_class_event_fn fn, void* user);

/* Register a provider under (class_name, instance). Re-registration by the same
 * owner updates endpoint/pid without an event; a new (class, instance) fires
 * SVC_CLASS_EVENT_ADD. Returns 0, or negative on bad arguments, allocation
 * failure, or a (class, instance) held by another owner. */
int service_class_registry_add(const char* class_name, uint32_t instance, uint32_t endpoint,
                               uint32_t owner_ctx, uint32_t pid);

/* Retire a provider the caller itself registered, firing SVC_CLASS_EVENT_REMOVE
 * to the class's subscribers exactly as reap_dead does for one whose owner died.
 *
 * `owner_ctx` must be the context that registered it. A provider is retired by
 * its owner or by its death, and by nothing else: a registration is a claim on
 * (class, instance), and letting another context drop it would let anything
 * unpublish a device it does not own.
 *
 * Returns 0, or negative for bad arguments, a (class, instance) nobody holds, or
 * one held by a different owner -- which are distinguishable to the caller only
 * as "it is not yours to retire", because they are the same answer from outside.
 */
int service_class_registry_remove(const char* class_name, uint32_t instance, uint32_t owner_ctx);

/* Write matching providers to out[0..max) in ascending instance order; returns
 * the total match count (may exceed max). */
uint32_t service_class_registry_lookup(const char* class_name, service_class_provider_t* out,
                                       uint32_t max);

/* As service_class_registry_lookup, from ascending position `first`: writes
 * the providers at positions [first, first + max) to out[0..max) and returns
 * the total match count. A caller filling an area in pieces passes each
 * piece's first position. */
uint32_t service_class_registry_lookup_from(const char* class_name, uint32_t first,
                                            service_class_provider_t* out, uint32_t max);

/* The provider of class_name at position `index` in ascending instance order,
 * into *out. Returns 0, or -1 when the class has fewer than index + 1
 * providers or an argument is NULL or empty. Cost is O(index * providers). */
int service_class_registry_provider_at(const char* class_name, uint32_t index,
                                       service_class_provider_t* out);

/* The `index`-th class name with at least one provider, in ascending byte
 * order, written NUL-terminated into out[SVC_CLASS_NAME_MAX]. Returns 0, or -1
 * when fewer than index + 1 classes have providers or `out` is NULL. The index
 * names a position in the current set: a class gaining or losing its last
 * provider between two calls shifts the ones after it. Cost is O(index *
 * providers). */
int service_class_registry_class_at(uint32_t index, char* out);

/* 1 when `pid` holds at least one provider of class_name, 0 otherwise -- a
 * predicate, not a status. Unlike lookup it needs no room for the providers, so
 * a caller asking about a known process misses none of them. */
int service_class_registry_provided_by(const char* class_name, uint32_t pid);

/* Subscribe notify_endpoint to class_name events. Idempotent per
 * (class_name, notify_endpoint). Returns 0 or negative on error. */
int service_class_registry_subscribe(const char* class_name, uint32_t notify_endpoint,
                                     uint32_t owner_ctx);

/* Drop the subscription of notify_endpoint to class_name. Idempotent: one that
 * does not exist is not an error. The caller must have verified that the
 * requester owns notify_endpoint -- a subscription belongs to whoever owns its
 * endpoint, so no owner is compared here. Returns 0, or negative for a NULL,
 * empty or over-long class name. */
int service_class_registry_unsubscribe(const char* class_name, uint32_t notify_endpoint);

/* Purge providers and subscribers whose owner is not alive per `alive`, firing
 * SVC_CLASS_EVENT_REMOVE to surviving subscribers for each purged provider.
 * Dead subscribers are dropped before any REMOVE is emitted. */
void service_class_registry_reap_dead(service_class_alive_fn alive, void* user);

#endif /* WASMOS_SERVICE_CLASS_REGISTRY_H */
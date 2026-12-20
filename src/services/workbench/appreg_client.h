#ifndef WORKBENCH_APPREG_CLIENT_H
#define WORKBENCH_APPREG_CLIENT_H

/* appreg_client.h - the app registry's listing as an app catalog, kept up to
 * date (docs/architecture/23-cli-and-user-space.md, "App Registry").
 *
 * The client follows the name "appreg" (a svc watch on the loop it is given).
 * Each time the name is bound to a new endpoint it lends that endpoint a
 * transfer buffer it owns, READ|WRITE, asks to be told of changes
 * (APPREG_IPC_WATCH_REQ), and lists (APPREG_IPC_LIST_REQ, from cursor 0 until
 * the registry says the list is complete, again from the start when the
 * generation changes between two parts). Each APPREG_IPC_CHANGED lists again;
 * one that arrives while a listing is read lists again once it is done. A
 * listing that cannot be read yet (NOT_READY) or fails waits for the next
 * CHANGED.
 *
 * Every request is an intent on the loop; nothing blocks. The loop's handler
 * for APPREG_IPC_CHANGED is the client's, and its svc watch set is the one
 * passed in, so the loop carries at most one client. */

#include <stdint.h>

#include "app_catalog.h"
#include "wasmos/libsys.h"

/* A listing was read whole: `catalog` holds its entries in the registry's
 * order (app_catalog_add_record), and the callee takes it over and must
 * app_catalog_clear it. `generation` is the registry's. */
typedef void (*appreg_client_listing_fn)(void* user, app_catalog_t* catalog, uint32_t generation);

/* Start following the registry: `set` is the loop's svc watch set (already
 * initialised on `loop`), `reply_endpoint` the loop's endpoint. Returns
 * WASMOS_ERR_NONE, WASMOS_AGAIN when the client is already started, WASMOS_NOMEM
 * when the CHANGED handler cannot be registered, or the watch's code. */
int32_t appreg_client_start(wasmos_sys_event_loop_t* loop, wasmos_sys_svc_watch_set_t* set,
                            int32_t reply_endpoint, appreg_client_listing_fn on_listing,
                            void* user);

/* Ask the registry for the first app that opens the file `name`
 * (APPREG_IPC_OPENERS_REQ: an editor before a viewer), in a buffer of its own
 * this client owns and lends READ|WRITE. `done` gets WASMOS_ERR_NONE and the
 * app's package path -- valid only during the call -- or a code and NULL, among
 * them WASMOS_ERR_APPREG_NOT_INSTALLED when nothing opens it. Returns
 * WASMOS_ERR_NONE when `done` will be called, WASMOS_AGAIN while a question is
 * in flight, WASMOS_PEER_GONE without a registry, WASMOS_INVAL for a name past
 * SPAWN_WATCH_PATH_MAX, or WASMOS_NOMEM. */
typedef void (*appreg_client_opener_fn)(void* user, int32_t status, const char* app_path);
int32_t appreg_client_first_opener(const char* name, appreg_client_opener_fn done, void* user);

/* Ask the registry about the package file at `path` (absolute;
 * APPREG_IPC_DESCRIBE_REQ, verified afresh), in a buffer of its own this client
 * owns and lends READ|WRITE. `done` gets `path`, then WASMOS_ERR_NONE with the
 * trust level (APP_TRUST_*), the WASMOS_APPREG_ENTRY_* flags and the name the
 * registry gives the package; or the registry's error code (WASMOS_INVAL for
 * an answer that does not parse) and NULL; or WASMOS_PEER_GONE when the
 * registry ended before answering. Strings are valid only during the call.
 * Returns WASMOS_ERR_NONE when `done` will be called, WASMOS_AGAIN while a
 * describe is in flight, WASMOS_PEER_GONE without a registry, WASMOS_INVAL for
 * a path past SPAWN_WATCH_PATH_MAX, or WASMOS_NOMEM. */
typedef void (*appreg_client_described_fn)(void* user, const char* path, int32_t status,
                                           uint8_t trust, uint8_t flags, const char* name);
int32_t appreg_client_describe(const char* path, appreg_client_described_fn done, void* user);

/* A WASMOS_IPC_HANGUP for `endpoint` arrived on the loop (the client awaits
 * the registry's end): when it is the registry, everything held for it is
 * dropped -- the intents in flight, the lent buffers, an opener question
 * and a describe (answered WASMOS_PEER_GONE) -- and its next binding is followed even on the
 * same endpoint id. Returns 1 when it was the registry, else 0. */
int appreg_client_hangup(int32_t endpoint);

/* Called at least every few hundred milliseconds with wasmos_sched_ticks():
 * following the registry, or a listing, that failed is tried again two
 * seconds later. */
void appreg_client_tick(int32_t now);

/* The registry's endpoint while one is bound, else -1. */
int32_t appreg_client_endpoint(void);

/* How many registries have been bound so far: a new one, even on the same
 * endpoint id and at the same generation, is another instance. */
uint32_t appreg_client_instance(void);

#endif /* WORKBENCH_APPREG_CLIENT_H */

/* appreg - the app registry: the installed applications and how far each is
 * trusted (docs/architecture/23-cli-and-user-space.md, "App Registry").
 *
 * A pass lists the search path -- APP_PATH, else APPREG_DEFAULT_PATH, then
 * APPREG_USER_APPS -- and reads every package's app manifest into a catalog
 * (the workbench's app_scan/app_catalog, src/services/workbench): one entry
 * per launcher, with its icon, and one document record per extension a
 * package opens. It then asks the process manager how far it trusts each
 * package (PROC_IPC_APP_VERIFY, the check every start of it makes), one
 * package at a time, and applies the naming rule (appreg_names.h): a package
 * no trusted key verified never shows under a verified app's name or with a
 * verified app's icon. The finished catalog, sorted, replaces the listing;
 * when it differs from the one before, the generation advances and every
 * watcher is told (APPREG_IPC_WATCH_REQ, APPREG_IPC_CHANGED).
 *
 * The passes before the first APPREG_IPC_REFRESH_REQ take the packages the
 * build installed from its app catalog, /wasmos/system/apps.catalog
 * (appreg_catalog.h): the service reads it once, at start, through the
 * process manager (PROC_IPC_SIGNED_FILE_READ), which hands over its payload
 * only after verifying its signature, and uses it only when the system key
 * signed it and it parses. A package of a directory the catalog covers that
 * the catalog describes is listed from the catalog's prefix with the
 * catalog's trust and key, neither opened nor verified -- except one the
 * catalog calls INVALID, which is verified as before, so an allowlist entry
 * or a key added since the build shows as it does on a full pass. Every other
 * package (one added since the build, those of /user/apps) is read and
 * verified as without a catalog; one the catalog describes that is not on
 * disk is not listed. A catalog that is missing, unverified, signed by
 * another key or malformed is reported in one line, and the passes read every
 * package. The first REFRESH drops the catalog: from then on every pass reads
 * and verifies every package, which is how a package replaced since the build
 * shows its own trust.
 *
 * The volumes of the search path that rules mount (g_mounts) are each waited
 * for through FSMGR_IPC_MOUNT_WAIT_REQ: /user and, in a configuration that
 * builds the examples volume, /examples. The first pass waits for /user alone,
 * at most APPREG_MOUNT_GRACE_TICKS; /examples is optional hardware (a machine
 * without examples.img never mounts it) and holds no pass back. When either is
 * mounted after a pass has begun without it, one more pass runs. A pass also runs on each
 * APPREG_IPC_REFRESH_REQ; a refresh that arrives during a pass is answered by
 * the next one, which starts when the current one ends.
 *
 * APPREG_IPC_DESCRIBE_REQ tells of one package file at any path
 * (appreg_describe.h): read and verified afresh, then held to the naming rule
 * against the listing. Describes run one at a time, in the order they arrived,
 * beside any pass, and wait for the first listing.
 *
 * APPREG_IPC_INSTALL_REQ and APPREG_IPC_REMOVE_REQ change the install
 * directory, WASMOS_APPREG_INSTALL_DIR (appreg_install.h); each needs
 * apps.install, which is checked on the sender when the request arrives. They
 * run one at a time, in the order they arrived, beside any pass; one that
 * succeeds is answered like a refresh, by the first pass that begins after it,
 * so the answer's generation is that of a listing which holds the change. A verify the process
 * manager leaves unanswered for APPREG_STALL_TICKS leaves its package unchecked, and the pass goes
 * on. Until a pass has succeeded, one that failed is run again after APPREG_RETRY_TICKS.
 * TODO(#630): a trust change (`trust allow`, a key added or removed) starts
 * no pass; the listing shows it only after a REFRESH. The trust in a listing
 * is advisory: the kernel verifies again on every start, so a listing that
 * went stale never lets anything start.
 *
 * Every exchange is an intent on the one event loop of the service endpoint,
 * never a blocking call. The loop parks without a deadline when no pass is
 * running or due, and with APPREG_POLL_MS while one is, to drive the timers. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_catalog.h"
#include "app_scan.h"
#include "appreg_catalog.h"
#include "appreg_describe.h"
#include "appreg_install.h"
#include "appreg_names.h"
#include "appreg_waiters.h"
#include "pkg_probe.h"
#include "wasmos/api.h"
#include "wasmos/app_verify.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/signed_file.h"
#include "wasmos/startup.h"

#ifndef WASMOS_EXAMPLES_VOLUME
#error "WASMOS_EXAMPLES_VOLUME is a -D of the appreg build (src/services/appreg/BUILD.py)"
#endif

/* The search path when APP_PATH is not set: /examples/apps only in a
 * configuration that builds the examples volume (docs/architecture/
 * 42-system-volumes-and-search-paths.md). scripts/system/BUILD.py
 * app_catalog_dirs names the same directories.
 * TODO(#1260): APP_PATH from the default environment replaces this constant. */
#if WASMOS_EXAMPLES_VOLUME
#define APPREG_DEFAULT_PATH "/wasmos/apps:/examples/apps:/wasmos/system/utils"
#else
#define APPREG_DEFAULT_PATH "/wasmos/apps:/wasmos/system/utils"
#endif
#define APPREG_USER_APPS "/user/apps"
/* How long a parked loop waits while a pass runs, to drive the scan's timers. */
#define APPREG_POLL_MS 50
/* A filesystem request unanswered this many scheduler ticks ends the pass; a
 * verify unanswered as long leaves its package unchecked. */
#define APPREG_STALL_TICKS 3000
/* Before the first listing exists, a pass that failed is run again after this
 * many scheduler ticks. */
#define APPREG_RETRY_TICKS 1000
/* A watcher whose queue stays full this long is dropped. */
#define APPREG_WATCH_DROP_TICKS (30 * WASMOS_SCHED_TICK_HZ)
/* The first pass waits this long for the volumes of g_mounts. */
#define APPREG_MOUNT_GRACE_TICKS (5 * WASMOS_SCHED_TICK_HZ)
/* The build's app catalog, and the data area its first read asks for; a
 * payload larger than that is asked for again with its own size, up to
 * APPREG_CATALOG_MAX_BYTES. */
#define APPREG_CATALOG_PATH "/wasmos/system/apps.catalog"
#define APPREG_CATALOG_FIRST_BYTES (64u * 1024u)
#define APPREG_CATALOG_MAX_BYTES (2u * 1024u * 1024u)

static wasmos_sys_event_loop_t g_loop;
static int32_t g_endpoint = -1;
static int32_t g_proc_endpoint = -1;
static int32_t g_register_buffer = -1;

/* The listing LIST answers from: sorted, renamed, with each entry's trust. */
static app_catalog_t g_listing;
static uint32_t g_generation; /* 0 until the first pass has ended */

/* The pass in flight. */
static app_scan_t* g_scan;
static int g_pass_running;
static app_catalog_t g_pass; /* what the pass's scan found */
static uint32_t g_verify_at; /* the entry being verified */
/* The pass's progress, told to the requests waiting for a pass. */
static appreg_progress_t g_progress;
static wasmos_app_verify_t g_verify;
static int32_t g_verify_request; /* the verify in flight, 0 for none */
static int32_t g_verify_sent_at; /* the tick it was sent at */
/* The packages of the pass, each once, in the order they are verified. */
static char** g_packages;
static uint32_t g_package_count;
/* Run one more pass when this one ends: a volume of g_mounts was mounted
 * during it. */
static int g_pass_again;
/* Before the first pass: the tick it starts at if a volume of g_mounts that
 * holds it is not mounted by then; 0 once it has started. */
static int32_t g_first_pass_at;
/* A volume of the search path that a device-manager rule mounts, and so may
 * land after this service starts: its mount runs one more pass. */
typedef struct {
    const char* path;
    int holds_first_pass; /* the first pass waits for it */
    int32_t buffer;       /* the wait's descriptor while fs-manager holds it, -1 otherwise */
    int answered;         /* fs-manager answered the wait, or it could not be made */
} appreg_mount_t;
static appreg_mount_t g_mounts[] = {
    {"/user", 1, -1, 0},
#if WASMOS_EXAMPLES_VOLUME
    {"/examples", 0, -1, 0},
#endif
};
#define APPREG_MOUNT_COUNT ((uint32_t)(sizeof(g_mounts) / sizeof(g_mounts[0])))
/* The waits of g_mounts that hold the first pass and are not answered yet; the
 * first pass starts at 0. */
static uint32_t g_mounts_waiting;
/* Where fs-manager answers the mount waits: an endpoint of g_loop's of its
 * own, because g_endpoint takes every client's requests and fs-manager
 * answers a process other than the process manager with one send, lost when
 * the endpoint is full (doc 33, "Deadlock freedom on the channel path"). It
 * is not private -- any process may send to it (doc 09) -- so what reaches
 * it is that answer plus whatever other processes send there. With the
 * answer lost the first pass starts at APPREG_MOUNT_GRACE_TICKS, and a volume
 * mounted after that pass began is listed by the next APPREG_IPC_REFRESH_REQ
 * rather than by a pass of its own. */
static int32_t g_mount_endpoint = -1;

/* The build's app catalog. Read once, at start; a pass that starts while the
 * read is in flight waits for it (g_pass_waits_catalog). */
typedef enum {
    CATALOG_NONE = 0, /* not used: missing, refused, or dropped by a refresh */
    CATALOG_READING,
    CATALOG_READY,
} appreg_catalog_state_t;
static appreg_catalog_state_t g_catalog_state;
static appreg_catalog_t g_catalog;
static wasmos_signed_file_t g_catalog_read = {.bid = -1};
static int32_t g_catalog_request; /* the read in flight, 0 for none */
static int32_t g_catalog_sent_at;
static int g_pass_waits_catalog;
static int g_pass_uses_catalog; /* the pass in flight lists from g_catalog */
static int g_refreshed;         /* a REFRESH has come: the catalog is not used again */

/* Endpoints told about each new generation. `pending` is set while the
 * newest generation has not reached the endpoint; it is offered again on
 * each turn of the loop, for APPREG_WATCH_DROP_TICKS at most. Grows by
 * doubling. */
typedef struct {
    int32_t endpoint;
    int pending;
    int32_t pending_since; /* the tick the first offer of it was refused at; 0 before */
} appreg_watcher_t;
static appreg_watcher_t* g_watchers;
static uint32_t g_watcher_count, g_watcher_cap;
/* The tick a failed first pass is run again at, 0 for none. */
static int32_t g_retry_at;

/* Requests a pass answers -- REFRESH, and INSTALL and REMOVE once done:
 * those the running pass answers, and those that came during it, which the
 * next pass answers. */
static appreg_waiters_t g_this_pass, g_next_pass;

/* INSTALL and REMOVE requests not yet started, oldest first, and the job that
 * runs them. Grows by doubling. */
typedef struct {
    int32_t source;
    int32_t request_id;
    int32_t type; /* APPREG_IPC_INSTALL_REQ or APPREG_IPC_REMOVE_REQ */
    char* path;   /* the descriptor's path, copied when the request arrived */
} appreg_change_t;
static appreg_change_t* g_changes;
static uint32_t g_change_count, g_change_cap;
static appreg_job_t* g_job;
static appreg_change_t g_change; /* the change g_job runs */

/* DESCRIBE requests not yet answered, oldest first; the first is the one
 * g_describe runs once a listing exists. The request's buffer stays the
 * client's: the answer is written into it when the job ends, and a buffer it
 * no longer lends makes the answer BAD_REQUEST. Grows by doubling. */
typedef struct {
    int32_t source;
    int32_t request_id;
    int32_t buffer, offset; /* the request's region */
    wasmos_appreg_request_t d;
    char* path;
} appreg_describe_req_t;
static appreg_describe_req_t* g_describes;
static uint32_t g_describe_count, g_describe_cap;
static appreg_describe_t* g_describe;

static void pass_start(void);

/* Park with APPREG_POLL_MS while a timer has to be driven -- a pass, a change,
 * a retry -- and without a deadline otherwise. */
static int watchers_pending(void);

static void poll_update(void) {
    g_loop.poll_timeout_ms = (g_pass_running || g_catalog_state == CATALOG_READING ||
                              appreg_job_busy(g_job) || appreg_describe_busy(g_describe) ||
                              g_retry_at != 0 || g_first_pass_at != 0 || watchers_pending())
                                 ? APPREG_POLL_MS
                                 : 0;
}

static void reply(int32_t destination, int32_t request_id, int32_t type, int32_t a1, int32_t a2,
                  int32_t a3) {
    (void)wasmos_ipc_send(destination,
                          g_endpoint,
                          type,
                          request_id,
                          type == APPREG_IPC_ERROR ? a1 : 0,
                          type == APPREG_IPC_ERROR ? 0 : a1,
                          a2,
                          a3);
}

/* ---- comparing listings -------------------------------------------------------- */

static int entry_same(const app_entry_t* a, const app_entry_t* b) {
    return strcmp(a->name, b->name) == 0 && strcmp(a->category, b->category) == 0 &&
           strcmp(a->path, b->path) == 0 && a->args_len == b->args_len &&
           (a->args_len == 0 || memcmp(a->args, b->args, a->args_len) == 0) &&
           a->cap_mask == b->cap_mask && a->trust == b->trust && a->trust_flags == b->trust_flags &&
           memcmp(a->key_id, b->key_id, 16) == 0 && a->icon_format == b->icon_format &&
           a->icon_size == b->icon_size &&
           (a->icon_size == 0 || memcmp(a->icon, b->icon, a->icon_size) == 0);
}

static int doc_same(const app_doc_t* a, const app_doc_t* b) {
    return strcmp(a->extension, b->extension) == 0 && strcmp(a->app, b->app) == 0 &&
           strcmp(a->path, b->path) == 0 && a->role == b->role && a->trust == b->trust &&
           a->trust_flags == b->trust_flags;
}

static int listing_same(const app_catalog_t* a, const app_catalog_t* b) {
    if (a->count != b->count || a->doc_count != b->doc_count)
        return 0;
    for (uint32_t i = 0; i < a->count; ++i)
        if (!entry_same(&a->items[i], &b->items[i]))
            return 0;
    for (uint32_t i = 0; i < a->doc_count; ++i)
        if (!doc_same(&a->docs[i], &b->docs[i]))
            return 0;
    return 1;
}

/* ---- watchers ------------------------------------------------------------------ */

static int watchers_pending(void) {
    for (uint32_t i = 0; i < g_watcher_count; ++i)
        if (g_watchers[i].pending)
            return 1;
    return 0;
}

/* Offer the current generation to every watcher it has not reached. One whose
 * queue is full keeps it pending, until it has been full for
 * APPREG_WATCH_DROP_TICKS; one whose endpoint is gone is dropped. */
static void watchers_notify(void) {
    const int32_t now = wasmos_sched_ticks();
    uint32_t kept = 0;
    for (uint32_t i = 0; i < g_watcher_count; ++i) {
        appreg_watcher_t w = g_watchers[i];
        if (w.pending) {
            const int32_t rc = wasmos_ipc_send(
                w.endpoint, g_endpoint, APPREG_IPC_CHANGED, 0, 0, (int32_t)g_generation, 0, 0);
            if (rc == WASMOS_IPC_ERR_FULL) {
                if (w.pending_since == 0)
                    w.pending_since = now != 0 ? now : 1;
                else if (now - w.pending_since >= APPREG_WATCH_DROP_TICKS)
                    continue; /* never drains: dropped */
            } else if (rc != 0) {
                continue; /* gone: dropped */
            } else {
                w.pending = 0;
                w.pending_since = 0;
            }
        }
        g_watchers[kept++] = w;
    }
    g_watcher_count = kept;
}

static void watchers_changed(void) {
    for (uint32_t i = 0; i < g_watcher_count; ++i)
        g_watchers[i].pending = 1;
    watchers_notify();
}

/* ---- a pass -------------------------------------------------------------------- */

/* Answer every waiter of a pass that ended with `status`. A change was made
 * before the pass began, so it is answered RESP whatever the pass ended with;
 * after a failed pass its generation is that of the last listing, which may not
 * hold the change yet. A refresh is answered with the pass's failure. */
static void waiters_answer(appreg_waiters_t* w, int32_t status) {
    for (uint32_t i = 0; i < w->count; ++i) {
        if (status == WASMOS_ERR_NONE || w->items[i].is_change)
            reply(w->items[i].source,
                  w->items[i].request_id,
                  APPREG_IPC_RESP,
                  (int32_t)g_generation,
                  w->items[i].a2,
                  0);
        else
            reply(w->items[i].source, w->items[i].request_id, APPREG_IPC_ERROR, status, 0, 0);
    }
    w->count = 0;
}

static uint32_t record_bytes(const app_entry_t* e);
static void describe_next(void);

/* End the pass with `status`: on success the pass's catalog becomes the
 * listing. Starts the next pass when a refresh is waiting for one. */
static void pass_end(int32_t status) {
    g_pass_running = 0;
    if (status == WASMOS_ERR_NONE) {
        appreg_naming_rule(&g_pass);
        app_catalog_sort(&g_pass);
        const int changed = g_generation == 0 || !listing_same(&g_pass, &g_listing);
        app_catalog_clear(&g_listing);
        g_listing = g_pass;
        memset(&g_pass, 0, sizeof(g_pass));
        if (changed) {
            g_generation++;
            if (g_generation == 0)
                g_generation = 1; /* 0 means "no listing yet" */
            watchers_changed();
        }
        printf("[appreg] applications: %u (generation %u)\n",
               (unsigned)g_listing.count,
               (unsigned)g_generation);
        for (uint32_t i = 0; i < g_listing.count; ++i)
            if (record_bytes(&g_listing.items[i]) == 0)
                printf("[appreg] %s not listed: its strings do not fit a record\n",
                       g_listing.items[i].path);
    } else {
        app_catalog_clear(&g_pass);
        printf("[appreg] pass failed: %d\n", (int)status);
        if (g_generation == 0) {
            /* LIST has nothing to answer until a pass succeeds: try again. */
            const int32_t at = wasmos_sched_ticks() + APPREG_RETRY_TICKS;
            g_retry_at = at != 0 ? at : 1;
        }
    }
    poll_update();
    describe_next(); /* the first listing lets waiting describes run */
    waiters_answer(&g_this_pass, status);
    if (g_next_pass.count > 0 || g_pass_again) {
        const appreg_waiters_t answered = g_this_pass;
        g_this_pass = g_next_pass;
        g_next_pass = answered;
        g_retry_at = 0;
        g_pass_again = 0;
        pass_start();
    }
}

static void verify_next(void);

/* Record the answer about package g_verify_at in each of its entries and
 * document records. */
static void verify_record(int32_t status, const wasmos_app_verify_desc_t* d) {
    const char* path = g_packages[g_verify_at];
    const uint8_t trust = status == WASMOS_ERR_NONE ? (uint8_t)d->trust : APP_TRUST_INVALID;
    const uint8_t flags = status == WASMOS_ERR_NONE ? 0 : WASMOS_APPREG_ENTRY_UNCHECKED;
    for (uint32_t i = 0; i < g_pass.count; ++i) {
        app_entry_t* x = &g_pass.items[i];
        if (strcmp(x->path, path) != 0)
            continue;
        x->trust = trust;
        x->trust_flags |= flags;
        if (status == WASMOS_ERR_NONE && d->trust != APP_TRUST_UNSIGNED)
            memcpy(x->key_id, d->key_id, sizeof(x->key_id));
    }
    for (uint32_t i = 0; i < g_pass.doc_count; ++i) {
        app_doc_t* x = &g_pass.docs[i];
        if (strcmp(x->path, path) == 0) {
            x->trust = trust;
            x->trust_flags |= flags;
        }
    }
    if (status != WASMOS_ERR_NONE)
        printf("[appreg] %s not verified: %d\n", path, (int)status);
}

static void on_verified(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_verify_request = 0;
    wasmos_app_verify_desc_t d;
    const int32_t status = wasmos_app_verify_result(&g_verify, msg, &d);
    wasmos_app_verify_release(&g_verify);
    verify_record(status, &d);
    g_verify_at++;
    appreg_progress_verified(&g_progress);
    verify_next();
}

static void packages_clear(void) {
    free(g_packages); /* the paths are the pass catalog's */
    g_packages = NULL;
    g_package_count = 0;
}

/* Add `path` to g_packages unless it is there. */
static int32_t package_add(const char* path, uint32_t* cap) {
    for (uint32_t i = 0; i < g_package_count; ++i)
        if (strcmp(g_packages[i], path) == 0)
            return WASMOS_ERR_NONE;
    if (g_package_count == *cap) {
        const uint32_t n = *cap ? *cap * 2u : 16u;
        char** items = (char**)realloc(g_packages, (size_t)n * sizeof(*items));
        if (!items)
            return WASMOS_NOMEM;
        g_packages = items;
        *cap = n;
    }
    g_packages[g_package_count++] = (char*)path;
    return WASMOS_ERR_NONE;
}

/* The catalog's entry for the package at `path` when the pass in flight
 * listed it from the catalog, NULL when the pass read it. The scan's lookup
 * (catalog_lookup) answers the same, so the two agree. */
static const appreg_catalog_entry_t* pass_catalog_entry(const char* path) {
    return g_pass_uses_catalog ? appreg_catalog_find(&g_catalog, path) : NULL;
}

/* Give every entry and document record of the pass the catalog lists its
 * trust from the catalog, as verify_record does from an answer. */
static void catalog_record(void) {
    for (uint32_t i = 0; i < g_pass.count; ++i) {
        app_entry_t* x = &g_pass.items[i];
        const appreg_catalog_entry_t* e = pass_catalog_entry(x->path);
        if (!e)
            continue;
        x->trust = (uint8_t)e->trust;
        if (e->trust != APP_TRUST_UNSIGNED)
            memcpy(x->key_id, e->key_id, sizeof(x->key_id));
    }
    for (uint32_t i = 0; i < g_pass.doc_count; ++i) {
        app_doc_t* x = &g_pass.docs[i];
        const appreg_catalog_entry_t* e = pass_catalog_entry(x->path);
        if (e)
            x->trust = (uint8_t)e->trust;
    }
}

/* Whether the package at `path` is verified by the pass: every package it
 * read, and those of the catalog's that the catalog calls INVALID. */
static int package_needs_verify(const char* path) {
    const appreg_catalog_entry_t* e = pass_catalog_entry(path);
    return !e || e->trust == APP_TRUST_INVALID;
}

/* The packages of the pass catalog the pass verifies: those with launchers
 * and those that only open documents. */
static int32_t packages_collect(void) {
    uint32_t cap = 0;
    packages_clear();
    for (uint32_t i = 0; i < g_pass.count; ++i)
        if (package_needs_verify(g_pass.items[i].path) &&
            package_add(g_pass.items[i].path, &cap) != WASMOS_ERR_NONE)
            return WASMOS_NOMEM;
    for (uint32_t i = 0; i < g_pass.doc_count; ++i)
        if (package_needs_verify(g_pass.docs[i].path) &&
            package_add(g_pass.docs[i].path, &cap) != WASMOS_ERR_NONE)
            return WASMOS_NOMEM;
    return WASMOS_ERR_NONE;
}

/* Ask about the next package not yet verified; end the pass after the last.
 * A package whose request cannot be sent stays unchecked, and the next is
 * asked about. */
static void verify_next(void) {
    for (;; g_verify_at++) {
        if (g_verify_at >= g_package_count) {
            packages_clear();
            pass_end(WASMOS_ERR_NONE);
            return;
        }
        int32_t a0, a1, a2, request = 0;
        int32_t rc = wasmos_app_verify_prepare(&g_verify, g_proc_endpoint, g_packages[g_verify_at]);
        if (rc == WASMOS_ERR_NONE) {
            wasmos_app_verify_args(&g_verify, &a0, &a1, &a2);
            if (wasmos_sys_intent_send(&g_loop,
                                       g_proc_endpoint,
                                       g_endpoint,
                                       PROC_IPC_APP_VERIFY,
                                       a0,
                                       a1,
                                       a2,
                                       0,
                                       on_verified,
                                       NULL,
                                       &request) != 0) {
                wasmos_app_verify_release(&g_verify);
                rc = WASMOS_PEER_GONE;
            }
        }
        if (rc == WASMOS_ERR_NONE) {
            g_verify_request = request;
            g_verify_sent_at = wasmos_sched_ticks();
            return;
        }
        verify_record(rc, NULL);
    }
}

/* Leave the package of a verify unanswered for APPREG_STALL_TICKS unchecked
 * and go on with the next: a lost answer never holds a pass for good. The
 * buffer is released with the intent, so an answer arriving later matches
 * nothing and writes nowhere. */
static void verify_tick(int32_t now) {
    if (g_verify_request <= 0 || now - g_verify_sent_at <= APPREG_STALL_TICKS)
        return;
    wasmos_sys_intent_cancel(&g_loop, g_verify_request);
    g_verify_request = 0;
    wasmos_app_verify_release(&g_verify);
    verify_record(WASMOS_TIMEOUT, NULL);
    g_verify_at++;
    appreg_progress_verified(&g_progress);
    verify_next();
}

static void on_scanned(void* user, app_scan_result_t* result, int32_t status) {
    (void)user;
    desktop_listing_clear(&result->desktop);
    if (status != WASMOS_ERR_NONE) {
        app_catalog_clear(&result->catalog);
        pass_end(status);
        return;
    }
    g_pass = result->catalog;
    memset(&result->catalog, 0, sizeof(result->catalog));
    appreg_icon_cap(&g_pass, WASMOS_APPREG_ICON_MAX);
    catalog_record();
    if (packages_collect() != WASMOS_ERR_NONE) {
        packages_clear();
        app_catalog_clear(&g_pass);
        pass_end(WASMOS_NOMEM);
        return;
    }
    g_verify_at = 0;
    verify_next();
}

/* The scan's lookup: the catalog's prefix of a package it describes. */
static int catalog_lookup(void* user, const char* path, const uint8_t** prefix,
                          uint32_t* prefix_len) {
    (void)user;
    const appreg_catalog_entry_t* e = appreg_catalog_find(&g_catalog, path);
    if (!e)
        return 0;
    *prefix = e->prefix;
    *prefix_len = e->prefix_len;
    return 1;
}

/* Start the pass's scan, with the catalog's lookup while the catalog is used. */
static void pass_scan(void) {
    char env[128]; /* a kenv value is at most 128 bytes (doc 24) */
    char path[sizeof(env) + sizeof(APPREG_USER_APPS) + 1];
    static const char key[] = "APP_PATH";
    const int32_t n = wasmos_env_get(key, (int32_t)sizeof(key) - 1, env, (int32_t)sizeof(env));
    (void)snprintf(path,
                   sizeof(path),
                   "%s:%s",
                   n > 0 && n < (int32_t)sizeof(env) ? env : APPREG_DEFAULT_PATH,
                   APPREG_USER_APPS);
    if (g_refreshed && g_catalog_state == CATALOG_READY) {
        appreg_catalog_clear(&g_catalog);
        g_catalog_state = CATALOG_NONE;
        printf("[appreg] app catalog dropped: a refresh reads every package\n");
    }
    g_pass_uses_catalog = g_catalog_state == CATALOG_READY;
    (void)app_scan_set_lookup(g_scan, g_pass_uses_catalog ? catalog_lookup : NULL, NULL);
    const int32_t fs = wasmos_fs_endpoint();
    const int32_t rc =
        fs < 0 ? WASMOS_PEER_GONE
               : app_scan_start(g_scan, &g_loop, fs, APP_SCAN_APPS, path, NULL, on_scanned, NULL);
    if (rc != WASMOS_ERR_NONE)
        pass_end(rc);
}

static void pass_start(void) {
    printf("[appreg] pass begins\n");
    /* Running before the scan starts: it may end, and call pass_end, before
     * app_scan_start returns. */
    g_pass_running = 1;
    g_first_pass_at = 0;
    appreg_progress_start(&g_progress, app_scan_steps(g_scan), wasmos_sched_ticks());
    poll_update();
    if (g_catalog_state == CATALOG_READING) {
        g_pass_waits_catalog = 1; /* catalog_end starts the scan */
        return;
    }
    pass_scan();
}

/* ---- the app catalog ------------------------------------------------------------ */

static int32_t catalog_read_send(uint32_t data_cap);

/* The catalog read is over, with the catalog READY or not used; a pass that
 * waited for it starts its scan. */
static void catalog_end(appreg_catalog_state_t state) {
    wasmos_signed_file_release(&g_catalog_read);
    g_catalog_request = 0;
    g_catalog_state = state;
    poll_update();
    if (g_pass_waits_catalog) {
        g_pass_waits_catalog = 0;
        pass_scan();
    }
}

/* Refuse the catalog for every pass, naming why in one line. */
static void catalog_refuse(const char* why, int32_t code) {
    printf("[appreg] app catalog not used: %s (%d); every package is read\n", why, (int)code);
    catalog_end(CATALOG_NONE);
}

static void on_catalog(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_catalog_request = 0;
    wasmos_signed_file_desc_t d;
    const int32_t status = wasmos_signed_file_result(&g_catalog_read, msg, &d);
    if (status == WASMOS_ERR_PROC_PM_SIGNED_FILE_TOO_LARGE &&
        d.payload_size > g_catalog_read.data_cap && d.payload_size <= APPREG_CATALOG_MAX_BYTES) {
        wasmos_signed_file_release(&g_catalog_read);
        const int32_t rc = catalog_read_send(d.payload_size);
        if (rc != WASMOS_ERR_NONE)
            catalog_refuse("cannot read it", rc);
        return;
    }
    if (status != WASMOS_ERR_NONE) {
        catalog_refuse("cannot read it", status);
        return;
    }
    if (d.trust != APP_TRUST_SYSTEM) {
        catalog_refuse("not signed by the system key", (int32_t)d.trust);
        return;
    }
    uint8_t* payload = (uint8_t*)malloc(d.payload_size ? d.payload_size : 1u);
    if (!payload) {
        catalog_refuse("no memory for it", WASMOS_NOMEM);
        return;
    }
    int32_t rc = wasmos_signed_file_payload(&g_catalog_read, payload, d.payload_size);
    if (rc == WASMOS_ERR_NONE)
        rc = appreg_catalog_parse(&g_catalog, payload, d.payload_size);
    if (rc != WASMOS_ERR_NONE) {
        free(payload);
        catalog_refuse("malformed", rc);
        return;
    }
    if (g_refreshed) {
        appreg_catalog_clear(&g_catalog);
        catalog_end(CATALOG_NONE);
        return;
    }
    printf("[appreg] app catalog: %u packages\n", (unsigned)g_catalog.entry_count);
    catalog_end(CATALOG_READY);
}

/* Ask the process manager for the catalog's payload, with a data area of
 * `data_cap` bytes. */
static int32_t catalog_read_send(uint32_t data_cap) {
    int32_t a0, a1, a2;
    int32_t rc = wasmos_signed_file_prepare(&g_catalog_read,
                                            g_proc_endpoint,
                                            APPREG_CATALOG_PATH,
                                            WASMOS_SIGNED_FILE_KIND_APP_CATALOG,
                                            data_cap);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    wasmos_signed_file_args(&g_catalog_read, &a0, &a1, &a2);
    if (wasmos_sys_intent_send(&g_loop,
                               g_proc_endpoint,
                               g_endpoint,
                               PROC_IPC_SIGNED_FILE_READ,
                               a0,
                               a1,
                               a2,
                               0,
                               on_catalog,
                               NULL,
                               &g_catalog_request) != 0) {
        g_catalog_request = 0;
        wasmos_signed_file_release(&g_catalog_read);
        return WASMOS_PEER_GONE;
    }
    g_catalog_sent_at = wasmos_sched_ticks();
    g_catalog_state = CATALOG_READING;
    return WASMOS_ERR_NONE;
}

/* A catalog read the process manager leaves unanswered for APPREG_STALL_TICKS
 * is given up: the passes read every package. */
static void catalog_tick(int32_t now) {
    if (g_catalog_state != CATALOG_READING || g_catalog_request <= 0 ||
        now - g_catalog_sent_at <= APPREG_STALL_TICKS)
        return;
    wasmos_sys_intent_cancel(&g_loop, g_catalog_request);
    catalog_refuse("unanswered", WASMOS_TIMEOUT);
}

/* ---- requests ------------------------------------------------------------------ */

/* Read and check a LIST or OPENERS descriptor: the buffer must be lent
 * READ|WRITE by the requester, and the descriptor, its result region and its
 * name lie inside the region. */
static int32_t list_parse(const wasmos_ipc_message_t* msg, wasmos_appreg_request_t* d) {
    const int32_t owner = wasmos_ipc_endpoint_owner(msg->source);
    if (msg->arg1 < 0 || msg->arg2 < (int32_t)sizeof(*d) ||
        (int64_t)msg->arg1 + msg->arg2 > INT32_MAX || owner <= 0 ||
        wasmos_xfer_buffer_lent_by(
            msg->arg0, owner, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) != 0 ||
        wasmos_xfer_buffer_read(msg->arg0, d, (int32_t)sizeof(*d), msg->arg1) != 0 ||
        d->version != WASMOS_APPREG_VERSION || d->bytes != sizeof(*d) || d->flags != 0 ||
        d->result_off > (uint32_t)msg->arg2 ||
        d->result_cap > (uint32_t)msg->arg2 - d->result_off || d->name_off > (uint32_t)msg->arg2 ||
        d->name_len > (uint32_t)msg->arg2 - d->name_off)
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    return WASMOS_ERR_NONE;
}

static uint32_t pad4(uint32_t n) {
    return (n + 3u) & ~3u;
}

/* Bytes of entry `e`'s record, 0 when a string does not fit its length field. */
static uint32_t record_bytes(const app_entry_t* e) {
    const size_t name = strlen(e->name), category = strlen(e->category), path = strlen(e->path);
    if (name > 0xFFFFu || category > 0xFFFFu || path > 0xFFFFu || e->args_len > 0xFFFFu ||
        e->icon_size > 0x7FFF0000u)
        return 0;
    return pad4((uint32_t)(sizeof(wasmos_appreg_entry_t) + name + category + path + e->args_len +
                           e->icon_size));
}

/* Write entry `e`'s record of `bytes` bytes at `at` of the request's buffer. */
static int32_t record_write(const wasmos_ipc_message_t* msg, uint32_t at, const app_entry_t* e,
                            uint32_t bytes) {
    uint8_t* rec = (uint8_t*)calloc(1, bytes);
    if (!rec)
        return WASMOS_NOMEM;
    wasmos_appreg_entry_t h;
    memset(&h, 0, sizeof(h));
    h.bytes = bytes;
    h.trust = e->trust;
    h.flags = e->trust_flags;
    h.icon_format = e->icon ? e->icon_format : 0;
    h.icon_len = e->icon ? e->icon_size : 0;
    h.cap_mask = e->cap_mask;
    memcpy(h.key_id, e->key_id, sizeof(h.key_id));
    h.name_len = (uint16_t)strlen(e->name);
    h.category_len = (uint16_t)strlen(e->category);
    h.path_len = (uint16_t)strlen(e->path);
    h.args_len = (uint16_t)e->args_len;
    uint32_t o = 0;
    memcpy(rec, &h, sizeof(h));
    o += sizeof(h);
    memcpy(rec + o, e->name, h.name_len);
    o += h.name_len;
    memcpy(rec + o, e->category, h.category_len);
    o += h.category_len;
    memcpy(rec + o, e->path, h.path_len);
    o += h.path_len;
    if (h.args_len)
        memcpy(rec + o, e->args, h.args_len);
    o += h.args_len;
    if (h.icon_len)
        memcpy(rec + o, e->icon, h.icon_len);
    const int32_t rc = wasmos_xfer_buffer_write(msg->arg0, rec, (int32_t)bytes, (int32_t)at);
    free(rec);
    return rc == 0 ? WASMOS_ERR_NONE : WASMOS_ERR_APPREG_BAD_REQUEST;
}

/* Bytes of document record `d`'s OPENERS record, 0 when a string does not
 * fit its length field. */
static uint32_t opener_bytes(const app_doc_t* d) {
    const size_t name = strlen(d->app), path = strlen(d->path);
    if (name > 0xFFFFu || path > 0xFFFFu)
        return 0;
    return pad4((uint32_t)(sizeof(wasmos_appreg_opener_t) + name + path));
}

static int32_t opener_write(const wasmos_ipc_message_t* msg, uint32_t at, const app_doc_t* d,
                            uint32_t bytes) {
    uint8_t* rec = (uint8_t*)calloc(1, bytes);
    if (!rec)
        return WASMOS_NOMEM;
    wasmos_appreg_opener_t h;
    memset(&h, 0, sizeof(h));
    h.bytes = bytes;
    h.trust = d->trust;
    h.flags = d->trust_flags;
    h.role = d->role == APP_DOC_VIEWER ? WASMOS_APPREG_ROLE_VIEWER : WASMOS_APPREG_ROLE_EDITOR;
    h.name_len = (uint16_t)strlen(d->app);
    h.path_len = (uint16_t)strlen(d->path);
    memcpy(rec, &h, sizeof(h));
    memcpy(rec + sizeof(h), d->app, h.name_len);
    memcpy(rec + sizeof(h) + h.name_len, d->path, h.path_len);
    const int32_t rc = wasmos_xfer_buffer_write(msg->arg0, rec, (int32_t)bytes, (int32_t)at);
    free(rec);
    return rc == 0 ? WASMOS_ERR_NONE : WASMOS_ERR_APPREG_BAD_REQUEST;
}

/* What a LIST or an OPENERS answers with: `count` items, each item `i`'s
 * record `bytes(i)` bytes (0: not listed) written by `write(i)`. */
typedef struct {
    uint32_t count;
    uint32_t (*bytes)(const void* ctx, uint32_t i);
    int32_t (*write)(const void* ctx, const wasmos_ipc_message_t* msg, uint32_t at, uint32_t i,
                     uint32_t bytes);
    const void* ctx;
} appreg_records_t;

/* Answer a LIST or an OPENERS whose descriptor is `d` with the records from
 * d->cursor on, whole records only, as many as fit d->result_cap. */
static void answer_records(const wasmos_ipc_message_t* msg, wasmos_appreg_request_t* d,
                           const appreg_records_t* r) {
    int32_t rc = WASMOS_ERR_NONE;
    d->generation = g_generation;
    if (wasmos_xfer_buffer_write(msg->arg0, d, (int32_t)sizeof(*d), msg->arg1) != 0)
        rc = WASMOS_ERR_APPREG_BAD_REQUEST;
    uint32_t at = 0, entries = 0, cursor = d->cursor;
    for (; rc == WASMOS_ERR_NONE && cursor < r->count; ++cursor) {
        const uint32_t bytes = r->bytes(r->ctx, cursor);
        if (bytes == 0)
            continue; /* a string longer than a record can say: not listed */
        if (bytes > d->result_cap - at)
            break;
        rc = r->write(r->ctx, msg, (uint32_t)msg->arg1 + d->result_off + at, cursor, bytes);
        at += bytes;
        entries++;
    }
    if (rc == WASMOS_ERR_NONE && entries == 0 && cursor < r->count)
        rc = WASMOS_ERR_APPREG_NO_ROOM; /* the same cursor again would never end */
    if (rc != WASMOS_ERR_NONE) {
        reply(msg->source, msg->request_id, APPREG_IPC_ERROR, rc, 0, 0);
        return;
    }
    reply(msg->source,
          msg->request_id,
          APPREG_IPC_RESP,
          (int32_t)entries,
          (int32_t)at,
          cursor < r->count ? (int32_t)cursor : 0);
}

static uint32_t entry_bytes_at(const void* ctx, uint32_t i) {
    (void)ctx;
    return record_bytes(&g_listing.items[i]);
}

static int32_t entry_write_at(const void* ctx, const wasmos_ipc_message_t* msg, uint32_t at,
                              uint32_t i, uint32_t bytes) {
    (void)ctx;
    return record_write(msg, at, &g_listing.items[i], bytes);
}

static void on_list(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    wasmos_appreg_request_t d;
    memset(&d, 0, sizeof(d));
    int32_t rc = list_parse(msg, &d);
    if (rc == WASMOS_ERR_NONE && d.name_len != 0)
        rc = WASMOS_ERR_APPREG_BAD_REQUEST;
    if (rc == WASMOS_ERR_NONE && g_generation == 0)
        rc = WASMOS_ERR_APPREG_NOT_READY;
    if (rc != WASMOS_ERR_NONE) {
        reply(msg->source, msg->request_id, APPREG_IPC_ERROR, rc, 0, 0);
        return;
    }
    const appreg_records_t r = {
        .count = g_listing.count, .bytes = entry_bytes_at, .write = entry_write_at};
    answer_records(msg, &d, &r);
}

/* The openers of one file name: pointers into g_listing.docs. */
typedef struct {
    const app_doc_t** items;
    uint32_t count;
} appreg_openers_t;

static uint32_t opener_bytes_at(const void* ctx, uint32_t i) {
    return opener_bytes(((const appreg_openers_t*)ctx)->items[i]);
}

static int32_t opener_write_at(const void* ctx, const wasmos_ipc_message_t* msg, uint32_t at,
                               uint32_t i, uint32_t bytes) {
    return opener_write(msg, at, ((const appreg_openers_t*)ctx)->items[i], bytes);
}

static void on_openers(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    wasmos_appreg_request_t d;
    memset(&d, 0, sizeof(d));
    char* name = NULL;
    int32_t rc = list_parse(msg, &d);
    if (rc == WASMOS_ERR_NONE && (d.name_len == 0 || d.name_len > SPAWN_WATCH_PATH_MAX))
        rc = WASMOS_ERR_APPREG_BAD_REQUEST;
    if (rc == WASMOS_ERR_NONE && g_generation == 0)
        rc = WASMOS_ERR_APPREG_NOT_READY;
    if (rc == WASMOS_ERR_NONE) {
        name = (char*)malloc(d.name_len + 1);
        if (!name)
            rc = WASMOS_NOMEM;
        else if (wasmos_xfer_buffer_read(
                     msg->arg0, name, (int32_t)d.name_len, msg->arg1 + (int32_t)d.name_off) != 0)
            rc = WASMOS_ERR_APPREG_BAD_REQUEST;
        else
            name[d.name_len] = '\0';
    }
    appreg_openers_t openers = {0};
    if (rc == WASMOS_ERR_NONE && strlen(name) != d.name_len)
        rc = WASMOS_ERR_APPREG_BAD_REQUEST; /* a NUL inside the name */
    if (rc == WASMOS_ERR_NONE && g_listing.doc_count > 0) {
        openers.items = (const app_doc_t**)malloc(g_listing.doc_count * sizeof(*openers.items));
        if (!openers.items)
            rc = WASMOS_NOMEM;
        else
            openers.count =
                app_catalog_openers(&g_listing, name, openers.items, g_listing.doc_count);
    }
    free(name);
    if (rc != WASMOS_ERR_NONE) {
        free(openers.items);
        reply(msg->source, msg->request_id, APPREG_IPC_ERROR, rc, 0, 0);
        return;
    }
    const appreg_records_t r = {.count = openers.count,
                                .bytes = opener_bytes_at,
                                .write = opener_write_at,
                                .ctx = &openers};
    answer_records(msg, &d, &r);
    free(openers.items);
}

/* Answer the describe at the head of the queue and drop it: with the record of
 * `e` when `status` is WASMOS_ERR_NONE, else with `status`. */
static void describe_answer(int32_t status, app_entry_t* e) {
    appreg_describe_req_t q = g_describes[0];
    memmove(g_describes, g_describes + 1, (size_t)(g_describe_count - 1) * sizeof(*g_describes));
    g_describe_count--;
    uint32_t bytes = 0;
    if (status == WASMOS_ERR_NONE) {
        appreg_naming_rule_entry(&g_listing, e);
        app_catalog_t c = {.items = e, .count = 1, .capacity = 1};
        appreg_icon_cap(&c, WASMOS_APPREG_ICON_MAX);
        bytes = record_bytes(e);
        if (bytes == 0 || bytes > q.d.result_cap)
            status = WASMOS_ERR_APPREG_NO_ROOM;
    }
    if (status == WASMOS_ERR_NONE) {
        const wasmos_ipc_message_t at = {.source = q.source, .arg0 = q.buffer, .arg1 = q.offset};
        q.d.generation = g_generation;
        if (wasmos_xfer_buffer_write(q.buffer, &q.d, (int32_t)sizeof(q.d), q.offset) != 0)
            status = WASMOS_ERR_APPREG_BAD_REQUEST;
        else
            status = record_write(&at, (uint32_t)q.offset + q.d.result_off, e, bytes);
    }
    if (status == WASMOS_ERR_NONE)
        reply(q.source, q.request_id, APPREG_IPC_RESP, 1, (int32_t)bytes, 0);
    else
        reply(q.source, q.request_id, APPREG_IPC_ERROR, status, 0, 0);
    free(q.path);
}

/* The describe at the head of the queue ended: answer it and start the next. */
static void on_described(void* user, int32_t status, app_entry_t* e) {
    (void)user;
    describe_answer(status, e);
    describe_next();
}

/* Start the describe at the head of the queue once a listing exists; one
 * that cannot start is answered at once. */
static void describe_next(void) {
    while (g_describe_count > 0 && g_generation != 0 && !appreg_describe_busy(g_describe)) {
        const int32_t fs = wasmos_fs_endpoint();
        const int32_t rc = fs < 0 ? WASMOS_PEER_GONE
                                  : appreg_describe_start(g_describe,
                                                          &g_loop,
                                                          g_endpoint,
                                                          fs,
                                                          g_proc_endpoint,
                                                          g_describes[0].path,
                                                          on_described,
                                                          NULL);
        if (rc == WASMOS_ERR_NONE)
            break;
        describe_answer(rc, NULL);
    }
    poll_update();
}

static void on_describe(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    wasmos_appreg_request_t d;
    memset(&d, 0, sizeof(d));
    char* path = NULL;
    int32_t rc = list_parse(msg, &d);
    if (rc == WASMOS_ERR_NONE && (d.name_len < 2 || d.name_len > SPAWN_WATCH_PATH_MAX))
        rc = WASMOS_ERR_APPREG_BAD_REQUEST;
    if (rc == WASMOS_ERR_NONE) {
        path = (char*)malloc(d.name_len + 1);
        if (!path)
            rc = WASMOS_NOMEM;
        else if (wasmos_xfer_buffer_read(
                     msg->arg0, path, (int32_t)d.name_len, msg->arg1 + (int32_t)d.name_off) != 0)
            rc = WASMOS_ERR_APPREG_BAD_REQUEST;
        else
            path[d.name_len] = '\0';
    }
    if (rc == WASMOS_ERR_NONE &&
        (strlen(path) != d.name_len || path[0] != '/' || path[d.name_len - 1] == '/'))
        rc = WASMOS_ERR_APPREG_BAD_REQUEST; /* not an absolute path to a file */
    /* One describe per sender at a time: a client cannot hold the queue, and
     * every describe reads a whole asset table. */
    for (uint32_t i = 0; rc == WASMOS_ERR_NONE && i < g_describe_count; ++i)
        if (g_describes[i].source == msg->source)
            rc = WASMOS_ERR_APPREG_BUSY;
    if (rc == WASMOS_ERR_NONE && g_describe_count == g_describe_cap) {
        const uint32_t cap = g_describe_cap ? g_describe_cap * 2u : 4u;
        appreg_describe_req_t* items =
            (appreg_describe_req_t*)realloc(g_describes, (size_t)cap * sizeof(*items));
        if (!items) {
            rc = WASMOS_NOMEM;
        } else {
            g_describes = items;
            g_describe_cap = cap;
        }
    }
    if (rc != WASMOS_ERR_NONE) {
        free(path);
        reply(msg->source, msg->request_id, APPREG_IPC_ERROR, rc, 0, 0);
        return;
    }
    g_describes[g_describe_count++] = (appreg_describe_req_t){.source = msg->source,
                                                              .request_id = msg->request_id,
                                                              .buffer = msg->arg0,
                                                              .offset = msg->arg1,
                                                              .d = d,
                                                              .path = path};
    describe_next();
}

static void on_watch(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    for (uint32_t i = 0; i < g_watcher_count; ++i)
        if (g_watchers[i].endpoint == msg->source) {
            reply(msg->source, msg->request_id, APPREG_IPC_RESP, (int32_t)g_generation, 0, 0);
            return;
        }
    if (g_watcher_count == g_watcher_cap) {
        const uint32_t cap = g_watcher_cap ? g_watcher_cap * 2u : 4u;
        appreg_watcher_t* items =
            (appreg_watcher_t*)realloc(g_watchers, (size_t)cap * sizeof(*items));
        if (!items) {
            reply(msg->source, msg->request_id, APPREG_IPC_ERROR, WASMOS_NOMEM, 0, 0);
            return;
        }
        g_watchers = items;
        g_watcher_cap = cap;
    }
    g_watchers[g_watcher_count++] = (appreg_watcher_t){.endpoint = msg->source, .pending = 0};
    reply(msg->source, msg->request_id, APPREG_IPC_RESP, (int32_t)g_generation, 0, 0);
}

static void on_refresh(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_refreshed = 1; /* this pass and every later one read every package */
    const int32_t rc = appreg_waiters_add(
        g_pass_running ? &g_next_pass : &g_this_pass, msg->source, msg->request_id, 0, 0);
    if (rc != WASMOS_ERR_NONE) {
        reply(msg->source, msg->request_id, APPREG_IPC_ERROR, rc, 0, 0);
        return;
    }
    if (!g_pass_running) {
        g_retry_at = 0;
        pass_start();
    }
}

/* ---- installing and removing ------------------------------------------------- */

static void change_next(void);

static void on_changed(void* user, int32_t status, uint32_t trust) {
    (void)user;
    appreg_change_t c = g_change;
    memset(&g_change, 0, sizeof(g_change));
    const int install = c.type == APPREG_IPC_INSTALL_REQ;
    if (status != WASMOS_ERR_NONE) {
        printf("[appreg] %s %s failed: %d\n",
               install ? "installing" : "removing",
               c.path,
               (int)status);
        reply(c.source, c.request_id, APPREG_IPC_ERROR, status, 0, 0);
    } else {
        if (install)
            printf("[appreg] installed %s into %s\n", c.path, WASMOS_APPREG_INSTALL_DIR);
        else
            printf("[appreg] removed %s from %s\n", c.path, WASMOS_APPREG_INSTALL_DIR);
        /* Answered by the first pass that begins after the change. */
        const int32_t rc = appreg_waiters_add(g_pass_running ? &g_next_pass : &g_this_pass,
                                              c.source,
                                              c.request_id,
                                              install ? (int32_t)trust : 0,
                                              1);
        if (rc != WASMOS_ERR_NONE)
            reply(c.source, c.request_id, APPREG_IPC_ERROR, rc, 0, 0);
        else if (!g_pass_running) {
            g_retry_at = 0;
            pass_start();
        }
    }
    free(c.path);
    change_next();
}

/* Start the oldest change waiting, when none runs. One that cannot start is
 * answered at once and the next is tried. */
static void change_next(void) {
    while (!appreg_job_busy(g_job) && g_change_count > 0) {
        g_change = g_changes[0];
        memmove(g_changes, g_changes + 1, (size_t)(g_change_count - 1) * sizeof(*g_changes));
        g_change_count--;
        const int32_t fs = wasmos_fs_endpoint();
        int32_t rc = WASMOS_PEER_GONE;
        if (fs >= 0 && g_change.type == APPREG_IPC_INSTALL_REQ)
            rc = appreg_job_install(g_job,
                                    &g_loop,
                                    g_endpoint,
                                    fs,
                                    g_proc_endpoint,
                                    WASMOS_APPREG_INSTALL_DIR,
                                    g_change.path,
                                    on_changed,
                                    NULL);
        else if (fs >= 0)
            rc = appreg_job_remove(g_job,
                                   &g_loop,
                                   g_endpoint,
                                   fs,
                                   WASMOS_APPREG_INSTALL_DIR,
                                   g_change.path,
                                   on_changed,
                                   NULL);
        if (rc != WASMOS_ERR_NONE) {
            reply(g_change.source, g_change.request_id, APPREG_IPC_ERROR, rc, 0, 0);
            free(g_change.path);
            memset(&g_change, 0, sizeof(g_change));
        }
    }
    poll_update();
}

/* The path of an INSTALL's or a REMOVE's descriptor, as a new string: the
 * buffer must be lent at least READ by the requester, and the descriptor and
 * path lie inside the region. */
static int32_t change_parse(const wasmos_ipc_message_t* msg, char** out) {
    wasmos_appreg_package_t d;
    const int32_t owner = wasmos_ipc_endpoint_owner(msg->source);
    *out = NULL;
    if (msg->arg1 < 0 || msg->arg2 < (int32_t)sizeof(d) ||
        (int64_t)msg->arg1 + msg->arg2 > INT32_MAX || owner <= 0 ||
        wasmos_xfer_buffer_lent_by(msg->arg0, owner, WASMOS_BUFFER_GRANT_READ) != 0 ||
        wasmos_xfer_buffer_read(msg->arg0, &d, (int32_t)sizeof(d), msg->arg1) != 0 ||
        d.version != WASMOS_APPREG_VERSION || d.bytes != sizeof(d) || d.flags != 0 ||
        d.path_len == 0 || d.path_len > SPAWN_WATCH_PATH_MAX || d.path_off > (uint32_t)msg->arg2 ||
        d.path_len > (uint32_t)msg->arg2 - d.path_off)
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    char* path = (char*)malloc(d.path_len + 1);
    if (!path)
        return WASMOS_NOMEM;
    path[d.path_len] = '\0';
    if (wasmos_xfer_buffer_read(
            msg->arg0, path, (int32_t)d.path_len, msg->arg1 + (int32_t)d.path_off) != 0 ||
        strlen(path) != d.path_len) { /* a NUL inside the path */
        free(path);
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    }
    *out = path;
    return WASMOS_ERR_NONE;
}

static void on_change(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    char* path = NULL;
    int32_t rc = wasmos_ipc_endpoint_has_cap(msg->source, WASMOS_CAP_APPS_INSTALL) == 1
                     ? change_parse(msg, &path)
                     : WASMOS_ERR_APPREG_NOT_AUTHORIZED;
    if (rc == WASMOS_ERR_NONE && g_change_count == g_change_cap) {
        const uint32_t cap = g_change_cap ? g_change_cap * 2u : 4u;
        appreg_change_t* items = (appreg_change_t*)realloc(g_changes, (size_t)cap * sizeof(*items));
        if (items) {
            g_changes = items;
            g_change_cap = cap;
        } else {
            rc = WASMOS_NOMEM;
        }
    }
    if (rc != WASMOS_ERR_NONE) {
        free(path);
        reply(msg->source, msg->request_id, APPREG_IPC_ERROR, rc, 0, 0);
        return;
    }
    g_changes[g_change_count++] = (appreg_change_t){
        .source = msg->source, .request_id = msg->request_id, .type = msg->type, .path = path};
    change_next();
}

/* ---- mounted volumes ------------------------------------------------------------ */

/* Start the first pass, logging why: "holds answered" once every wait that
 * holds it is answered, or, when APPREG_MOUNT_GRACE_TICKS ran out first, one
 * "after the mount grace, unanswered=<path>" line per holding wait still
 * outstanding. */
static void first_pass_start(int grace) {
    if (!grace)
        printf("[appreg] first pass: holds answered\n");
    for (uint32_t i = 0; grace && i < APPREG_MOUNT_COUNT; ++i) {
        if (g_mounts[i].holds_first_pass && !g_mounts[i].answered)
            printf("[appreg] first pass after the mount grace, unanswered=%s\n", g_mounts[i].path);
    }
    pass_start();
}

/* A volume of g_mounts is mounted (or cannot be waited for): the first pass
 * starts once every wait that holds it is answered, and a pass that began
 * without the volume is followed by one more. */
static void on_mounted(void* user, const wasmos_ipc_message_t* msg) {
    appreg_mount_t* mount = (appreg_mount_t*)user;
    (void)wasmos_xfer_buffer_release(mount->buffer);
    mount->buffer = -1;
    mount->answered = 1;
    if (mount->holds_first_pass && g_mounts_waiting > 0u)
        g_mounts_waiting--;
    if (msg->type != FSMGR_IPC_MOUNT_WAIT_RESP) {
        printf("[appreg] cannot wait for %s: %d\n", mount->path, (int)msg->arg0);
        if (g_first_pass_at != 0 && g_mounts_waiting == 0u)
            first_pass_start(0); /* nothing more to wait for */
        return;
    }
    printf("[appreg] mount wait answered: %s\n", mount->path);
    if (g_first_pass_at != 0) {
        if (g_mounts_waiting == 0u)
            first_pass_start(0);
    } else if (g_pass_running) {
        g_pass_again = 1;
    } else {
        g_retry_at = 0;
        pass_start();
    }
}

/* The endpoint fs-manager answers the mount waits on, created on first use.
 * Returns it, or a negative packed code. */
static int32_t mount_endpoint(void) {
    if (g_mount_endpoint >= 0)
        return g_mount_endpoint;
    const int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0)
        return ep;
    const int32_t added = wasmos_sys_event_loop_add_endpoint(&g_loop, ep);
    if (added != WASMOS_ERR_NONE) {
        /* Not kept, so nothing is sent from an endpoint g_loop does not take.
         * The endpoint itself stays allocated: no host call destroys one, and
         * it ends with this process. */
        return added;
    }
    g_mount_endpoint = ep;
    return ep;
}

/* Ask fs-manager to answer once `mount` is mounted (FSMGR_IPC_MOUNT_WAIT_REQ),
 * in a buffer this service owns and lends it READ until the answer, on
 * g_mount_endpoint. */
static int32_t mount_wait_start(appreg_mount_t* mount) {
    const int32_t fs = wasmos_fs_endpoint();
    if (fs < 0)
        return WASMOS_PEER_GONE;
    const int32_t ep = mount_endpoint();
    if (ep < 0)
        return ep;
    wasmos_fsmgr_mount_wait_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = FSMGR_MOUNT_WAIT_DESC_VERSION;
    desc.path_len = (uint32_t)strlen(mount->path);
    memcpy(desc.path, mount->path, desc.path_len + 1u);
    mount->buffer = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (mount->buffer < 0) {
        mount->buffer = -1;
        return WASMOS_NOMEM;
    }
    /* TODO(#1251): the mount wait has no deadline of its own. An answer lost
     * to a stranger keeping g_mount_endpoint full leaves this intent pending,
     * holding one of g_loop's intent slots, and the buffer lent to fs-manager
     * for the life of the process; a volume mounted after the first pass
     * began is listed only by the next APPREG_IPC_REFRESH_REQ. The wait for a
     * volume the machine does not have -- /examples without examples.img --
     * is never answered and holds the same intent slot and one of
     * fs-manager's mount-wait slots. */
    if (wasmos_xfer_buffer_borrow(fs, mount->buffer, WASMOS_BUFFER_GRANT_READ) < 0 ||
        wasmos_sys_intent_send(&g_loop,
                               fs,
                               ep,
                               FSMGR_IPC_MOUNT_WAIT_REQ,
                               mount->buffer,
                               0,
                               (int32_t)sizeof(desc),
                               0,
                               on_mounted,
                               mount,
                               NULL) != 0) {
        (void)wasmos_xfer_buffer_release(mount->buffer);
        mount->buffer = -1;
        return WASMOS_PEER_GONE;
    }
    return WASMOS_ERR_NONE;
}

/* ---- start --------------------------------------------------------------------- */

static void on_registered(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)wasmos_xfer_buffer_release(g_register_buffer);
    g_register_buffer = -1;
    if (msg->type != SVC_IPC_REGISTER_RESP)
        printf("[appreg] registering failed: %d/%d\n", (int)msg->arg0, (int)msg->arg1);
    /* Clients find the registry by its name or class, so it is ready once it
     * is registered; LIST answers NOT_READY until the first pass ends. */
    (void)wasmos_sys_notify_ready_nowait(g_proc_endpoint);
}

static int32_t register_start(void) {
    svc_register_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)g_endpoint;
    memcpy(desc.name, WASMOS_APPREG_NAME, sizeof(WASMOS_APPREG_NAME));
    memcpy(desc.class_name, WASMOS_APPREG_CLASS, sizeof(WASMOS_APPREG_CLASS));
    g_register_buffer = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (g_register_buffer < 0)
        return g_register_buffer;
    if (wasmos_sys_intent_send(&g_loop,
                               g_proc_endpoint,
                               g_endpoint,
                               SVC_IPC_REGISTER_DESC_REQ,
                               0,
                               (int32_t)sizeof(desc),
                               g_register_buffer,
                               0,
                               on_registered,
                               NULL,
                               NULL) != 0) {
        (void)wasmos_xfer_buffer_release(g_register_buffer);
        g_register_buffer = -1;
        return WASMOS_PEER_GONE;
    }
    return WASMOS_ERR_NONE;
}

int32_t initialize(void) {
    g_proc_endpoint = wasmos_startup_proc_endpoint();
    g_endpoint = wasmos_ipc_create_endpoint();
    g_scan = app_scan_create();
    g_job = appreg_job_create();
    g_describe = appreg_describe_create();
    if (g_endpoint < 0 || !g_scan || !g_job || !g_describe) {
        printf("[appreg] cannot start: no endpoint or memory\n");
        return g_endpoint < 0 ? g_endpoint : WASMOS_NOMEM;
    }
    wasmos_sys_event_loop_init(&g_loop, g_endpoint, 0x6000);
    if (wasmos_sys_event_register(&g_loop, APPREG_IPC_LIST_REQ, on_list, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_REFRESH_REQ, on_refresh, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_INSTALL_REQ, on_change, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_REMOVE_REQ, on_change, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_OPENERS_REQ, on_openers, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_WATCH_REQ, on_watch, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_DESCRIBE_REQ, on_describe, NULL) != 0) {
        printf("[appreg] cannot start: handler table full\n");
        return WASMOS_NOMEM;
    }
    const int32_t rc = register_start();
    if (rc != WASMOS_ERR_NONE) {
        printf("[appreg] cannot register: %d\n", (int)rc);
        return rc;
    }
    /* The catalog is read while the first pass waits for /user. */
    const int32_t catalog_rc = catalog_read_send(APPREG_CATALOG_FIRST_BYTES);
    if (catalog_rc != WASMOS_ERR_NONE)
        catalog_refuse("cannot ask for it", catalog_rc);
    /* The first pass waits for the volumes of g_mounts that hold it, at most
     * APPREG_MOUNT_GRACE_TICKS; without such a wait it starts at once. */
    const int32_t first = wasmos_sched_ticks() + APPREG_MOUNT_GRACE_TICKS;
    g_first_pass_at = first != 0 ? first : 1;
    for (uint32_t i = 0; i < APPREG_MOUNT_COUNT; ++i) {
        const int32_t wait_rc = mount_wait_start(&g_mounts[i]);
        if (wait_rc == WASMOS_ERR_NONE) {
            if (g_mounts[i].holds_first_pass)
                g_mounts_waiting++;
        } else {
            g_mounts[i].answered = 1;
            printf("[appreg] cannot wait for %s: %d\n", g_mounts[i].path, (int)wait_rc);
        }
    }
    if (g_mounts_waiting == 0u)
        first_pass_start(0);
    poll_update();
    for (;;) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 16);
        const int32_t now = wasmos_sched_ticks();
        appreg_job_tick(g_job, now, APPREG_STALL_TICKS);
        appreg_describe_tick(g_describe, now, APPREG_STALL_TICKS);
        pkg_probe_tick(now, APPREG_STALL_TICKS);
        catalog_tick(now);
        if (watchers_pending()) {
            watchers_notify();
            poll_update();
        }
        if (g_first_pass_at != 0) {
            if (now - g_first_pass_at >= 0)
                first_pass_start(1);
        } else if (g_pass_running) {
            app_scan_tick(g_scan, now, APPREG_STALL_TICKS);
            verify_tick(now);
            (void)appreg_progress_tick(
                &g_progress, app_scan_steps(g_scan), now, g_endpoint, &g_this_pass, &g_next_pass);
        } else if (g_retry_at != 0 && now - g_retry_at >= 0) {
            g_retry_at = 0;
            pass_start();
        }
    }
}

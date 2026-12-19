/* appreg - the app registry: the installed applications and how far each is
 * trusted (docs/architecture/23-cli-and-user-space.md, "App Registry").
 *
 * A pass lists the search path -- APP_PATH, else APPREG_DEFAULT_PATH, then
 * APPREG_USER_APPS -- and reads every package's app manifest into a catalog
 * (the workbench's app_scan/app_catalog, src/services/workbench): one entry
 * per launcher. It then asks the process manager how far it trusts each
 * package (PROC_IPC_APP_VERIFY, the check every start of it makes), one
 * package at a time, and applies the naming rule: an entry of a package no
 * trusted key verified (unsigned, allowed, or altered) whose name is also the
 * name of an entry of a verified package (system or publisher), ASCII case
 * ignored, shows under the package's file name instead -- or its path when the
 * file name is such a name too -- so an unverified package never passes for a
 * verified app. The finished catalog, sorted by category and name, replaces
 * the listing; when it differs from the one before, the generation advances.
 *
 * A pass runs at start and on each APPREG_IPC_REFRESH_REQ; a refresh that
 * arrives during a pass is answered by the next one, which starts when the
 * current one ends.
 *
 * APPREG_IPC_INSTALL_REQ and APPREG_IPC_REMOVE_REQ change the install
 * directory, WASMOS_APPREG_INSTALL_DIR (appreg_install.h); each needs
 * apps.install, which is checked on the sender when the request arrives. They
 * run one at a time, in the order they arrived, beside any pass; one that
 * succeeds is answered like a refresh, by the first pass that begins after it,
 * so the answer's generation is that of a listing which holds the change. A verify the process
 * manager leaves unanswered for APPREG_STALL_TICKS leaves its package unchecked, and the pass goes
 * on. Until a pass has succeeded, one that failed is run again after APPREG_RETRY_TICKS.
 * TODO(#530): nothing tells a client that the listing changed, and nothing
 * starts a pass when /user is mounted after the first one or a trust change
 * is made; a client sees either only after a REFRESH. The trust in a listing is advisory: the
 * kernel verifies again on every start, so a listing that went stale never lets anything start.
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
#include "appreg_install.h"
#include "appreg_names.h"
#include "wasmos/api.h"
#include "wasmos/app_verify.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"

#define APPREG_DEFAULT_PATH "/boot/apps:/boot/system/utils"
#define APPREG_USER_APPS "/user/apps"
/* How long a parked loop waits while a pass runs, to drive the scan's timers. */
#define APPREG_POLL_MS 50
/* A filesystem request unanswered this many scheduler ticks ends the pass; a
 * verify unanswered as long leaves its package unchecked. */
#define APPREG_STALL_TICKS 3000
/* Before the first listing exists, a pass that failed is run again after this
 * many scheduler ticks. */
#define APPREG_RETRY_TICKS 1000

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
static wasmos_app_verify_t g_verify;
static int32_t g_verify_request; /* the verify in flight, 0 for none */
static int32_t g_verify_sent_at; /* the tick it was sent at */
/* The tick a failed first pass is run again at, 0 for none. */
static int32_t g_retry_at;

/* Requests a pass answers -- REFRESH, and INSTALL and REMOVE once done:
 * those the running pass answers, and those that came during it, which the
 * next pass answers. Each grows by doubling. */
typedef struct {
    int32_t source;
    int32_t request_id;
    int32_t a2;    /* the answer's arg2: an INSTALL's APP_TRUST_*, else 0 */
    int is_change; /* an INSTALL or REMOVE, which succeeded already */
} appreg_waiter_t;
typedef struct {
    appreg_waiter_t* items;
    uint32_t count, cap;
} appreg_waiters_t;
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

static void pass_start(void);

/* Park with APPREG_POLL_MS while a timer has to be driven -- a pass, a change,
 * a retry -- and without a deadline otherwise. */
static void poll_update(void) {
    g_loop.poll_timeout_ms =
        (g_pass_running || appreg_job_busy(g_job) || g_retry_at != 0) ? APPREG_POLL_MS : 0;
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
           memcmp(a->key_id, b->key_id, 16) == 0;
}

static int listing_same(const app_catalog_t* a, const app_catalog_t* b) {
    if (a->count != b->count)
        return 0;
    for (uint32_t i = 0; i < a->count; ++i)
        if (!entry_same(&a->items[i], &b->items[i]))
            return 0;
    return 1;
}

/* ---- a pass -------------------------------------------------------------------- */

static int32_t waiter_add(appreg_waiters_t* w, int32_t source, int32_t request_id, int32_t a2,
                          int is_change) {
    if (w->count == w->cap) {
        const uint32_t cap = w->cap ? w->cap * 2u : 4u;
        appreg_waiter_t* items = (appreg_waiter_t*)realloc(w->items, (size_t)cap * sizeof(*items));
        if (!items)
            return WASMOS_NOMEM;
        w->items = items;
        w->cap = cap;
    }
    w->items[w->count++] = (appreg_waiter_t){
        .source = source, .request_id = request_id, .a2 = a2, .is_change = is_change};
    return WASMOS_ERR_NONE;
}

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
    waiters_answer(&g_this_pass, status);
    if (g_next_pass.count > 0) {
        const appreg_waiters_t answered = g_this_pass;
        g_this_pass = g_next_pass;
        g_next_pass = answered;
        g_retry_at = 0;
        pass_start();
    }
}

static void verify_next(void);

/* Record the answer about entry g_verify_at in it and in every later entry
 * of the same package. */
static void verify_record(int32_t status, const wasmos_app_verify_desc_t* d) {
    app_entry_t* e = &g_pass.items[g_verify_at];
    for (uint32_t i = g_verify_at; i < g_pass.count; ++i) {
        app_entry_t* x = &g_pass.items[i];
        if (i != g_verify_at && strcmp(x->path, e->path) != 0)
            continue;
        if (status == WASMOS_ERR_NONE) {
            x->trust = (uint8_t)d->trust;
            if (d->trust != APP_TRUST_UNSIGNED)
                memcpy(x->key_id, d->key_id, sizeof(x->key_id));
        } else {
            x->trust = APP_TRUST_INVALID;
            x->trust_flags |= WASMOS_APPREG_ENTRY_UNCHECKED;
        }
    }
    if (status != WASMOS_ERR_NONE)
        printf("[appreg] %s not verified: %d\n", e->path, (int)status);
}

static void on_verified(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_verify_request = 0;
    wasmos_app_verify_desc_t d;
    const int32_t status = wasmos_app_verify_result(&g_verify, msg, &d);
    wasmos_app_verify_release(&g_verify);
    verify_record(status, &d);
    g_verify_at++;
    verify_next();
}

/* Whether entry `i` is the first of its package: only that one is asked
 * about, and the answer is copied to the others (verify_record). */
static int first_of_package(uint32_t i) {
    for (uint32_t j = 0; j < i; ++j)
        if (strcmp(g_pass.items[j].path, g_pass.items[i].path) == 0)
            return 0;
    return 1;
}

/* Ask about the next package not yet verified; end the pass after the last.
 * A package whose request cannot be sent stays unchecked, and the next is
 * asked about. */
static void verify_next(void) {
    for (;; g_verify_at++) {
        while (g_verify_at < g_pass.count && !first_of_package(g_verify_at))
            g_verify_at++;
        if (g_verify_at >= g_pass.count) {
            pass_end(WASMOS_ERR_NONE);
            return;
        }
        int32_t a0, a1, a2, request = 0;
        int32_t rc =
            wasmos_app_verify_prepare(&g_verify, g_proc_endpoint, g_pass.items[g_verify_at].path);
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
    g_verify_at = 0;
    verify_next();
}

static void pass_start(void) {
    char env[128]; /* a kenv value is at most 128 bytes (doc 24) */
    char path[sizeof(env) + sizeof(APPREG_USER_APPS) + 1];
    static const char key[] = "APP_PATH";
    const int32_t n = wasmos_env_get(key, (int32_t)sizeof(key) - 1, env, (int32_t)sizeof(env));
    (void)snprintf(path,
                   sizeof(path),
                   "%s:%s",
                   n > 0 && n < (int32_t)sizeof(env) ? env : APPREG_DEFAULT_PATH,
                   APPREG_USER_APPS);
    /* Running before the scan starts: it may end, and call pass_end, before
     * app_scan_start returns. */
    g_pass_running = 1;
    poll_update();
    const int32_t fs = wasmos_fs_endpoint();
    const int32_t rc =
        fs < 0 ? WASMOS_PEER_GONE
               : app_scan_start(
                     g_scan, &g_loop, g_endpoint, fs, APP_SCAN_APPS, path, NULL, on_scanned, NULL);
    if (rc != WASMOS_ERR_NONE)
        pass_end(rc);
}

/* ---- requests ------------------------------------------------------------------ */

/* Read and check a LIST descriptor: the buffer must be lent READ|WRITE by the
 * requester, and the descriptor and its result region lie inside the region. */
static int32_t list_parse(const wasmos_ipc_message_t* msg, wasmos_appreg_request_t* d) {
    const int32_t owner = wasmos_ipc_endpoint_owner(msg->source);
    if (msg->arg1 < 0 || msg->arg2 < (int32_t)sizeof(*d) ||
        (int64_t)msg->arg1 + msg->arg2 > INT32_MAX || owner <= 0 ||
        wasmos_xfer_buffer_lent_by(
            msg->arg0, owner, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) != 0 ||
        wasmos_xfer_buffer_read(msg->arg0, d, (int32_t)sizeof(*d), msg->arg1) != 0 ||
        d->version != WASMOS_APPREG_VERSION || d->bytes != sizeof(*d) ||
        d->result_off > (uint32_t)msg->arg2 || d->result_cap > (uint32_t)msg->arg2 - d->result_off)
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    return WASMOS_ERR_NONE;
}

static uint32_t pad4(uint32_t n) {
    return (n + 3u) & ~3u;
}

/* Bytes of entry `e`'s record, 0 when a string does not fit its length field. */
static uint32_t record_bytes(const app_entry_t* e) {
    const size_t name = strlen(e->name), category = strlen(e->category), path = strlen(e->path);
    if (name > 0xFFFFu || category > 0xFFFFu || path > 0xFFFFu || e->args_len > 0xFFFFu)
        return 0;
    const uint32_t n =
        pad4((uint32_t)(sizeof(wasmos_appreg_entry_t) + name + category + path + e->args_len));
    return n > 0xFFFFu ? 0 : n;
}

/* Write entry `e`'s record of `bytes` bytes at `at` of the request's buffer. */
static int32_t record_write(const wasmos_ipc_message_t* msg, uint32_t at, const app_entry_t* e,
                            uint32_t bytes) {
    uint8_t* rec = (uint8_t*)calloc(1, bytes);
    if (!rec)
        return WASMOS_NOMEM;
    wasmos_appreg_entry_t h;
    memset(&h, 0, sizeof(h));
    h.bytes = (uint16_t)bytes;
    h.trust = e->trust;
    h.flags = e->trust_flags;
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
    const int32_t rc = wasmos_xfer_buffer_write(msg->arg0, rec, (int32_t)bytes, (int32_t)at);
    free(rec);
    return rc == 0 ? WASMOS_ERR_NONE : WASMOS_ERR_APPREG_BAD_REQUEST;
}

static void on_list(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    wasmos_appreg_request_t d;
    memset(&d, 0, sizeof(d));
    int32_t rc = list_parse(msg, &d);
    if (rc == WASMOS_ERR_NONE && g_generation == 0)
        rc = WASMOS_ERR_APPREG_NOT_READY;
    if (rc == WASMOS_ERR_NONE) {
        d.generation = g_generation;
        if (wasmos_xfer_buffer_write(msg->arg0, &d, (int32_t)sizeof(d), msg->arg1) != 0)
            rc = WASMOS_ERR_APPREG_BAD_REQUEST;
    }
    uint32_t at = 0, entries = 0, cursor = d.cursor;
    for (; rc == WASMOS_ERR_NONE && cursor < g_listing.count; ++cursor) {
        const app_entry_t* e = &g_listing.items[cursor];
        const uint32_t bytes = record_bytes(e);
        if (bytes == 0)
            continue; /* a string longer than a record can say: not listed */
        if (bytes > d.result_cap - at)
            break;
        rc = record_write(msg, (uint32_t)msg->arg1 + d.result_off + at, e, bytes);
        at += bytes;
        entries++;
    }
    if (rc == WASMOS_ERR_NONE && entries == 0 && cursor < g_listing.count)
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
          cursor < g_listing.count ? (int32_t)cursor : 0);
}

static void on_refresh(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    const int32_t rc = waiter_add(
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
        const int32_t rc = waiter_add(g_pass_running ? &g_next_pass : &g_this_pass,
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
    if (g_endpoint < 0 || !g_scan || !g_job) {
        printf("[appreg] cannot start: no endpoint or memory\n");
        return g_endpoint < 0 ? g_endpoint : WASMOS_NOMEM;
    }
    wasmos_sys_event_loop_init(&g_loop, g_endpoint, 0x6000);
    if (wasmos_sys_event_register(&g_loop, APPREG_IPC_LIST_REQ, on_list, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_REFRESH_REQ, on_refresh, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_INSTALL_REQ, on_change, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_REMOVE_REQ, on_change, NULL) != 0) {
        printf("[appreg] cannot start: handler table full\n");
        return WASMOS_NOMEM;
    }
    const int32_t rc = register_start();
    if (rc != WASMOS_ERR_NONE) {
        printf("[appreg] cannot register: %d\n", (int)rc);
        return rc;
    }
    pass_start();
    for (;;) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 16);
        const int32_t now = wasmos_sched_ticks();
        appreg_job_tick(g_job, now, APPREG_STALL_TICKS);
        if (g_pass_running) {
            app_scan_tick(g_scan, now, APPREG_STALL_TICKS);
            verify_tick(now);
        } else if (g_retry_at != 0 && now - g_retry_at >= 0) {
            g_retry_at = 0;
            pass_start();
        }
    }
}

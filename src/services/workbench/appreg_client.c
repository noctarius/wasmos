/* appreg_client.c - see appreg_client.h. */
#include "appreg_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

/* The client's buffer: the descriptor, then the records. A record carries at
 * most WASMOS_APPREG_ICON_MAX bytes of icon, so each fits with room for its
 * strings. */
#define CLIENT_BUFFER (WASMOS_APPREG_ICON_MAX * 2u)
#define CLIENT_RESULT_OFF ((uint32_t)sizeof(wasmos_appreg_request_t))

static wasmos_sys_event_loop_t* g_loop;
static int32_t g_reply_endpoint = -1;
static appreg_client_listing_fn g_on_listing;
static void* g_user;
static wasmos_sys_svc_watch_t g_watch;
static int g_started;

static int32_t g_registry = -1; /* the bound endpoint, -1 before and once gone */
static uint32_t g_instance;     /* registries bound so far */
static int32_t g_buffer = -1;   /* lent to g_registry */
static int g_listing;           /* a LIST is in flight */
static int g_list_again;        /* list again once the one in flight is done */
/* The intents in flight to g_registry, 0 for none: cancelled when it ends or
 * its name is bound anew, so no slot of the loop is held by a dead peer and no
 * answer of the instance before is read into this one's state. */
static int32_t g_list_id;
static int32_t g_watch_id;
/* Set when following the registry (the buffer, its loan and the WATCH) or a
 * listing failed: appreg_client_tick tries again once RETRY_TICKS have passed
 * since g_failed_at, as no CHANGED may ever come to start it. */
static int g_follow_failed;
static int g_list_failed;
static int32_t g_failed_at;
#define RETRY_TICKS (2 * WASMOS_SCHED_TICK_HZ)
static uint32_t g_cursor;
static uint32_t g_generation; /* of the parts read so far; 0 before the first */
static app_catalog_t g_reading;

static void list_send(void);
static void opener_drop(void);
static void describe_drop(void);

static void reading_reset(void) {
    app_catalog_clear(&g_reading);
    g_cursor = 0;
    g_generation = 0;
}

/* The listing in flight ended: start the next one when one is wanted. */
static void list_over(void) {
    g_listing = 0;
    g_list_id = 0;
    reading_reset();
    if (g_list_again) {
        g_list_again = 0;
        list_send();
    }
}

static void list_failed(void) {
    g_list_failed = 1;
    g_failed_at = wasmos_sched_ticks();
}

static void on_list(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_list_id = 0;
    if (msg->type != APPREG_IPC_RESP) {
        /* NOT_READY before the registry's first pass, which announces itself
         * with a CHANGED; any other failure is tried again on the timer. */
        if (msg->arg0 != WASMOS_ERR_APPREG_NOT_READY) {
            printf("[workbench] registry listing failed: %d\n", (int)msg->arg0);
            list_failed();
        }
        list_over();
        return;
    }
    wasmos_appreg_request_t d;
    const uint32_t bytes = (uint32_t)msg->arg2;
    uint8_t* data = NULL;
    int32_t rc = WASMOS_ERR_NONE;
    if (msg->arg2 < 0 || bytes > CLIENT_BUFFER - CLIENT_RESULT_OFF ||
        wasmos_xfer_buffer_read(g_buffer, &d, (int32_t)sizeof(d), 0) != 0)
        rc = WASMOS_INVAL;
    if (rc == WASMOS_ERR_NONE && g_generation != 0 && d.generation != g_generation) {
        /* The listing changed between two parts: read it again whole. */
        reading_reset();
        list_send();
        return;
    }
    if (rc == WASMOS_ERR_NONE && bytes > 0) {
        data = (uint8_t*)malloc(bytes);
        if (!data)
            rc = WASMOS_NOMEM;
        else if (wasmos_xfer_buffer_read(
                     g_buffer, data, (int32_t)bytes, (int32_t)CLIENT_RESULT_OFF) != 0)
            rc = WASMOS_INVAL;
    }
    for (uint32_t i = 0, at = 0; rc == WASMOS_ERR_NONE && i < (uint32_t)msg->arg1; ++i) {
        uint32_t used = 0;
        rc = app_catalog_add_record(&g_reading, data + at, bytes - at, &used);
        at += used;
    }
    free(data);
    if (rc != WASMOS_ERR_NONE) {
        printf("[workbench] registry listing unreadable: %d\n", (int)rc);
        list_failed();
        list_over();
        return;
    }
    g_generation = d.generation;
    g_cursor = (uint32_t)msg->arg3;
    if (g_cursor != 0) {
        list_send();
        return;
    }
    app_catalog_t done = g_reading;
    const uint32_t generation = g_generation;
    memset(&g_reading, 0, sizeof(g_reading));
    list_over();
    g_on_listing(g_user, &done, generation);
}

/* Send the LIST for the next part, or note that one is wanted while a LIST is
 * already in flight. */
static void list_send(void) {
    if (g_registry < 0 || g_buffer < 0)
        return;
    wasmos_appreg_request_t d;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_APPREG_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.cursor = g_cursor;
    d.result_off = CLIENT_RESULT_OFF;
    d.result_cap = CLIENT_BUFFER - CLIENT_RESULT_OFF;
    if (wasmos_xfer_buffer_write(g_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_sys_intent_send(g_loop,
                               g_registry,
                               g_reply_endpoint,
                               APPREG_IPC_LIST_REQ,
                               g_buffer,
                               0,
                               (int32_t)CLIENT_BUFFER,
                               0,
                               on_list,
                               NULL,
                               &g_list_id) != 0) {
        list_failed();
        list_over();
        return;
    }
    g_listing = 1;
    g_list_failed = 0;
}

/* List from the start, now or once the listing in flight is done. */
static void list_start(void) {
    if (g_listing) {
        g_list_again = 1;
        return;
    }
    reading_reset();
    list_send();
}

static void on_changed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->source == g_registry)
        list_start();
}

static void on_watching(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_watch_id = 0;
    if (msg->type != APPREG_IPC_RESP) {
        printf("[workbench] registry watch failed: %d\n", (int)msg->arg0);
        g_follow_failed = 1;
        g_failed_at = wasmos_sched_ticks();
        return;
    }
    if (msg->arg1 != 0)
        list_start(); /* else the first pass's CHANGED starts it */
}

/* Forget everything held for the registry bound before: cancel the intents in
 * flight to it, release the buffers lent to it (which revokes the loans) and
 * end an opener question with WASMOS_PEER_GONE. */
static void drop_registry(void) {
    if (g_list_id != 0)
        wasmos_sys_intent_cancel(g_loop, g_list_id);
    if (g_watch_id != 0)
        wasmos_sys_intent_cancel(g_loop, g_watch_id);
    g_list_id = 0;
    g_watch_id = 0;
    if (g_buffer >= 0)
        (void)wasmos_xfer_buffer_release(g_buffer);
    g_buffer = -1;
    g_listing = 0;
    g_list_again = 0;
    g_list_failed = 0;
    g_follow_failed = 0;
    reading_reset();
    opener_drop();
    g_registry = -1;
    describe_drop(); /* after: its answer may ask again, and finds no registry */
}

/* Lend g_registry a buffer and WATCH it; the WATCH's answer starts the first
 * listing. A failure is tried again on the timer. */
static void follow(void) {
    g_buffer = wasmos_xfer_buffer_acquire((int32_t)CLIENT_BUFFER);
    if (g_buffer < 0 ||
        wasmos_xfer_buffer_borrow(
            g_registry, g_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0 ||
        wasmos_sys_intent_send(g_loop,
                               g_registry,
                               g_reply_endpoint,
                               APPREG_IPC_WATCH_REQ,
                               0,
                               0,
                               0,
                               0,
                               on_watching,
                               NULL,
                               &g_watch_id) != 0) {
        printf("[workbench] cannot follow the registry\n");
        if (g_buffer >= 0)
            (void)wasmos_xfer_buffer_release(g_buffer);
        g_buffer = -1;
        g_watch_id = 0;
        g_follow_failed = 1;
        g_failed_at = wasmos_sched_ticks();
        return;
    }
    g_follow_failed = 0;
}

/* The registry's name was bound to `endpoint`: forget the instance before,
 * hear of this one's end (appreg_client_hangup), and follow it. */
static void on_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    drop_registry();
    g_registry = endpoint;
    g_instance++;
    (void)wasmos_ipc_peer_await(g_reply_endpoint, endpoint);
    follow();
}

int appreg_client_hangup(int32_t endpoint) {
    if (g_registry < 0 || endpoint != g_registry)
        return 0;
    drop_registry();
    /* Endpoint ids are reused: a restarted registry may come back on this one. */
    wasmos_sys_svc_watch_forget(&g_watch);
    return 1;
}

void appreg_client_tick(int32_t now) {
    if (g_registry < 0 || (!g_follow_failed && !g_list_failed) || now - g_failed_at < RETRY_TICKS)
        return;
    if (g_follow_failed) {
        if (g_buffer >= 0)
            (void)wasmos_xfer_buffer_release(g_buffer);
        g_buffer = -1;
        follow();
    } else {
        g_list_failed = 0;
        list_start();
    }
}

int32_t appreg_client_start(wasmos_sys_event_loop_t* loop, wasmos_sys_svc_watch_set_t* set,
                            int32_t reply_endpoint, appreg_client_listing_fn on_listing,
                            void* user) {
    if (g_started)
        return WASMOS_AGAIN;
    g_loop = loop;
    g_reply_endpoint = reply_endpoint;
    g_on_listing = on_listing;
    g_user = user;
    if (wasmos_sys_event_register(loop, APPREG_IPC_CHANGED, on_changed, NULL) != 0)
        return WASMOS_NOMEM;
    memset(&g_watch, 0, sizeof(g_watch));
    const int32_t rc =
        wasmos_sys_svc_watch_start(set, &g_watch, WASMOS_APPREG_NAME, 0, on_bound, NULL, NULL);
    if (rc != 0)
        return rc == -1 ? WASMOS_INVAL : rc;
    g_started = 1;
    return WASMOS_ERR_NONE;
}

/* The opener question in flight: its buffer and whom to tell. */
#define OPENER_RESULT_CAP 4096u
static int32_t g_opener_buffer = -1;
static int32_t g_opener_id; /* the OPENERS intent, 0 for none */
static appreg_client_opener_fn g_opener_done;
static void* g_opener_user;

static void opener_end(int32_t status, const char* app) {
    const appreg_client_opener_fn done = g_opener_done;
    void* user = g_opener_user;
    (void)wasmos_xfer_buffer_release(g_opener_buffer);
    g_opener_buffer = -1;
    g_opener_id = 0;
    g_opener_done = NULL;
    done(user, status, app);
}

/* The registry ended or was bound anew: an opener question in flight is
 * answered by nobody now. */
static void opener_drop(void) {
    if (g_opener_buffer < 0)
        return;
    if (g_opener_id != 0)
        wasmos_sys_intent_cancel(g_loop, g_opener_id);
    opener_end(WASMOS_PEER_GONE, NULL);
}

static void on_opener(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_opener_id = 0;
    if (msg->type != APPREG_IPC_RESP) {
        opener_end(msg->arg0 < 0 ? msg->arg0 : WASMOS_PEER_GONE, NULL);
        return;
    }
    if (msg->arg1 <= 0) {
        opener_end(WASMOS_ERR_APPREG_NOT_INSTALLED, NULL);
        return;
    }
    wasmos_appreg_request_t d;
    wasmos_appreg_opener_t o;
    char path[SPAWN_WATCH_PATH_MAX + 1];
    if (wasmos_xfer_buffer_read(g_opener_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        msg->arg2 < (int32_t)sizeof(o) ||
        wasmos_xfer_buffer_read(g_opener_buffer, &o, (int32_t)sizeof(o), (int32_t)d.result_off) !=
            0 ||
        o.path_len == 0 || o.path_len > SPAWN_WATCH_PATH_MAX ||
        o.bytes < sizeof(o) + (uint32_t)o.name_len + o.path_len || o.bytes > (uint32_t)msg->arg2 ||
        wasmos_xfer_buffer_read(g_opener_buffer,
                                path,
                                (int32_t)o.path_len,
                                (int32_t)(d.result_off + sizeof(o) + o.name_len)) != 0) {
        opener_end(WASMOS_INVAL, NULL);
        return;
    }
    path[o.path_len] = '\0';
    opener_end(WASMOS_ERR_NONE, path);
}

int32_t appreg_client_first_opener(const char* name, appreg_client_opener_fn done, void* user) {
    const size_t len = strlen(name);
    if (g_opener_buffer >= 0)
        return WASMOS_AGAIN;
    if (g_registry < 0)
        return WASMOS_PEER_GONE;
    if (len == 0 || len > SPAWN_WATCH_PATH_MAX)
        return WASMOS_INVAL;
    wasmos_appreg_request_t d;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_APPREG_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = (uint32_t)len;
    d.result_off = (uint32_t)sizeof(d) + SPAWN_WATCH_PATH_MAX + 1u;
    d.result_cap = OPENER_RESULT_CAP;
    const int32_t size = (int32_t)(d.result_off + d.result_cap);
    g_opener_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_opener_buffer < 0) {
        g_opener_buffer = -1;
        return WASMOS_NOMEM;
    }
    if (wasmos_xfer_buffer_write(g_opener_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(g_opener_buffer, name, (int32_t)len, (int32_t)d.name_off) != 0 ||
        wasmos_xfer_buffer_borrow(g_registry,
                                  g_opener_buffer,
                                  WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0 ||
        wasmos_sys_intent_send(g_loop,
                               g_registry,
                               g_reply_endpoint,
                               APPREG_IPC_OPENERS_REQ,
                               g_opener_buffer,
                               0,
                               size,
                               0,
                               on_opener,
                               NULL,
                               &g_opener_id) != 0) {
        (void)wasmos_xfer_buffer_release(g_opener_buffer);
        g_opener_buffer = -1;
        return WASMOS_PEER_GONE;
    }
    g_opener_done = done;
    g_opener_user = user;
    return WASMOS_ERR_NONE;
}

int32_t appreg_client_endpoint(void) {
    return g_registry;
}

uint32_t appreg_client_instance(void) {
    return g_instance;
}

/* The describe in flight: its buffer, the path asked about and whom to tell.
 * The answer room holds a record, its path, a name of up to
 * DESCRIBE_NAME_ROOM bytes and an icon; a longer name is answered NO_ROOM. */
#define DESCRIBE_NAME_ROOM 4096u
#define DESCRIBE_PATH_ROOM (SPAWN_WATCH_PATH_MAX + 1u)
#define DESCRIBE_RESULT_CAP                                                                        \
    ((uint32_t)sizeof(wasmos_appreg_entry_t) + DESCRIBE_PATH_ROOM + DESCRIBE_NAME_ROOM +           \
     WASMOS_APPREG_ICON_MAX)
static int32_t g_describe_buffer = -1;
static int32_t g_describe_id; /* the DESCRIBE intent, 0 for none */
static char g_describe_path[DESCRIBE_PATH_ROOM];
static appreg_client_described_fn g_describe_done;
static void* g_describe_user;

static void describe_end(int32_t status, uint8_t trust, uint8_t flags, const char* name) {
    const appreg_client_described_fn done = g_describe_done;
    void* user = g_describe_user;
    char path[DESCRIBE_PATH_ROOM];
    memcpy(path, g_describe_path, sizeof(path));
    (void)wasmos_xfer_buffer_release(g_describe_buffer);
    g_describe_buffer = -1;
    g_describe_id = 0;
    g_describe_done = NULL;
    done(user, path, status, trust, flags, name);
}

/* The registry ended or was bound anew: a describe in flight is answered by
 * nobody now. */
static void describe_drop(void) {
    if (g_describe_buffer < 0)
        return;
    if (g_describe_id != 0)
        wasmos_sys_intent_cancel(g_loop, g_describe_id);
    describe_end(WASMOS_PEER_GONE, 0, 0, NULL);
}

static void on_described(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_describe_id = 0;
    if (msg->type == APPREG_IPC_ERROR) {
        describe_end(msg->arg0 < 0 ? msg->arg0 : WASMOS_INVAL, 0, 0, NULL);
        return;
    }
    if (msg->type != APPREG_IPC_RESP) {
        describe_end(WASMOS_PEER_GONE, 0, 0, NULL);
        return;
    }
    const int32_t at = (int32_t)(sizeof(wasmos_appreg_request_t) + DESCRIBE_PATH_ROOM);
    wasmos_appreg_entry_t h;
    char* name = NULL;
    const int ok = msg->arg1 == 1 && msg->arg2 >= (int32_t)sizeof(h) &&
                   msg->arg2 <= (int32_t)DESCRIBE_RESULT_CAP &&
                   wasmos_xfer_buffer_read(g_describe_buffer, &h, (int32_t)sizeof(h), at) == 0 &&
                   h.bytes <= (uint32_t)msg->arg2 && h.name_len > 0 &&
                   h.bytes >= sizeof(h) + (uint32_t)h.name_len;
    int32_t status = ok ? WASMOS_ERR_NONE : WASMOS_INVAL;
    if (ok) {
        name = (char*)malloc((size_t)h.name_len + 1u);
        if (!name)
            status = WASMOS_NOMEM;
        else if (wasmos_xfer_buffer_read(
                     g_describe_buffer, name, (int32_t)h.name_len, at + (int32_t)sizeof(h)) != 0)
            status = WASMOS_INVAL;
    }
    if (status == WASMOS_ERR_NONE) {
        name[h.name_len] = '\0';
        describe_end(WASMOS_ERR_NONE, h.trust, h.flags, name);
    } else {
        describe_end(status, 0, 0, NULL);
    }
    free(name);
}

int32_t appreg_client_describe(const char* path, appreg_client_described_fn done, void* user) {
    const size_t len = strlen(path);
    if (g_describe_buffer >= 0)
        return WASMOS_AGAIN;
    if (g_registry < 0)
        return WASMOS_PEER_GONE;
    if (len == 0 || len > SPAWN_WATCH_PATH_MAX)
        return WASMOS_INVAL;
    wasmos_appreg_request_t d;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_APPREG_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = (uint32_t)len;
    d.result_off = (uint32_t)sizeof(d) + DESCRIBE_PATH_ROOM;
    d.result_cap = DESCRIBE_RESULT_CAP;
    const int32_t size = (int32_t)(d.result_off + d.result_cap);
    g_describe_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_describe_buffer < 0) {
        g_describe_buffer = -1;
        return WASMOS_NOMEM;
    }
    if (wasmos_xfer_buffer_write(g_describe_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(g_describe_buffer, path, (int32_t)len, (int32_t)d.name_off) != 0 ||
        wasmos_xfer_buffer_borrow(g_registry,
                                  g_describe_buffer,
                                  WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0 ||
        wasmos_sys_intent_send(g_loop,
                               g_registry,
                               g_reply_endpoint,
                               APPREG_IPC_DESCRIBE_REQ,
                               g_describe_buffer,
                               0,
                               size,
                               0,
                               on_described,
                               NULL,
                               &g_describe_id) != 0) {
        (void)wasmos_xfer_buffer_release(g_describe_buffer);
        g_describe_buffer = -1;
        g_describe_id = 0;
        return WASMOS_PEER_GONE;
    }
    memcpy(g_describe_path, path, len + 1u);
    g_describe_done = done;
    g_describe_user = user;
    return WASMOS_ERR_NONE;
}

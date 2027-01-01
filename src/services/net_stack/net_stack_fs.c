/* net_stack_fs.c - net-stack's file reads on its fs channel; contract in
 * net_stack_fs.h. */
#include "net_stack_fs.h"

#include "stdlib.h"

static uint32_t net_stack_fs_ticks(const net_stack_fs_t* fs) {
    return fs->api->sched_ticks != NULL ? fs->api->sched_ticks() : 0u;
}

static void net_stack_fs_log(const net_stack_fs_t* fs, const char* msg, int len) {
    if (fs->api->console_write != NULL) {
        fs->api->console_write(msg, len);
    }
}

/* A failed attempt of a loader: counted, and the next one is due after
 * `retry_ticks`; at `max`, or at once with `give_up`, the loader gives up
 * (`loaded` set) and `give_up_msg` is logged. */
static void net_stack_loader_retry(net_stack_fs_t* fs, uint32_t* attempts, uint32_t* next_tick,
                                   uint8_t* loaded, uint32_t max, uint32_t retry_ticks, int give_up,
                                   const char* give_up_msg, int give_up_len) {
    (*attempts)++;
    *next_tick = net_stack_fs_ticks(fs) + retry_ticks;
    if (*attempts < max && !give_up) {
        return;
    }
    *loaded = 1u;
    net_stack_fs_log(fs, give_up_msg, give_up_len);
}

/* A request that ended because fs-manager is gone (it ended, or the channel
 * closed with it): its endpoint is looked up again before the next attempt,
 * which the loaders' attempt counts bound. Any other code (the file not there
 * yet among them) leaves the endpoint as it is. */
static void net_stack_fs_status(net_stack_fs_t* fs, int32_t status) {
    if (status == WASMOS_PEER_GONE || status == WASMOS_ERR_CHAN_CLOSED) {
        fs->endpoint = 0;
    }
}

/* `give_up`: the loader cannot succeed (no channel client) and stops now. */
static void net_stack_ifcfg_failed(net_stack_fs_t* fs, int give_up) {
    static const char msg[] = "[net-stack] no interface config\n";
    net_stack_loader_retry(fs,
                           &fs->ifcfg_attempts,
                           &fs->ifcfg_next_tick,
                           &fs->ifcfg_loaded,
                           NET_STACK_IFCFG_MAX_ATTEMPTS,
                           NET_STACK_IFCFG_RETRY_TICKS,
                           give_up,
                           msg,
                           (int)(sizeof(msg) - 1));
}

static void net_stack_ca_failed(net_stack_fs_t* fs, int give_up) {
    static const char msg[] = "[net-stack] tls: no CA trust store\n";
    /* Giving up hands no bundle over: TLS opens fail (no fall back to
     * no-verify). */
    net_stack_loader_retry(fs,
                           &fs->ca_attempts,
                           &fs->ca_next_tick,
                           &fs->ca_loaded,
                           NET_STACK_CA_MAX_ATTEMPTS,
                           NET_STACK_CA_RETRY_TICKS,
                           give_up,
                           msg,
                           (int)(sizeof(msg) - 1));
}

/* fs-manager's endpoint ("fs.vfs", then the legacy "fs"), looked up for the
 * interfaces loader, or for the CA loader once the interfaces loader is done
 * and will look up no more. Both names unanswered cost the asking loader an
 * attempt. */
void net_stack_fs_lookup_done(net_stack_fs_t* fs, uint32_t loader, int found, uint32_t endpoint) {
    fs->lookup_pending = 0u;
    if (found) {
        fs->endpoint = (int32_t)endpoint; /* read starts on the next tick */
        return;
    }
    if (fs->lookup_stage == 0u) {
        fs->lookup_stage = 1u; /* fall back to legacy "fs" name */
        if (loader != NET_STACK_LOADER_CA) {
            fs->ifcfg_next_tick = net_stack_fs_ticks(fs) + NET_STACK_IFCFG_RETRY_TICKS;
        } else {
            fs->ca_next_tick = net_stack_fs_ticks(fs) + NET_STACK_CA_RETRY_TICKS;
        }
        return;
    }
    fs->lookup_stage = 0u;
    if (loader == NET_STACK_LOADER_CA) {
        net_stack_ca_failed(fs, 0);
        return;
    }
    static const char msg[] = "[net-stack] no interface config (fs unavailable)\n";
    net_stack_loader_retry(fs,
                           &fs->ifcfg_attempts,
                           &fs->ifcfg_next_tick,
                           &fs->ifcfg_loaded,
                           NET_STACK_IFCFG_MAX_ATTEMPTS,
                           NET_STACK_IFCFG_RETRY_TICKS,
                           0,
                           msg,
                           (int)(sizeof(msg) - 1));
}

/* Look fs-manager up for `loader`. A lookup the hook could not send costs no
 * attempt; the loader asks again after its retry interval. */
static void net_stack_fs_lookup(net_stack_fs_t* fs, uint32_t loader) {
    const char* name = fs->lookup_stage == 0u ? "fs.vfs" : "fs";
    uint32_t name_len = fs->lookup_stage == 0u ? 6u : 2u;
    if (fs->hooks.lookup(fs->hooks.user, name, name_len, loader) == 0) {
        fs->lookup_pending = 1u;
    } else if (loader == NET_STACK_LOADER_CA) {
        fs->ca_next_tick = net_stack_fs_ticks(fs) + NET_STACK_CA_RETRY_TICKS;
    } else {
        fs->ifcfg_next_tick = net_stack_fs_ticks(fs) + NET_STACK_IFCFG_RETRY_TICKS;
    }
}

/* The service's end arrives on the hangup endpoint as a WASMOS_IPC_HANGUP
 * naming its endpoint in arg0; the client core ends every request of a
 * channel to it (wasmos/chan.h, wasmos_sys_chan_client_on_message). The end
 * of fs-manager's endpoint also drops it from `endpoint`, so the next attempt
 * looks fs-manager up rather than opening to the dead endpoint. */
void net_stack_fs_on_hangup(net_stack_fs_t* fs, const nd_ipc_message_t* msg) {
    if (!fs->client_ready || msg == NULL) {
        return;
    }
    if (msg->type == WASMOS_IPC_HANGUP && fs->endpoint != 0 &&
        msg->arg0 == (uint32_t)fs->endpoint) {
        fs->endpoint = 0;
    }
    const wasmos_sys_chan_msg_t m = {.type = msg->type,
                                     .source = msg->source,
                                     .arg0 = msg->arg0,
                                     .arg1 = msg->arg1,
                                     .arg2 = msg->arg2,
                                     .arg3 = msg->arg3};
    (void)wasmos_sys_chan_client_on_message(&fs->client, &m);
}

static void net_stack_fs_opened(void* user, int32_t status) {
    net_stack_fs_t* fs = (net_stack_fs_t*)user;
    const uint8_t waiters = fs->open_waiters;
    fs->chan_opening = 0u;
    fs->open_waiters = 0u;
    if (status == 0) {
        return;
    }
    /* A refused open names an endpoint that may have gone with an ended
     * fs-manager, whatever the code: it is looked up again. Each loader that
     * was waiting for this open has lost an attempt; one in its backoff has
     * not. */
    fs->endpoint = 0;
    if ((waiters & NET_STACK_LOADER_IFCFG) != 0u && !fs->ifcfg_loaded) {
        net_stack_ifcfg_failed(fs, 0);
    }
    if ((waiters & NET_STACK_LOADER_CA) != 0u && !fs->ca_loaded) {
        net_stack_ca_failed(fs, 0);
    }
}

/* Whether the fs channel is open for `loader` (a due NET_STACK_LOADER_*),
 * opening it to `endpoint` when it is not: a record never opened, or one
 * CLOSED with nothing of its requests outstanding (no loader pending, nothing
 * admitted, no slice held), is opened afresh, and the answer comes from a
 * later poll. A loader that finds the channel opening, or starts the open,
 * waits for it, and a refused open costs each waiting loader an attempt. An
 * open channel serves whatever endpoint was looked up since: the endpoint is
 * looked up again only after the channel's fs-manager ended, which closes the
 * channel. The loaders give up before they ask without a client core. */
static int net_stack_fs_chan_ready(net_stack_fs_t* fs, uint8_t loader) {
    if (!fs->client_ready || fs->endpoint == 0) {
        return 0;
    }
    if (fs->chan_opening) {
        fs->open_waiters |= loader;
        return 0;
    }
    if (fs->chan.state == WASMOS_SYS_CHAN_OPEN) {
        return 1;
    }
    if (fs->chan.state != 0u &&
        (fs->chan.state != WASMOS_SYS_CHAN_CLOSED || fs->chan.admitted || fs->chan.done_slices ||
         fs->ifcfg_read_pending || fs->ca_read_pending)) {
        return 0;
    }
    const wasmos_sys_chan_params_t params = {.cq_entries = NET_STACK_FS_CHAN_CQ_ENTRIES,
                                             .result_bytes = NET_STACK_FS_CHAN_RESULT_BYTES};
    __builtin_memset(&fs->chan, 0, sizeof(fs->chan));
    fs->chan_opening = 1u;
    fs->open_waiters = loader;
    int32_t rc = wasmos_sys_chan_open_cb(&fs->client,
                                         &fs->chan,
                                         (uint32_t)fs->endpoint,
                                         CHAN_PROTOCOL_FS,
                                         &params,
                                         NET_STACK_FS_OPEN_TIMEOUT_MS,
                                         net_stack_fs_opened,
                                         fs);
    if (rc != 0) {
        net_stack_fs_opened(fs, rc);
    }
    return 0;
}

/* The READ_PATH request record for `path` (doc 33, "Request payloads"):
 * wasmos_fs_path_req_t and the path. Returns its length, 0 when it does not
 * fit `cap`. */
static uint32_t net_stack_path_req(uint8_t* out, uint32_t cap, const char* path,
                                   uint32_t path_len) {
    const wasmos_fs_path_req_t head = {
        .path_len = path_len, .flags = 0u, .second_len = 0u, .opener_context = 0u};
    if (sizeof(head) + path_len > cap) {
        return 0u;
    }
    __builtin_memcpy(out, &head, sizeof(head));
    __builtin_memcpy(out + sizeof(head), path, path_len);
    return (uint32_t)sizeof(head) + path_len;
}

/* The interfaces file's READ_PATH ended: its bytes are in a slice of the
 * channel's result buffer, given back once parsed. A file read is applied or
 * found invalid, and either way the loader is done; a failure (the file not
 * there yet, /wasmos not mounted yet, fs-manager gone) is retried a bounded
 * number of times. */
static void net_stack_ifcfg_read_done(void* user, wasmos_sys_chan_op_t* op) {
    net_stack_fs_t* fs = (net_stack_fs_t*)user;
    fs->ifcfg_read_pending = 0u;
    if (op->status == 0) {
        static const uint8_t empty[1] = {0u};
        uint32_t n = op->result_length;
        net_ifcfg_t cfg;
        if (n >= NET_STACK_IFCFG_CAP)
            n = NET_STACK_IFCFG_CAP - 1u;
        if (net_ifcfg_parse((const char*)(op->result != NULL ? op->result : empty), n, &cfg)) {
            fs->hooks.apply_ifcfg(fs->hooks.user, &cfg);
        } else {
            static const char msg[] = "[net-stack] interface config invalid\n";
            net_stack_fs_log(fs, msg, (int)(sizeof(msg) - 1));
        }
        fs->ifcfg_loaded = 1u; /* strict: stop retrying once the file was read */
    } else {
        net_stack_fs_status(fs, op->status);
        net_stack_ifcfg_failed(fs, 0);
    }
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(&fs->chan, op);
    }
}

static void net_stack_try_load_ifcfg(net_stack_fs_t* fs) {
    uint32_t now;
    if (!fs->ifcfg_kicked || fs->ifcfg_loaded || fs->ifcfg_read_pending) {
        return;
    }
    if (!fs->client_ready) {
        net_stack_ifcfg_failed(fs, 1); /* no channel can carry the read */
        return;
    }
    if (fs->lookup_pending) {
        return;
    }
    now = net_stack_fs_ticks(fs);
    if (fs->api->sched_ticks != NULL && (int32_t)(now - fs->ifcfg_next_tick) < 0) {
        return;
    }
    if (fs->endpoint == 0) {
        net_stack_fs_lookup(fs, NET_STACK_LOADER_IFCFG);
        return;
    }
    if (!net_stack_fs_chan_ready(fs, NET_STACK_LOADER_IFCFG)) {
        return;
    }
    static const char path[] = NET_STACK_IFCFG_PATH;
    uint8_t req[sizeof(wasmos_fs_path_req_t) + sizeof(path)];
    uint32_t len =
        net_stack_path_req(req, (uint32_t)sizeof(req), path, (uint32_t)(sizeof(path) - 1u));
    /* Pending before the submit: the callback never runs inside it, and a
     * refusal clears it again. */
    fs->ifcfg_read_pending = 1u;
    if (wasmos_sys_chan_submit_cb(&fs->chan,
                                  NULL,
                                  FS_IPC_READ_PATH_REQ,
                                  req,
                                  len,
                                  NET_STACK_IFCFG_CAP,
                                  0,
                                  0u,
                                  net_stack_ifcfg_read_done,
                                  fs) != 0) {
        fs->ifcfg_read_pending = 0u;
        net_stack_ifcfg_failed(fs, 0);
    }
}

/* Give the CA read's buffer back: the caller's reference on its attachment is
 * dropped (undoing fs-manager's borrow when nothing else holds it), then the
 * buffer is released. */
static void net_stack_ca_release_buffer(net_stack_fs_t* fs) {
    if (fs->ca_buffer_id == 0u) {
        return;
    }
    (void)wasmos_sys_chan_detach_now(&fs->chan, fs->ca_buffer_id);
    (void)fs->api->xfer_buffer_release(fs->ca_buffer_id);
    fs->ca_buffer_id = 0u;
    fs->ca_buffer = NULL;
}

/* The CA bundle's READ_PATH ended; fs-manager wrote the bytes straight into
 * ca_buffer, the request's attached range. On success, copy them into a heap
 * buffer with a trailing NUL (mbedTLS PEM requirement), hand its ownership
 * over (apply_ca) and mark the store loaded; on error, retry a bounded number of
 * times then give up (TLS opens fail; no fall back to no-verify). An empty
 * bundle (a read of 0 bytes) holds no roots: the loader gives up at once and
 * hands nothing over. */
static void net_stack_ca_read_done(void* user, wasmos_sys_chan_op_t* op) {
    net_stack_fs_t* fs = (net_stack_fs_t*)user;
    fs->ca_read_pending = 0u;
    if (op->status == 0 && op->result_length == 0u) {
        net_stack_ca_failed(fs, 1);
    } else if (op->status == 0 && fs->ca_buffer != NULL) {
        uint32_t n = op->result_length;
        if (n >= NET_STACK_CA_CAP)
            n = NET_STACK_CA_CAP - 1u;
        uint8_t* bytes = (uint8_t*)malloc(n + 1u);
        if (bytes != NULL) {
            __builtin_memcpy(bytes, fs->ca_buffer, n);
            bytes[n] = 0u; /* NUL-terminate PEM */
            /* The length includes the trailing NUL for PEM. */
            fs->hooks.apply_ca(fs->hooks.user, bytes, n + 1u);
            static const char msg[] = "[net-stack] tls: CA trust store loaded\n";
            net_stack_fs_log(fs, msg, (int)(sizeof(msg) - 1));
        }
        fs->ca_loaded = 1u; /* strict: stop retrying once the file was read */
    } else {
        net_stack_fs_status(fs, op->status);
        net_stack_ca_failed(fs, 0);
    }
    net_stack_ca_release_buffer(fs);
}

/* The CA bundle's READ_PATH into a buffer net-stack owns, attached to the fs
 * channel as the request's result target, so fs-manager's backend writes it
 * in place. The ifcfg loader (kicked on link-up) discovers the endpoint;
 * until it has, this defers, and once that loader is done an endpoint lost
 * since (fs-manager ended) is looked up for this one. Kicked once at startup
 * so the store is ready well before the first TLS open (curl is spawned
 * manually from the CLI). */
static void net_stack_try_load_ca(net_stack_fs_t* fs) {
    uint32_t now;
    if (!fs->ca_kicked || fs->ca_loaded || fs->ca_read_pending) {
        return;
    }
    if (!fs->client_ready) {
        net_stack_ca_failed(fs, 1); /* no channel can carry the read */
        return;
    }
    if (fs->lookup_pending || !fs->ifcfg_kicked) {
        return;
    }
    if (fs->endpoint == 0 && !fs->ifcfg_loaded) {
        return;
    }
    now = net_stack_fs_ticks(fs);
    if (fs->api->sched_ticks != NULL && (int32_t)(now - fs->ca_next_tick) < 0) {
        return;
    }
    if (fs->endpoint == 0) {
        net_stack_fs_lookup(fs, NET_STACK_LOADER_CA);
        return;
    }
    if (!net_stack_fs_chan_ready(fs, NET_STACK_LOADER_CA)) {
        return;
    }
    fs->ca_buffer = (uint8_t*)fs->api->xfer_buffer_acquire(
        ND_BUFFER_KIND_XFER, NET_STACK_CA_CAP, &fs->ca_buffer_id);
    if (fs->ca_buffer == NULL) {
        fs->ca_buffer_id = 0u;
        fs->ca_next_tick = now + NET_STACK_CA_RETRY_TICKS;
        return;
    }
    if (wasmos_sys_chan_attach_buffer(
            &fs->chan, fs->ca_buffer_id, NET_STACK_CA_CAP, WASMOS_SYS_CHAN_WRITE) != 0) {
        (void)fs->api->xfer_buffer_release(fs->ca_buffer_id);
        fs->ca_buffer_id = 0u;
        fs->ca_buffer = NULL;
        net_stack_ca_failed(fs, 0);
        return;
    }
    static const char path[] = NET_STACK_CA_PATH;
    uint8_t req[sizeof(wasmos_fs_path_req_t) + sizeof(path)];
    uint32_t len =
        net_stack_path_req(req, (uint32_t)sizeof(req), path, (uint32_t)(sizeof(path) - 1u));
    const wasmos_sys_chan_target_t target = {.buffer_id = fs->ca_buffer_id,
                                             .upstream_borrow = 0u,
                                             .offset = 0u,
                                             .capacity = NET_STACK_CA_CAP,
                                             .rights = WASMOS_SYS_CHAN_WRITE,
                                             .lender = 0u};
    /* Pending before the submit: the callback never runs inside it, and a
     * refusal clears it again. */
    fs->ca_read_pending = 1u;
    if (wasmos_sys_chan_submit_to_cb(&fs->chan,
                                     NULL,
                                     FS_IPC_READ_PATH_REQ,
                                     req,
                                     len,
                                     &target,
                                     0,
                                     0u,
                                     net_stack_ca_read_done,
                                     fs) != 0) {
        fs->ca_read_pending = 0u;
        net_stack_ca_release_buffer(fs);
        net_stack_ca_failed(fs, 0);
    }
}

int32_t net_stack_fs_init(net_stack_fs_t* fs, wasmos_driver_api_t* api, uint32_t hangup_endpoint,
                          const net_stack_fs_hooks_t* hooks) {
    __builtin_memset(fs, 0, sizeof(*fs));
    fs->api = api;
    fs->hooks = *hooks;
    int32_t rc = wasmos_sys_native_chan_client_init(&fs->client, api, hangup_endpoint);
    if (rc == 0) {
        fs->client_ready = 1u;
    }
    return rc;
}

void net_stack_fs_drop_client(net_stack_fs_t* fs) {
    fs->client_ready = 0u;
}

void net_stack_fs_kick_ifcfg(net_stack_fs_t* fs) {
    if (!fs->ifcfg_loaded)
        fs->ifcfg_kicked = 1u;
}

void net_stack_fs_reset_ifcfg(net_stack_fs_t* fs) {
    fs->ifcfg_kicked = 0u;
    fs->ifcfg_loaded = 0u;
}

void net_stack_fs_kick_ca(net_stack_fs_t* fs) {
    fs->ca_kicked = 1u;
}

void net_stack_fs_poll(net_stack_fs_t* fs) {
    if (fs->client_ready) {
        wasmos_sys_chan_client_poll(&fs->client);
    }
}

void net_stack_fs_advance(net_stack_fs_t* fs) {
    net_stack_try_load_ifcfg(fs);
    net_stack_try_load_ca(fs);
}

/* Whether net_stack_fs_chan_ready would neither use nor open the channel: an
 * open is in flight, or the record can be neither used (it is not OPEN) nor
 * opened afresh (something of its requests is outstanding). A poll settles
 * each of these, not the clock. */
static int net_stack_fs_chan_busy(const net_stack_fs_t* fs) {
    if (fs->chan_opening) {
        return 1;
    }
    if (fs->chan.state == WASMOS_SYS_CHAN_OPEN || fs->chan.state == 0u) {
        return 0;
    }
    return fs->chan.state != WASMOS_SYS_CHAN_CLOSED || fs->chan.admitted || fs->chan.done_slices ||
           fs->ifcfg_read_pending || fs->ca_read_pending;
}

/* Fold `tick` into the earliest deadline *best (*have: one is held). */
static void net_stack_fs_deadline(uint32_t now, uint32_t tick, int* have, uint32_t* best) {
    if (!*have || (int32_t)(tick - now) < (int32_t)(*best - now)) {
        *best = tick;
        *have = 1;
    }
}

/* The tick at which a loader's next turn takes a step, under the guards of
 * net_stack_try_load_ifcfg / net_stack_try_load_ca: now without a client
 * core (it gives up), else its next_tick, unless it waits for a lookup reply
 * or for the channel, which a message or a poll ends. */
static int net_stack_fs_loader_due(const net_stack_fs_t* fs, uint32_t now, uint32_t next_tick,
                                   uint32_t* tick) {
    if (!fs->client_ready) {
        *tick = now;
        return 1;
    }
    if (fs->lookup_pending || (fs->endpoint != 0 && net_stack_fs_chan_busy(fs))) {
        return 0;
    }
    *tick = next_tick;
    return 1;
}

int net_stack_fs_next_deadline(net_stack_fs_t* fs, uint32_t* tick) {
    const uint32_t now = net_stack_fs_ticks(fs);
    uint32_t best = 0u;
    uint32_t t = 0u;
    int have = 0;
    if (fs->client_ready && wasmos_sys_chan_client_next_deadline(&fs->client, &t)) {
        net_stack_fs_deadline(now, t, &have, &best);
    }
    if (fs->ifcfg_kicked && !fs->ifcfg_loaded && !fs->ifcfg_read_pending &&
        net_stack_fs_loader_due(fs, now, fs->ifcfg_next_tick, &t)) {
        net_stack_fs_deadline(now, t, &have, &best);
    }
    if (fs->ca_kicked && !fs->ca_loaded && !fs->ca_read_pending &&
        (!fs->client_ready || (fs->ifcfg_kicked && (fs->endpoint != 0 || fs->ifcfg_loaded))) &&
        net_stack_fs_loader_due(fs, now, fs->ca_next_tick, &t)) {
        net_stack_fs_deadline(now, t, &have, &best);
    }
    *tick = have ? best : 0u;
    return have;
}

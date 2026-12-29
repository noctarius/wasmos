/* fs_chan_host.c - the stub fs-manager and the fs host calls of one process;
 * contract in fs_chan_host.h. */
#include "fs_chan_host.h"

#include <stdlib.h>
#include <string.h>

#include "fcntl.h"
#include "wasmos/fs_listing.h"
#include "wasmos_driver_abi.h"

int g_fsh_plain_sends;
int g_fsh_yields;
int g_fsh_opens;
int g_fsh_served[64];
int g_fsh_requests;
int32_t g_fsh_xfer_size;
uint32_t g_fsh_last_opcode;
uint32_t g_fsh_last_length;
uint32_t g_fsh_last_result_max;
uint8_t g_fsh_last_payload[FSH_PAYLOAD_MAX];

/* A READ of a stream file waiting for input: what it completes with later. */
typedef struct {
    int live;
    wasmos_sys_chan_req_ref_t ref;
    uint32_t opcode;
    uint32_t result_max;
    int fd;
} fsh_wait_t;

static struct {
    kparty_t kp;
    uint32_t ep;
    wasmos_sys_chan_service_t svc;
    fsh_file_t files[FSH_FILES];
    int stream[FSH_FILES];
    struct {
        int file; /* index into files, -1 when free */
        uint32_t pos;
    } fds[FSH_FDS];
    fsh_wait_t wait;
    int dead;
    int end_on_channel;
    int end_on_request;
    int end_now; /* ends at the end of this turn */
    int32_t fail_next;
    int plain_accept;             /* fsh_plain_accept */
    int32_t open_fail[FSH_FILES]; /* fsh_file_fail_open, per file; 0 opens */
    struct {
        uint32_t reply[4];
        uint8_t result[FSH_PAYLOAD_MAX];
        uint32_t length;
    } answers[FSH_ANSWERS]; /* fsh_answer_next, in order */
    int answers_head;
    int answers_count;
} g_fsh;

int g_fsh_plain_accepted;
int g_fsh_drops;
int32_t g_fsh_acquire_fail;
fsh_acquire_fail_t g_fsh_acquire_fail_at_least;

static fsh_file_t* fsh_find(const char* name, uint32_t len) {
    for (int i = 0; i < FSH_FILES; ++i) {
        fsh_file_t* f = &g_fsh.files[i];
        if (f->live && strlen(f->name) == len && memcmp(f->name, name, len) == 0) {
            return f;
        }
    }
    return 0;
}

static fsh_file_t* fsh_create(const char* name, uint32_t len) {
    for (int i = 0; i < FSH_FILES; ++i) {
        fsh_file_t* f = &g_fsh.files[i];
        if (!f->live && len < sizeof(f->name)) {
            memset(f, 0, sizeof(*f));
            memcpy(f->name, name, len);
            f->live = 1;
            return f;
        }
    }
    return 0;
}

void fsh_file_set(const char* name, const void* data, uint32_t size) {
    fsh_file_t* f = fsh_find(name, (uint32_t)strlen(name));
    if (!f) {
        f = fsh_create(name, (uint32_t)strlen(name));
    }
    free(f->data);
    f->data = size ? malloc(size) : 0;
    if (size) {
        memcpy(f->data, data, size);
    }
    f->size = size;
}

const fsh_file_t* fsh_file(const char* name) {
    return fsh_find(name, (uint32_t)strlen(name));
}

uint32_t fsh_endpoint(void) {
    return g_fsh.ep;
}

static void fsh_done_ref(wasmos_sys_chan_req_ref_t ref, uint32_t opcode, int32_t status,
                         uint32_t r0, uint32_t r1, const void* result, uint32_t length) {
    uint32_t reply[4] = {r0, r1, 0, 0};
    if (status == 0 && opcode >= FS_IPC_OPEN_REQ && opcode < FS_IPC_OPEN_REQ + 64u) {
        g_fsh_served[opcode - FS_IPC_OPEN_REQ]++;
    }
    (void)wasmos_sys_chan_complete(&g_fsh.svc, ref, status, reply, result, length);
}

static void fsh_done(const wasmos_sys_chan_req_t* req, int32_t status, uint32_t r0, uint32_t r1,
                     const void* result, uint32_t length) {
    fsh_done_ref(req->ref, req->opcode, status, r0, r1, result, length);
}

/* Descriptors start at FSH_FD_BASE, above stdin, stdout and stderr, as
 * fs-manager's do (fs_manager_clients.c). */
#define FSH_FD_BASE 3u

static int fsh_fd(uint32_t fd) {
    if (fd < FSH_FD_BASE || fd - FSH_FD_BASE >= FSH_FDS || g_fsh.fds[fd - FSH_FD_BASE].file < 0) {
        return -1;
    }
    return (int)(fd - FSH_FD_BASE);
}

/* OPEN: a wasmos_fs_path_req_t and the path. */
static void fsh_open(const wasmos_sys_chan_req_t* req) {
    wasmos_fs_path_req_t p;
    if (req->length < sizeof(p)) {
        fsh_done(req, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0);
        return;
    }
    memcpy(&p, req->payload, sizeof(p));
    if (p.path_len == 0u || sizeof(p) + p.path_len > req->length) {
        fsh_done(req, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0);
        return;
    }
    const char* path = (const char*)req->payload + sizeof(p);
    fsh_file_t* f = fsh_find(path, p.path_len);
    if (f && g_fsh.open_fail[f - g_fsh.files] != 0) {
        fsh_done(req, g_fsh.open_fail[f - g_fsh.files], 0, 0, 0, 0);
        return;
    }
    if (!f && (p.flags & O_CREAT)) {
        f = fsh_create(path, p.path_len);
    }
    if (!f) {
        fsh_done(req, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0, 0);
        return;
    }
    if (p.flags & O_TRUNC) {
        f->size = 0;
    }
    for (int i = 0; i < FSH_FDS; ++i) {
        if (g_fsh.fds[i].file < 0) {
            g_fsh.fds[i].file = (int)(f - g_fsh.files);
            g_fsh.fds[i].pos = 0;
            fsh_done(req, 0, (uint32_t)i + FSH_FD_BASE, 0, 0, 0);
            return;
        }
    }
    fsh_done(req, WASMOS_NOMEM, 0, 0, 0, 0);
}

/* READ: a wasmos_fs_fd_req_t; the count is the request's result_max. */
static void fsh_read(const wasmos_sys_chan_req_t* req) {
    wasmos_fs_fd_req_t r;
    if (req->length < sizeof(r)) {
        fsh_done(req, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0);
        return;
    }
    memcpy(&r, req->payload, sizeof(r));
    int fd = fsh_fd(r.fd);
    if (fd < 0) {
        fsh_done(req, WASMOS_ERR_FS_BAD_FD, 0, 0, 0, 0);
        return;
    }
    fsh_file_t* f = &g_fsh.files[g_fsh.fds[fd].file];
    uint32_t pos = g_fsh.fds[fd].pos;
    uint32_t n = pos < f->size ? f->size - pos : 0u;
    if (n == 0u && g_fsh.stream[g_fsh.fds[fd].file] && g_fsh.wait.live &&
        g_fsh.fds[g_fsh.wait.fd].file == g_fsh.fds[fd].file) {
        /* One READ waits per stream, as sysfs keeps it (fs_sysfs.zig). */
        fsh_done(req, WASMOS_ERR_FS_BUSY, 0, 0, 0, 0);
        return;
    }
    if (n == 0u && g_fsh.stream[g_fsh.fds[fd].file] && !g_fsh.wait.live) {
        g_fsh.wait.live = 1;
        g_fsh.wait.ref = req->ref;
        g_fsh.wait.opcode = req->opcode;
        g_fsh.wait.result_max = req->result_max;
        g_fsh.wait.fd = fd;
        return;
    }
    if (n > req->result_max) {
        n = req->result_max;
    }
    g_fsh.fds[fd].pos = pos + n;
    fsh_done(req, 0, n, 0, n ? f->data + pos : 0, n);
}

/* WRITE: a wasmos_fs_write_req_t, then the bytes, or a buffer the client
 * lent READ. */
static void fsh_write(const wasmos_sys_chan_req_t* req) {
    wasmos_fs_write_req_t w;
    if (req->length < sizeof(w)) {
        fsh_done(req, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0);
        return;
    }
    memcpy(&w, req->payload, sizeof(w));
    int fd = fsh_fd(w.fd);
    if (fd < 0) {
        fsh_done(req, WASMOS_ERR_FS_BAD_FD, 0, 0, 0, 0);
        return;
    }
    uint8_t* bytes = malloc(w.length ? w.length : 1u);
    if (w.data_buffer_id == 0u) {
        if (sizeof(w) + w.length > req->length) {
            free(bytes);
            fsh_done(req, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0);
            return;
        }
        memcpy(bytes, req->payload + sizeof(w), w.length);
    } else {
        int32_t borrow =
            k_lent_borrow(&g_fsh.kp, w.data_buffer_id, req->client_context, WASMOS_SYS_CHAN_READ);
        if (borrow < 0 ||
            k_read(&g_fsh.kp, w.data_buffer_id, (uint32_t)borrow, w.data_offset, bytes, w.length) !=
                0) {
            free(bytes);
            fsh_done(req, WASMOS_ERR_FS_BUFFER, 0, 0, 0, 0);
            return;
        }
    }
    fsh_file_t* f = &g_fsh.files[g_fsh.fds[fd].file];
    uint32_t pos = g_fsh.fds[fd].pos;
    if (pos + w.length > f->size) {
        uint8_t* grown = realloc(f->data, pos + w.length);
        if (!grown) {
            free(bytes);
            fsh_done(req, WASMOS_NOMEM, 0, 0, 0, 0);
            return;
        }
        f->data = grown;
        f->size = pos + w.length;
    }
    memcpy(f->data + pos, bytes, w.length);
    free(bytes);
    g_fsh.fds[fd].pos = pos + w.length;
    fsh_done(req, 0, w.length, 0, 0, 0);
}

static void fsh_close(const wasmos_sys_chan_req_t* req) {
    wasmos_fs_fd_req_t r;
    if (req->length < sizeof(r)) {
        fsh_done(req, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0);
        return;
    }
    memcpy(&r, req->payload, sizeof(r));
    int fd = fsh_fd(r.fd);
    if (fd < 0) {
        fsh_done(req, WASMOS_ERR_FS_BAD_FD, 0, 0, 0, 0);
        return;
    }
    g_fsh.fds[fd].file = -1;
    if (g_fsh.wait.live && g_fsh.wait.fd == fd) {
        /* A READ that waits on the closed descriptor ends with it. */
        g_fsh.wait.live = 0;
        fsh_done_ref(g_fsh.wait.ref, g_fsh.wait.opcode, WASMOS_ERR_FS_BAD_FD, 0, 0, 0, 0);
    }
    fsh_done(req, 0, 0, 0, 0, 0);
}

static void fsh_stat(const wasmos_sys_chan_req_t* req) {
    wasmos_fs_path_req_t p;
    if (req->length < sizeof(p)) {
        fsh_done(req, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0);
        return;
    }
    memcpy(&p, req->payload, sizeof(p));
    fsh_file_t* f = sizeof(p) + p.path_len <= req->length
                        ? fsh_find((const char*)req->payload + sizeof(p), p.path_len)
                        : 0;
    if (!f) {
        fsh_done(req, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0, 0);
        return;
    }
    fsh_done(req, 0, f->size, 0x8000u /* S_IFREG */ | 0644u, 0, 0);
}

/* READDIR: a wasmos_fs_readdir_req_t naming no path (the client hop); the
 * stub's live files, in table order, are its working directory's entries.
 * The chunk is a backend's (wasmos/fs_listing.h): whole lines up to the
 * request's result_max, the cursor to go on from, and FS_SPAN_TOO_SMALL when
 * the next line does not fit at all. */
static void fsh_readdir(const wasmos_sys_chan_req_t* req) {
    wasmos_fs_readdir_req_t r;
    if (req->length < sizeof(r)) {
        fsh_done(req, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0);
        return;
    }
    memcpy(&r, req->payload, sizeof(r));
    uint8_t* sink = req->result_max ? malloc(req->result_max) : 0;
    if (req->result_max && !sink) {
        fsh_done(req, WASMOS_NOMEM, 0, 0, 0, 0);
        return;
    }
    fs_listing_t l;
    fs_listing_init_inline(&l, sink, req->result_max, r.cursor);
    for (int i = 0; i < FSH_FILES; ++i) {
        const fsh_file_t* f = &g_fsh.files[i];
        if (f->live && !fs_listing_add(&l, f->name, (uint32_t)strlen(f->name), FS_LISTING_FILE)) {
            break;
        }
    }
    const int32_t status = fs_listing_status(&l);
    int32_t bytes = 0;
    int32_t entries = 0;
    int32_t next = 0;
    fs_listing_reply(&l, &bytes, &entries, &next);
    const uint32_t reply[4] = {0, (uint32_t)bytes, (uint32_t)entries, (uint32_t)next};
    if (status == 0) {
        g_fsh_served[FS_IPC_READDIR_REQ - FS_IPC_OPEN_REQ]++;
    }
    (void)wasmos_sys_chan_complete(&g_fsh.svc,
                                   req->ref,
                                   status,
                                   reply,
                                   status == 0 && bytes ? sink : 0,
                                   status == 0 ? (uint32_t)bytes : 0u);
    free(sink);
}

static int32_t fsh_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                           uint32_t context, void* user) {
    (void)svc;
    (void)chan;
    (void)context;
    (void)user;
    g_fsh_opens++;
    if (g_fsh.end_on_channel) {
        g_fsh.end_now = 1;
    }
    return 0;
}

static int32_t fsh_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                              void* user) {
    (void)svc;
    (void)user;
    g_fsh_requests++;
    g_fsh_last_opcode = req->opcode;
    g_fsh_last_result_max = req->result_max;
    g_fsh_last_length = req->length < FSH_PAYLOAD_MAX ? req->length : FSH_PAYLOAD_MAX;
    memcpy(g_fsh_last_payload, req->payload, g_fsh_last_length);
    if (g_fsh.end_on_request) {
        g_fsh.end_now = 1;
        return 0;
    }
    if (g_fsh.fail_next != 0) {
        const int32_t status = g_fsh.fail_next;
        g_fsh.fail_next = 0;
        fsh_done(req, status, 0, 0, 0, 0);
        return 0;
    }
    if (g_fsh.answers_count > 0) {
        const int i = g_fsh.answers_head;
        g_fsh.answers_head = (i + 1) % FSH_ANSWERS;
        g_fsh.answers_count--;
        const uint32_t n =
            g_fsh.answers[i].length < req->result_max ? g_fsh.answers[i].length : req->result_max;
        (void)wasmos_sys_chan_complete(
            &g_fsh.svc, req->ref, 0, g_fsh.answers[i].reply, n ? g_fsh.answers[i].result : 0, n);
        return 0;
    }
    switch (req->opcode) {
    case FS_IPC_OPEN_REQ:
        fsh_open(req);
        break;
    case FS_IPC_READ_REQ:
        fsh_read(req);
        break;
    case FS_IPC_WRITE_REQ:
        fsh_write(req);
        break;
    case FS_IPC_CLOSE_REQ:
        fsh_close(req);
        break;
    case FS_IPC_STAT_REQ:
        fsh_stat(req);
        break;
    case FS_IPC_READDIR_REQ:
        fsh_readdir(req);
        break;
    default:
        fsh_done(req, WASMOS_ERR_FS_UNSUPPORTED, 0, 0, 0, 0);
        break;
    }
    return 0;
}

static void fsh_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                        uint32_t context, void* user) {
    (void)svc;
    (void)chan;
    (void)context;
    (void)user;
    g_fsh_drops++;
}

static const wasmos_sys_chan_service_ops_t g_fsh_ops = {
    fsh_on_open, fsh_on_request, fsh_on_drop, 0};

/* The stub's turn: its offers and hangups, then its scan; an end the turn
 * asked for comes after it. */
static void fsh_step(void) {
    for (int round = 0; round < 4 && !g_fsh.dead; ++round) {
        wasmos_sys_chan_msg_t m;
        while (sim_take_msg(&g_sim, g_fsh.ep, &m)) {
            (void)wasmos_sys_chan_service_on_message(&g_fsh.svc, &m);
        }
        wasmos_sys_chan_service_poll(&g_fsh.svc);
        if (g_fsh.end_now) {
            fsh_end();
        }
    }
}

void fsh_file_stream(const char* name) {
    fsh_file_t* f = fsh_find(name, (uint32_t)strlen(name));
    if (!f) {
        f = fsh_create(name, (uint32_t)strlen(name));
    }
    g_fsh.stream[f - g_fsh.files] = 1;
}

void fsh_type(const char* name, const void* bytes, uint32_t n) {
    fsh_file_t* f = fsh_find(name, (uint32_t)strlen(name));
    uint8_t* grown = f ? realloc(f->data, f->size + n) : 0;
    if (!grown) {
        return;
    }
    memcpy(grown + f->size, bytes, n);
    f->data = grown;
    f->size += n;
    if (g_fsh.wait.live && g_fsh.fds[g_fsh.wait.fd].file == (int)(f - g_fsh.files)) {
        const int fd = g_fsh.wait.fd;
        const uint32_t pos = g_fsh.fds[fd].pos;
        uint32_t take = f->size - pos;
        if (take > g_fsh.wait.result_max) {
            take = g_fsh.wait.result_max;
        }
        g_fsh.fds[fd].pos = pos + take;
        g_fsh.wait.live = 0;
        fsh_done_ref(g_fsh.wait.ref, g_fsh.wait.opcode, 0, take, 0, f->data + pos, take);
    }
}

void fsh_end(void) {
    if (!g_fsh.dead) {
        g_fsh.dead = 1;
        sim_kill(&g_sim, g_fsh.kp.ctx);
    }
}

void fsh_end_on_channel(void) {
    g_fsh.end_on_channel = 1;
}

void fsh_end_on_request(void) {
    g_fsh.end_on_request = 1;
}

void fsh_fail_next(int32_t status) {
    g_fsh.fail_next = status;
}

void fsh_answer_next(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, const void* result,
                     uint32_t length) {
    if (g_fsh.answers_count == FSH_ANSWERS) {
        return;
    }
    const int i = (g_fsh.answers_head + g_fsh.answers_count) % FSH_ANSWERS;
    g_fsh.answers_count++;
    g_fsh.answers[i].reply[0] = r0;
    g_fsh.answers[i].reply[1] = r1;
    g_fsh.answers[i].reply[2] = r2;
    g_fsh.answers[i].reply[3] = r3;
    g_fsh.answers[i].length = length < FSH_PAYLOAD_MAX ? length : FSH_PAYLOAD_MAX;
    if (g_fsh.answers[i].length) {
        memcpy(g_fsh.answers[i].result, result, g_fsh.answers[i].length);
    }
}

void fsh_plain_accept(void) {
    g_fsh.plain_accept = 1;
}

void fsh_file_fail_open(const char* name, int32_t status) {
    fsh_file_t* f = fsh_find(name, (uint32_t)strlen(name));
    if (!f) {
        f = fsh_create(name, (uint32_t)strlen(name));
    }
    if (f) {
        g_fsh.open_fail[f - g_fsh.files] = status;
    }
}

/* The stub's service over a fresh context and endpoint, with fs-manager's
 * client-channel limits (doc 33, "Memory budget"). */
static void fsh_serve(uint32_t ctx) {
    memset(&g_fsh.kp, 0, sizeof(g_fsh.kp));
    g_fsh.kp.s = &g_sim;
    g_fsh.kp.ctx = ctx;
    g_fsh.ep = sim_ep_create(&g_sim, ctx, 0);
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = CHAN_PROTOCOL_FS;
    l.sq_bytes = 16384;
    l.cq_entries = 64;
    l.inline_bytes = 256;
    l.max_request = 4064;
    l.result_bytes = 16u * 1024u * 1024u;
    l.channels = 4;
    memset(&g_fsh.svc, 0, sizeof(g_fsh.svc));
    (void)wasmos_sys_chan_service_init_ops(&g_fsh.svc, &g_kops, &g_fsh.kp, &l, &g_fsh_ops, 0);
}

void fsh_restart(void) {
    fsh_end();
    for (int i = 0; i < FSH_FDS; ++i) {
        g_fsh.fds[i].file = -1;
    }
    memset(&g_fsh.wait, 0, sizeof(g_fsh.wait));
    g_fsh.dead = 0;
    g_fsh.end_on_channel = 0;
    g_fsh.end_on_request = 0;
    g_fsh.end_now = 0;
    g_fsh.fail_next = 0;
    fsh_serve(g_fsh.kp.ctx + 1u);
}

/* fs-manager's queue held full: every plain-IPC send to it is refused, or,
 * after fsh_plain_accept, taken and never answered. */
static int32_t fsh_send(const wasmos_ipc_message_t* m) {
    if ((uint32_t)m->destination == g_fsh.ep) {
        if (g_fsh.plain_accept) {
            g_fsh_plain_accepted++;
            return 0;
        }
        g_fsh_plain_sends++;
        return WASMOS_FULL;
    }
    return 1;
}

void fsh_reset(void) {
    host_reset();
    for (int i = 0; i < FSH_FILES; ++i) {
        free(g_fsh.files[i].data);
    }
    memset(&g_fsh, 0, sizeof(g_fsh));
    for (int i = 0; i < FSH_FDS; ++i) {
        g_fsh.fds[i].file = -1;
    }
    g_fsh_plain_sends = 0;
    g_fsh_plain_accepted = 0;
    g_fsh_drops = 0;
    g_fsh_acquire_fail = 0;
    memset(&g_fsh_acquire_fail_at_least, 0, sizeof(g_fsh_acquire_fail_at_least));
    g_fsh_yields = 0;
    g_fsh_opens = 0;
    memset(g_fsh_served, 0, sizeof(g_fsh_served));
    g_fsh_requests = 0;
    g_fsh_last_opcode = 0;
    g_fsh_last_length = 0;
    g_fsh_last_result_max = 0;
    g_fsh_xfer_size = 64 * 1024;
    fsh_serve(FSH_CTX);
    g_host_step = fsh_step;
    g_host_send = fsh_send;
}

/* --- host calls --- */

int32_t wasmos_fs_endpoint(void) {
    return (int32_t)g_fsh.ep;
}

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    return k_peer_await(&g_host_proc, (uint32_t)waiter, (uint32_t)awaited);
}

int32_t wasmos_sched_yield(void) {
    g_fsh_yields++;
    return 0;
}

int32_t wasmos_sched_sleep_ms(int32_t ms) {
    (void)ms;
    return 0;
}

int32_t wasmos_console_read(int32_t ptr, int32_t len) {
    (void)ptr;
    (void)len;
    return 0;
}

int32_t wasmos_console_write(int32_t ptr, int32_t len) {
    (void)ptr;
    return len;
}

int32_t wasmos_xfer_buffer_size(void) {
    return g_fsh_xfer_size;
}

int32_t wasmos_xfer_buffer_acquire(int32_t size) {
    uint32_t id = 0;
    uint32_t real = 0;
    void* base = 0;
    if (size <= 0) {
        return WASMOS_INVAL;
    }
    if (g_fsh_acquire_fail) {
        const int32_t rc = g_fsh_acquire_fail;
        g_fsh_acquire_fail = 0;
        return rc;
    }
    if (g_fsh_acquire_fail_at_least.rc && size >= g_fsh_acquire_fail_at_least.size) {
        return g_fsh_acquire_fail_at_least.rc;
    }
    int32_t rc = k_acquire(&g_host_proc, (uint32_t)size, &id, &base, &real);
    return rc < 0 ? rc : (int32_t)id;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    k_release(&g_host_proc, (uint32_t)buffer_id);
    return 0;
}

int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    return k_borrow(&g_host_proc, (uint32_t)grantee, (uint32_t)buffer_id, (uint32_t)flags);
}

int32_t wasmos_xfer_buffer_unborrow(int32_t borrow_id) {
    return k_unborrow(&g_host_proc, (uint32_t)borrow_id);
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    if (len < 0 || offset < 0) {
        return WASMOS_INVAL;
    }
    return k_write(&g_host_proc, (uint32_t)buffer_id, 0, (uint32_t)offset, src, (uint32_t)len);
}

int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    if (len < 0 || offset < 0) {
        return WASMOS_INVAL;
    }
    return k_read(&g_host_proc, (uint32_t)buffer_id, 0, (uint32_t)offset, dst, (uint32_t)len);
}

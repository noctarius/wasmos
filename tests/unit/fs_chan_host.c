/* fs_chan_host.c - the stub fs-manager and the fs host calls of one process;
 * contract in fs_chan_host.h. */
#include "fs_chan_host.h"

#include <stdlib.h>
#include <string.h>

#include "fcntl.h"
#include "wasmos_driver_abi.h"

int g_fsh_plain_sends;
int g_fsh_yields;
int g_fsh_opens;
int g_fsh_served[64];
int32_t g_fsh_xfer_size;

static struct {
    kparty_t kp;
    uint32_t ep;
    wasmos_sys_chan_service_t svc;
    fsh_file_t files[FSH_FILES];
    struct {
        int file; /* index into files, -1 when free */
        uint32_t pos;
    } fds[FSH_FDS];
} g_fsh;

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

static void fsh_done(const wasmos_sys_chan_req_t* req, int32_t status, uint32_t r0, uint32_t r1,
                     const void* result, uint32_t length) {
    uint32_t reply[4] = {r0, r1, 0, 0};
    if (status == 0 && req->opcode >= FS_IPC_OPEN_REQ && req->opcode < FS_IPC_OPEN_REQ + 64u) {
        g_fsh_served[req->opcode - FS_IPC_OPEN_REQ]++;
    }
    (void)wasmos_sys_chan_complete(&g_fsh.svc, req->ref, status, reply, result, length);
}

static int fsh_fd(uint32_t fd) {
    if (fd == 0u || fd > FSH_FDS || g_fsh.fds[fd - 1u].file < 0) {
        return -1;
    }
    return (int)fd - 1;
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
            fsh_done(req, 0, (uint32_t)i + 1u, 0, 0, 0);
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

static int32_t fsh_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                           uint32_t context, void* user) {
    (void)svc;
    (void)chan;
    (void)context;
    (void)user;
    g_fsh_opens++;
    return 0;
}

static int32_t fsh_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                              void* user) {
    (void)svc;
    (void)user;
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
}

static const wasmos_sys_chan_service_ops_t g_fsh_ops = {fsh_on_open, fsh_on_request, fsh_on_drop};

/* The stub's turn: its offers and hangups, then its scan. */
static void fsh_step(void) {
    for (int round = 0; round < 4; ++round) {
        wasmos_sys_chan_msg_t m;
        while (sim_take_msg(&g_sim, g_fsh.ep, &m)) {
            (void)wasmos_sys_chan_service_on_message(&g_fsh.svc, &m);
        }
        wasmos_sys_chan_service_poll(&g_fsh.svc);
    }
}

/* fs-manager's queue held full: every plain-IPC send to it is refused. */
static int32_t fsh_send(const wasmos_ipc_message_t* m) {
    if ((uint32_t)m->destination == g_fsh.ep) {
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
    g_fsh_yields = 0;
    g_fsh_opens = 0;
    memset(g_fsh_served, 0, sizeof(g_fsh_served));
    g_fsh_xfer_size = 64 * 1024;
    g_fsh.kp.s = &g_sim;
    g_fsh.kp.ctx = FSH_CTX;
    g_fsh.ep = sim_ep_create(&g_sim, FSH_CTX, 0);
    /* fs-manager's client-channel limits (doc 33, "Memory budget"). */
    wasmos_sys_chan_limits_t l;
    memset(&l, 0, sizeof(l));
    l.protocol = CHAN_PROTOCOL_FS;
    l.sq_bytes = 16384;
    l.cq_entries = 64;
    l.inline_bytes = 256;
    l.max_request = 4064;
    l.result_bytes = 16u * 1024u * 1024u;
    l.channels = 4;
    (void)wasmos_sys_chan_service_init_ops(&g_fsh.svc, &g_kops, &g_fsh.kp, &l, &g_fsh_ops, 0);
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

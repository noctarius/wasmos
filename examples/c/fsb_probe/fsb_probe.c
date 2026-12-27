/* fsb_probe - the test-only client of an fs backend's channel
 * (docs/architecture/33-completion-ports.md, "The backend link", "The backend
 * protocol"; tests/test_fs_backend_channel.py).
 *
 *   fsb_probe <case> <instance> [path]
 *
 * It finds the backend registered under the `fs.backend` class with the class
 * instance <instance> (hex), opens a completion channel to it with the client
 * library of wasmos/chan.h, and runs one case, printing one "[fsb] ..." line
 * of what it observed:
 *
 *   info     BACKEND_INFO's reply words and its result, the mount name
 *   read     OPEN and READ of <path>: a READ reads result_max bytes and no
 *            more; an inline result and one written into an attached buffer
 *            at a non-zero offset hold the same bytes, and nothing of that
 *            buffer outside the range is touched
 *   readdir  READDIR of <path> in chunks smaller than the listing, inline and
 *            into an attached buffer at an offset, continued from reply[3]:
 *            both give the same listing
 *   badreq   an FSMGR_IPC_* administration opcode completes BAD_REQUEST
 *   pool     three channels at once: any context but fs-manager's shares a
 *            pool of two, and the third is refused
 *   write    on a writable backend: WRITE <path> with inline bytes and then
 *            from a buffer of the probe's at a non-zero data_offset, and READ
 *            it all back into an attached buffer at an offset
 *   symlink  SYMLINK <path> -> /boot, then STAT through it: the walk meets the
 *            link and completes FS_SYMLINK_REDIRECT with the target as result
 *   rename   RENAME of an open <path>: a final FS_BUSY
 *   unmount  the UNMOUNT SHUTDOWN from the probe, which does not own the
 *            mount: FS_NOT_AUTHORIZED, and the backend serves on
 *   stream   on sysfs, an owner's stream <path> (examples/c/sysfs_probe's
 *            echo) opened read-write with a forged opener_context: a READ
 *            that waits, a second READ on the descriptor refused FS_BUSY, a
 *            WRITE that passes the waiting READ and completes it inline, then
 *            a WRITE from a buffer of the probe's at a data_offset and a READ
 *            into an attached range at an offset; then <path>_opener, the
 *            owner's record of the opener sysfs named, read as a snapshot
 *            into an attached range at another offset
 *
 * This probe is not fs-manager, so the backend admits it from the shared pool
 * and believes nothing it claims. The probe holds one channel per case unless
 * the case opens more, and exits when the case ends; its channels drop with
 * it.
 *
 * Nothing here waits for one answer: every request is submitted and its
 * callback advances the case; the loop parks on the doorbell and the reply
 * endpoint and polls the client library each turn. */
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/chan.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* Providers read from one class lookup; the backends of a system fit. */
#define FSB_PROVIDERS 32
#define FSB_LOOKUP_REQUEST 0x46534201
/* Every open and request ends by this deadline at the latest. */
#define FSB_DEADLINE_MS 10000
/* An application buffer for attached results, and the offset its ranges
 * start at, so a write before the range would show. */
#define FSB_APP_BYTES 4096u
#define FSB_APP_OFFSET 100u
#define FSB_FILL 0xEEu
/* The channel's inline result space: results larger than this go into the
 * result buffer or an attached range. */
#define FSB_INLINE 64u
/* The longest path a request carries, its NUL included. */
#define FSB_PATH_MAX 128u

typedef enum {
    FSB_CASE_INFO,
    FSB_CASE_READ,
    FSB_CASE_READDIR,
    FSB_CASE_BADREQ,
    FSB_CASE_POOL,
    FSB_CASE_WRITE,
    FSB_CASE_SYMLINK,
    FSB_CASE_RENAME,
    FSB_CASE_UNMOUNT,
    FSB_CASE_STREAM,
} fsb_case_t;

/* fcntl.h's open flags, as the backend protocol carries them. */
#define FSB_O_RDWR 0x0002u
#define FSB_O_CREAT 0x0040u
#define FSB_O_TRUNC 0x0200u
/* What the write case writes: INLINE_TEXT inline, then BUF_BYTES of a pattern
 * from the data buffer at DATA_OFFSET. */
#define FSB_INLINE_TEXT "inline-bytes:"
#define FSB_BUF_BYTES 300u
#define FSB_DATA_OFFSET 40u
#define FSB_LINK_TARGET "/boot"
#define FSB_SHUTDOWN_REASON_UNMOUNT 2u
/* The stream case: the opener the probe claims, which sysfs must not believe
 * from it; the two writes; and where the snapshot's range starts. */
#define FSB_FORGED_OPENER 0x1234u
#define FSB_STREAM_ONE "ping-one"
#define FSB_STREAM_TWO "ping-two"
#define FSB_SNAP_OFFSET 2048u

static fsb_case_t g_case;
static const char* g_path = "";
static uint32_t g_instance;
static int32_t g_proc_endpoint = -1;
static int32_t g_endpoint = -1; /* hangups and the class lookup's answer */
static uint32_t g_backend;      /* the backend's endpoint */
static wasmos_sys_chan_client_t g_cl;
static wasmos_sys_chan_t g_chan[3];
static int32_t g_open_status[3];
static int g_opened;
static int g_finished;
static int g_exit = 1;
static uint32_t g_pc;
static int32_t g_app = -1;  /* the application buffer: results */
static int32_t g_data = -1; /* write data, lent READ */

/* The last request's end, copied out of its callback. */
static int32_t g_status;
static uint32_t g_reply[4];
static uint8_t g_result[512];
static uint32_t g_result_len;

/* What the read and readdir cases gathered. */
static uint8_t g_inline_bytes[256];
static uint32_t g_inline_len;
static uint32_t g_written;     /* write: the bytes the buffer WRITE wrote */
static int32_t g_first_status; /* unmount: the UNMOUNT's status */
static int32_t g_fd[2];

/* Requests in flight together (the stream case), each ended into its own
 * record by on_tagged: tag 1 the waiting READ, 2 the refused READ, 3 the
 * inline WRITE, 4 the WRITE from the data buffer, 5 the attached READ. */
#define FSB_TAGS 6
typedef struct {
    int done;
    int32_t status;
    uint32_t reply[4];
    char text[64]; /* an inline result, NUL-terminated */
} fsb_tag_t;
static fsb_tag_t g_tag[FSB_TAGS];
static char g_opener_text[32];
static char g_listing[2][2048];
static uint32_t g_listing_len[2];
static uint32_t g_chunks[2];
static uint32_t g_entries[2];
static uint32_t g_cursor;

static void advance(void);

static void finish(int code) {
    g_exit = code;
    g_finished = 1;
}

static const char* err_name(int32_t status) {
    return status == 0 ? "ok" : wasmos_error_code_name(status);
}

/* --- the library's callbacks ------------------------------------------------ */

static void on_open(void* user, int32_t status) {
    int32_t i = (int32_t)(intptr_t)user;
    g_open_status[i] = status;
    g_opened++;
    advance();
}

static void on_request(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_status = op->status;
    memcpy(g_reply, op->reply, sizeof(g_reply));
    g_result_len = 0;
    if (op->result && op->result_length <= sizeof(g_result)) {
        memcpy(g_result, op->result, op->result_length);
        g_result_len = op->result_length;
    }
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(op->chan, op);
    }
    advance();
}

/* The end of a request submitted with a tag (its user word) into its record. */
static void on_tagged(void* user, wasmos_sys_chan_op_t* op) {
    fsb_tag_t* t = &g_tag[(intptr_t)user];
    t->done = 1;
    t->status = op->status;
    memcpy(t->reply, op->reply, sizeof(t->reply));
    uint32_t n = 0;
    if (op->result) {
        n = op->result_length < sizeof(t->text) ? op->result_length
                                                : (uint32_t)sizeof(t->text) - 1u;
        memcpy(t->text, op->result, n);
    }
    t->text[n] = '\0';
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(op->chan, op);
    }
    advance();
}

/* --- requests --------------------------------------------------------------- */

static int32_t submit(uint32_t opcode, const void* payload, uint32_t len, uint32_t result_max) {
    int32_t rc = wasmos_sys_chan_submit_cb(
        &g_chan[0], 0, opcode, payload, len, result_max, FSB_DEADLINE_MS, 0, on_request, 0);
    if (rc != 0) {
        printf("[fsb] submit %u refused: %s\n", (unsigned)opcode, err_name(rc));
        finish(1);
    }
    return rc;
}

/* A request whose result goes into the application buffer at FSB_APP_OFFSET,
 * `capacity` bytes. */
static int32_t submit_attached(uint32_t opcode, const void* payload, uint32_t len,
                               uint32_t capacity) {
    wasmos_sys_chan_target_t t = {
        (uint32_t)g_app, 0u, FSB_APP_OFFSET, capacity, WASMOS_SYS_CHAN_WRITE};
    int32_t rc = wasmos_sys_chan_submit_to_cb(
        &g_chan[0], 0, opcode, payload, len, &t, FSB_DEADLINE_MS, 0, on_request, 0);
    if (rc != 0) {
        printf("[fsb] submit_to %u refused: %s\n", (unsigned)opcode, err_name(rc));
        finish(1);
    }
    return rc;
}

/* A path request (wasmos_fs_path_req_t) for `path` and, when `second` is not
 * NULL, a second path after it and a NUL (RENAME's destination, SYMLINK's
 * target), with `flags`. */
/* The opener_context an OPEN claims: what a client hop never sets, and what a
 * backend believes from fs-manager alone. */
static uint32_t g_claimed_opener;

static void submit_paths(uint32_t opcode, const char* path, const char* second, uint32_t flags,
                         uint32_t result_max) {
    uint8_t buf[sizeof(wasmos_fs_path_req_t) + 2u * FSB_PATH_MAX];
    wasmos_fs_path_req_t h;
    uint32_t n = (uint32_t)strlen(path);
    uint32_t m = second ? (uint32_t)strlen(second) : 0u;
    if (n >= FSB_PATH_MAX || m >= FSB_PATH_MAX) {
        printf("[fsb] path too long\n");
        finish(1);
        return;
    }
    memset(&h, 0, sizeof(h));
    h.path_len = n;
    h.flags = flags;
    h.second_len = m;
    h.opener_context = g_claimed_opener;
    memcpy(buf, &h, sizeof(h));
    /* Each path with its NUL: the record counts the bytes before it. */
    memcpy(buf + sizeof(h), path, n + 1u);
    if (second) {
        memcpy(buf + sizeof(h) + n + 1u, second, m + 1u);
    }
    (void)submit(opcode, buf, (uint32_t)sizeof(h) + n + (second ? 1u + m : 0u), result_max);
}

static void submit_path(uint32_t opcode, uint32_t result_max) {
    submit_paths(opcode, g_path, 0, 0u, result_max);
}

/* A request ended into record `tag`: inline with `result_max`, or (capacity
 * non-zero) into the application buffer at `offset`. */
static void submit_tagged(int tag, uint32_t opcode, const void* payload, uint32_t len,
                          uint32_t result_max, uint32_t offset, uint32_t capacity) {
    int32_t rc;
    g_tag[tag].done = 0;
    if (capacity) {
        wasmos_sys_chan_target_t t = {(uint32_t)g_app, 0u, offset, capacity, WASMOS_SYS_CHAN_WRITE};
        rc = wasmos_sys_chan_submit_to_cb(&g_chan[0],
                                          0,
                                          opcode,
                                          payload,
                                          len,
                                          &t,
                                          FSB_DEADLINE_MS,
                                          0,
                                          on_tagged,
                                          (void*)(intptr_t)tag);
    } else {
        rc = wasmos_sys_chan_submit_cb(&g_chan[0],
                                       0,
                                       opcode,
                                       payload,
                                       len,
                                       result_max,
                                       FSB_DEADLINE_MS,
                                       0,
                                       on_tagged,
                                       (void*)(intptr_t)tag);
    }
    if (rc != 0) {
        printf("[fsb] submit %u (tag %d) refused: %s\n", (unsigned)opcode, tag, err_name(rc));
        finish(1);
    }
}

static void submit_read(int32_t fd, uint32_t result_max, int attached) {
    wasmos_fs_fd_req_t h;
    memset(&h, 0, sizeof(h));
    h.fd = (uint32_t)fd;
    if (attached) {
        (void)submit_attached(FS_IPC_READ_REQ, &h, (uint32_t)sizeof(h), result_max);
    } else {
        (void)submit(FS_IPC_READ_REQ, &h, (uint32_t)sizeof(h), result_max);
    }
}

static void submit_readdir(uint32_t cursor, uint32_t capacity, int attached) {
    uint8_t buf[sizeof(wasmos_fs_readdir_req_t) + FSB_PATH_MAX];
    wasmos_fs_readdir_req_t h;
    uint32_t n = (uint32_t)strlen(g_path);
    if (n >= FSB_PATH_MAX) {
        printf("[fsb] path too long\n");
        finish(1);
        return;
    }
    h.cursor = cursor;
    h.path_len = n;
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), g_path, n + 1u);
    if (attached) {
        (void)submit_attached(FS_IPC_READDIR_REQ, buf, (uint32_t)sizeof(h) + n, capacity);
    } else {
        (void)submit(FS_IPC_READDIR_REQ, buf, (uint32_t)sizeof(h) + n, capacity);
    }
}

/* The pattern byte the write case stores at file offset `i`. */
static uint8_t pattern_at(uint32_t i) {
    return (uint8_t)('a' + (i % 23u));
}

/* A WRITE of fd: `inline_bytes` after the record, or (NULL) FSB_BUF_BYTES of
 * the data buffer from FSB_DATA_OFFSET. */
static void submit_write(int32_t fd, const char* inline_bytes) {
    uint8_t buf[sizeof(wasmos_fs_write_req_t) + 64];
    wasmos_fs_write_req_t h;
    uint32_t n = inline_bytes ? (uint32_t)strlen(inline_bytes) : 0u;
    memset(&h, 0, sizeof(h));
    h.fd = (uint32_t)fd;
    if (inline_bytes) {
        h.length = n;
        memcpy(buf + sizeof(h), inline_bytes, n + 1u);
    } else {
        h.length = FSB_BUF_BYTES;
        h.data_buffer_id = (uint32_t)g_data;
        h.data_offset = FSB_DATA_OFFSET;
    }
    memcpy(buf, &h, sizeof(h));
    (void)submit(FS_IPC_WRITE_REQ, buf, (uint32_t)sizeof(h) + n, 0u);
}

/* The data buffer: the pattern of file offsets [13, 13 + FSB_BUF_BYTES) at
 * FSB_DATA_OFFSET, FSB_FILL elsewhere, lent READ to the backend. */
static int32_t data_prepare(uint32_t file_at) {
    uint8_t b[FSB_BUF_BYTES];
    g_data = wasmos_xfer_buffer_acquire((int32_t)FSB_APP_BYTES);
    if (g_data < 0) {
        return g_data;
    }
    memset(b, FSB_FILL, sizeof(b));
    (void)wasmos_xfer_buffer_write(g_data, b, (int32_t)FSB_DATA_OFFSET, 0);
    for (uint32_t i = 0; i < FSB_BUF_BYTES; ++i) {
        b[i] = pattern_at(file_at + i);
    }
    if (wasmos_xfer_buffer_write(g_data, b, (int32_t)FSB_BUF_BYTES, (int32_t)FSB_DATA_OFFSET) !=
        0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    return wasmos_sys_chan_attach_buffer(
        &g_chan[0], (uint32_t)g_data, FSB_APP_BYTES, WASMOS_SYS_CHAN_READ);
}

/* A WRITE of fd ended into record `tag`: `text` inline, or (NULL) the
 * FSB_STREAM_TWO bytes the data buffer holds at FSB_DATA_OFFSET. */
static void submit_write_tagged(int tag, int32_t fd, const char* text) {
    uint8_t buf[sizeof(wasmos_fs_write_req_t) + 32];
    wasmos_fs_write_req_t h;
    uint32_t n = text ? (uint32_t)strlen(text) : 0u;
    memset(&h, 0, sizeof(h));
    h.fd = (uint32_t)fd;
    if (text) {
        h.length = n;
        memcpy(buf + sizeof(h), text, n + 1u);
    } else {
        h.length = (uint32_t)strlen(FSB_STREAM_TWO);
        h.data_buffer_id = (uint32_t)g_data;
        h.data_offset = FSB_DATA_OFFSET;
    }
    memcpy(buf, &h, sizeof(h));
    submit_tagged(tag, FS_IPC_WRITE_REQ, buf, (uint32_t)sizeof(h) + n, 0u, 0u, 0u);
}

/* The stream case's data buffer: FSB_STREAM_TWO at FSB_DATA_OFFSET, lent
 * READ to the backend. */
static int32_t stream_data_prepare(void) {
    g_data = wasmos_xfer_buffer_acquire((int32_t)FSB_APP_BYTES);
    if (g_data < 0) {
        return g_data;
    }
    if (wasmos_xfer_buffer_write(
            g_data, FSB_STREAM_TWO, (int32_t)strlen(FSB_STREAM_TWO), (int32_t)FSB_DATA_OFFSET) !=
        0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    return wasmos_sys_chan_attach_buffer(
        &g_chan[0], (uint32_t)g_data, FSB_APP_BYTES, WASMOS_SYS_CHAN_READ);
}

/* The application buffer's bytes [at, at + n) as text into `out`. */
static void app_text(uint32_t at, uint32_t n, char* out, uint32_t cap) {
    if (n >= cap) {
        n = cap - 1u;
    }
    if (wasmos_xfer_buffer_read(g_app, out, (int32_t)n, (int32_t)at) != 0) {
        n = 0;
    }
    out[n] = '\0';
    /* A rendered value ends in a newline, which the printed line does not
     * carry. */
    while (n > 0 && (out[n - 1u] == '\n' || out[n - 1u] == '\r')) {
        out[--n] = '\0';
    }
}

/* Whether the application buffer holds FSB_FILL in [from, to). */
static int app_filled(uint32_t from, uint32_t to) {
    uint8_t b[64];
    while (from < to) {
        uint32_t n = to - from < sizeof(b) ? to - from : (uint32_t)sizeof(b);
        if (wasmos_xfer_buffer_read(g_app, b, (int32_t)n, (int32_t)from) != 0) {
            return 0;
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (b[i] != FSB_FILL) {
                return 0;
            }
        }
        from += n;
    }
    return 1;
}

static int32_t app_prepare(void) {
    uint8_t fill[256];
    g_app = wasmos_xfer_buffer_acquire((int32_t)FSB_APP_BYTES);
    if (g_app < 0) {
        return g_app;
    }
    memset(fill, FSB_FILL, sizeof(fill));
    for (uint32_t at = 0; at < FSB_APP_BYTES; at += (uint32_t)sizeof(fill)) {
        if (wasmos_xfer_buffer_write(g_app, fill, (int32_t)sizeof(fill), (int32_t)at) != 0) {
            return WASMOS_ERR_FS_BUFFER;
        }
    }
    return wasmos_sys_chan_attach_buffer(
        &g_chan[0], (uint32_t)g_app, FSB_APP_BYTES, WASMOS_SYS_CHAN_WRITE);
}

/* Append a listing chunk: inline from g_result, attached from the buffer. */
static int listing_take(int which) {
    uint32_t bytes = g_reply[1];
    if (g_listing_len[which] + bytes > sizeof(g_listing[which])) {
        return 0;
    }
    if (which == 0) {
        if (bytes != g_result_len) {
            return 0;
        }
        memcpy(g_listing[0] + g_listing_len[0], g_result, bytes);
    } else if (wasmos_xfer_buffer_read(g_app,
                                       g_listing[1] + g_listing_len[1],
                                       (int32_t)bytes,
                                       (int32_t)FSB_APP_OFFSET) != 0) {
        return 0;
    }
    g_listing_len[which] += bytes;
    g_entries[which] += g_reply[2];
    g_chunks[which]++;
    return 1;
}

/* --- the cases ------------------------------------------------------------- */

static const wasmos_sys_chan_params_t k_params = {4096u, 16u, FSB_INLINE, 1024u, 4096u, 0u};

static int32_t open_chan(int32_t i) {
    int32_t rc = wasmos_sys_chan_open_cb(&g_cl,
                                         &g_chan[i],
                                         g_backend,
                                         (uint32_t)CHAN_PROTOCOL_FS,
                                         &k_params,
                                         FSB_DEADLINE_MS,
                                         on_open,
                                         (void*)(intptr_t)i);
    if (rc != 0) {
        g_open_status[i] = rc;
        g_opened++;
    }
    return rc;
}

/* Run the case from g_pc until it waits for a callback or ends. Every step
 * that submits returns; its callback calls this again. */
static void advance(void) {
    for (;;) {
        if (g_finished) {
            return;
        }
        switch (g_pc++) {
        case 0:
            if (g_case == FSB_CASE_POOL) {
                for (int32_t i = 0; i < 3; ++i) {
                    (void)open_chan(i);
                }
            } else {
                (void)open_chan(0);
            }
            return;
        case 1:
            if (g_case == FSB_CASE_POOL) {
                if (g_opened < 3) {
                    g_pc--;
                    return;
                }
                /* Numbers: WASMOS_NOMEM is a transport status, which
                 * wasmos_error_code_name does not name. */
                printf("[fsb] pool first=%d second=%d third=%d\n",
                       (int)g_open_status[0],
                       (int)g_open_status[1],
                       (int)g_open_status[2]);
                finish(0);
                return;
            }
            if (g_open_status[0] != 0) {
                printf("[fsb] open failed: %s\n", err_name(g_open_status[0]));
                finish(1);
                return;
            }
            if (g_case == FSB_CASE_INFO) {
                /* Larger than the inline space: the result goes into a slice. */
                (void)submit(FSMGR_IPC_BACKEND_INFO_REQ, 0, 0, 128u);
                g_pc = 10;
            } else if (g_case == FSB_CASE_BADREQ) {
                uint8_t zero[16] = {0};
                (void)submit(FSMGR_IPC_MOUNT_REQ, zero, sizeof(zero), 0u);
                g_pc = 20;
            } else if (g_case == FSB_CASE_READ) {
                submit_path(FS_IPC_OPEN_REQ, 0u);
                g_pc = 30;
            } else if (g_case == FSB_CASE_WRITE) {
                submit_paths(
                    FS_IPC_OPEN_REQ, g_path, 0, FSB_O_CREAT | FSB_O_RDWR | FSB_O_TRUNC, 0u);
                g_pc = 50;
            } else if (g_case == FSB_CASE_SYMLINK) {
                submit_paths(FS_IPC_SYMLINK_REQ, g_path, FSB_LINK_TARGET, 0u, 0u);
                g_pc = 60;
            } else if (g_case == FSB_CASE_RENAME) {
                submit_paths(FS_IPC_OPEN_REQ, g_path, 0, FSB_O_CREAT | FSB_O_RDWR, 0u);
                g_pc = 70;
            } else if (g_case == FSB_CASE_STREAM) {
                g_claimed_opener = FSB_FORGED_OPENER;
                submit_paths(FS_IPC_OPEN_REQ, g_path, 0, FSB_O_RDWR, 0u);
                g_claimed_opener = 0;
                g_pc = 90;
            } else if (g_case == FSB_CASE_UNMOUNT) {
                uint32_t reason = FSB_SHUTDOWN_REASON_UNMOUNT;
                (void)submit(WASMOS_IPC_SHUTDOWN_REQ, &reason, sizeof(reason), 0u);
                g_pc = 80;
            } else {
                int32_t rc = app_prepare();
                if (rc != 0) {
                    printf("[fsb] app buffer: %s\n", err_name(rc));
                    finish(1);
                    return;
                }
                submit_readdir(0u, FSB_INLINE, 0);
                g_pc = 40;
            }
            return;

        /* info */
        case 10: {
            /* The result is the mount name, reply[2] bytes, then the source
             * id. */
            char name[64];
            uint32_t n = g_reply[2] <= g_result_len ? g_reply[2] : 0u;
            if (n >= sizeof(name)) {
                n = (uint32_t)sizeof(name) - 1u;
            }
            memcpy(name, g_result, n);
            name[n] = '\0';
            printf("[fsb] info status=%s kind=%u type=%u name=%s\n",
                   err_name(g_status),
                   (unsigned)g_reply[0],
                   (unsigned)g_reply[1],
                   name);
            finish(g_status == 0 ? 0 : 1);
            return;
        }

        /* badreq */
        case 20:
            printf("[fsb] badreq status=%s\n", err_name(g_status));
            finish(0);
            return;

        /* read: an inline READ of 48 bytes, then an attached one of 200 at
         * the offset, each on its own fd from the start of the file. */
        case 30:
            if (g_status != 0) {
                printf("[fsb] open %s: %s\n", g_path, err_name(g_status));
                finish(1);
                return;
            }
            g_fd[0] = (int32_t)g_reply[0];
            submit_read(g_fd[0], 48u, 0);
            return;
        case 31:
            if (g_status != 0) {
                printf("[fsb] read: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            g_inline_len = g_reply[0];
            if (g_result_len != g_inline_len || g_inline_len > sizeof(g_inline_bytes)) {
                printf("[fsb] read: %u bytes answered, %u placed\n",
                       (unsigned)g_inline_len,
                       (unsigned)g_result_len);
                finish(1);
                return;
            }
            memcpy(g_inline_bytes, g_result, g_inline_len);
            submit_path(FS_IPC_OPEN_REQ, 0u);
            return;
        case 32: {
            if (g_status != 0) {
                printf("[fsb] second open: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            g_fd[1] = (int32_t)g_reply[0];
            int32_t rc = app_prepare();
            if (rc != 0) {
                printf("[fsb] app buffer: %s\n", err_name(rc));
                finish(1);
                return;
            }
            submit_read(g_fd[1], 200u, 1);
            return;
        }
        case 33: {
            if (g_status != 0) {
                printf("[fsb] attached read: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            uint32_t n = g_reply[0];
            uint8_t got[200];
            int match =
                n >= g_inline_len && n <= sizeof(got) &&
                wasmos_xfer_buffer_read(g_app, got, (int32_t)n, (int32_t)FSB_APP_OFFSET) == 0 &&
                memcmp(got, g_inline_bytes, g_inline_len) == 0;
            printf("[fsb] read inline=%u attached=%u match=%d before=%d after=%d\n",
                   (unsigned)g_inline_len,
                   (unsigned)n,
                   match,
                   app_filled(0u, FSB_APP_OFFSET),
                   app_filled(FSB_APP_OFFSET + n, FSB_APP_BYTES));
            finish(0);
            return;
        }

        /* readdir: inline chunks, then attached chunks of 80 bytes. */
        case 40:
            if (g_status != 0 || !listing_take(0)) {
                printf("[fsb] readdir inline: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            g_cursor = g_reply[3];
            if (g_cursor != 0u && g_chunks[0] < 64u) {
                submit_readdir(g_cursor, FSB_INLINE, 0);
                g_pc = 40;
                return;
            }
            submit_readdir(0u, 80u, 1);
            return;
        case 41:
            if (g_status != 0 || !listing_take(1)) {
                printf("[fsb] readdir attached: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            g_cursor = g_reply[3];
            if (g_cursor != 0u && g_chunks[1] < 64u) {
                submit_readdir(g_cursor, 80u, 1);
                g_pc = 41;
                return;
            }
            printf("[fsb] readdir inline-chunks=%u attached-chunks=%u entries=%u same=%d "
                   "before=%d\n",
                   (unsigned)g_chunks[0],
                   (unsigned)g_chunks[1],
                   (unsigned)g_entries[0],
                   g_listing_len[0] == g_listing_len[1] && g_entries[0] == g_entries[1] &&
                       memcmp(g_listing[0], g_listing[1], g_listing_len[0]) == 0,
                   app_filled(0u, FSB_APP_OFFSET));
            finish(0);
            return;

        /* write: OPEN (created, truncated), WRITE inline, WRITE from the data
         * buffer, SEEK to 0, READ all of it into the attached range, CLOSE,
         * UNLINK. */
        case 50:
            if (g_status != 0) {
                printf("[fsb] write open %s: %s\n", g_path, err_name(g_status));
                finish(1);
                return;
            }
            g_fd[0] = (int32_t)g_reply[0];
            submit_write(g_fd[0], FSB_INLINE_TEXT);
            return;
        case 51: {
            g_inline_len = g_status == 0 ? g_reply[0] : 0u;
            int32_t rc = app_prepare();
            if (rc == 0) {
                rc = data_prepare((uint32_t)strlen(FSB_INLINE_TEXT));
            }
            if (g_status != 0 || rc != 0) {
                printf("[fsb] write inline: %s %s\n", err_name(g_status), err_name(rc));
                finish(1);
                return;
            }
            submit_write(g_fd[0], 0);
            return;
        }
        case 52: {
            if (g_status != 0) {
                printf("[fsb] write from buffer: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            g_written = g_reply[0];
            wasmos_fs_fd_req_t h;
            memset(&h, 0, sizeof(h)); /* SEEK_SET to 0 */
            h.fd = (uint32_t)g_fd[0];
            (void)submit(FS_IPC_SEEK_REQ, &h, sizeof(h), 0u);
            return;
        }
        case 53:
            if (g_status != 0) {
                printf("[fsb] seek: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            submit_read(g_fd[0], 512u, 1);
            return;
        case 54: {
            uint32_t n = g_status == 0 ? g_reply[0] : 0u;
            uint32_t want = (uint32_t)strlen(FSB_INLINE_TEXT) + FSB_BUF_BYTES;
            uint8_t got[512];
            int same =
                n == want &&
                wasmos_xfer_buffer_read(g_app, got, (int32_t)n, (int32_t)FSB_APP_OFFSET) == 0 &&
                memcmp(got, FSB_INLINE_TEXT, strlen(FSB_INLINE_TEXT)) == 0;
            for (uint32_t i = (uint32_t)strlen(FSB_INLINE_TEXT); same && i < n; ++i) {
                same = got[i] == pattern_at(i);
            }
            printf("[fsb] write inline=%u buffer=%u read=%u same=%d before=%d after=%d\n",
                   (unsigned)g_inline_len,
                   (unsigned)g_written,
                   (unsigned)n,
                   same,
                   app_filled(0u, FSB_APP_OFFSET),
                   app_filled(FSB_APP_OFFSET + n, FSB_APP_BYTES));
            wasmos_fs_fd_req_t h;
            memset(&h, 0, sizeof(h));
            h.fd = (uint32_t)g_fd[0];
            (void)submit(FS_IPC_CLOSE_REQ, &h, sizeof(h), 0u);
            return;
        }
        case 55:
            submit_path(FS_IPC_UNLINK_REQ, 0u);
            return;
        case 56:
            finish(0);
            return;

        /* symlink: SYMLINK, then STAT through the link with a result space
         * for its target; UNLINK it. */
        case 60:
            if (g_status != 0) {
                printf("[fsb] symlink: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            submit_path(FS_IPC_STAT_REQ, 128u);
            return;
        case 61: {
            char target[64];
            uint32_t n =
                g_result_len < sizeof(target) ? g_result_len : (uint32_t)sizeof(target) - 1u;
            memcpy(target, g_result, n);
            target[n] = '\0';
            printf("[fsb] symlink status=%s consumed=%u length=%u target=%s\n",
                   err_name(g_status),
                   (unsigned)g_reply[0],
                   (unsigned)g_reply[1],
                   target);
            submit_path(FS_IPC_UNLINK_REQ, 0u);
            return;
        }
        case 62:
            finish(0);
            return;

        /* rename: OPEN (created), RENAME while open, CLOSE, UNLINK. */
        case 70: {
            if (g_status != 0) {
                printf("[fsb] rename open: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            g_fd[0] = (int32_t)g_reply[0];
            char to[FSB_PATH_MAX];
            if (snprintf(to, sizeof(to), "%s2", g_path) >= (int)sizeof(to)) {
                finish(1);
                return;
            }
            submit_paths(FS_IPC_RENAME_REQ, g_path, to, 0u, 0u);
            return;
        }
        case 71: {
            printf("[fsb] rename status=%s\n", err_name(g_status));
            wasmos_fs_fd_req_t h;
            memset(&h, 0, sizeof(h));
            h.fd = (uint32_t)g_fd[0];
            (void)submit(FS_IPC_CLOSE_REQ, &h, sizeof(h), 0u);
            return;
        }
        case 72:
            submit_path(FS_IPC_UNLINK_REQ, 0u);
            return;
        case 73:
            finish(0);
            return;

        /* unmount: the refusal, then a READY the backend still answers. */
        case 80:
            g_first_status = g_status;
            (void)submit(FS_IPC_READY_REQ, 0, 0, 0u);
            return;
        case 81:
            printf(
                "[fsb] unmount status=%s then=%s\n", err_name(g_first_status), err_name(g_status));
            finish(0);
            return;

        /* stream: tags 1 and 2 READ (2 refused), 3 WRITEs inline and
         * completes 1; then 4 WRITEs from the data buffer and 5 READs into
         * the application buffer; CLOSE; then the opener record. */
        case 90: {
            if (g_status != 0) {
                printf("[fsb] stream open %s: %s\n", g_path, err_name(g_status));
                finish(1);
                return;
            }
            g_fd[0] = (int32_t)g_reply[0];
            int32_t rc = app_prepare();
            if (rc == 0) {
                rc = stream_data_prepare();
            }
            if (rc != 0) {
                printf("[fsb] stream buffers: %s\n", err_name(rc));
                finish(1);
                return;
            }
            wasmos_fs_fd_req_t h;
            memset(&h, 0, sizeof(h));
            h.fd = (uint32_t)g_fd[0];
            submit_tagged(1, FS_IPC_READ_REQ, &h, sizeof(h), 32u, 0u, 0u);
            submit_tagged(2, FS_IPC_READ_REQ, &h, sizeof(h), 32u, 0u, 0u);
            return;
        }
        case 91:
            if (!g_tag[2].done) {
                g_pc--;
                return;
            }
            submit_write_tagged(3, g_fd[0], FSB_STREAM_ONE);
            return;
        case 92: {
            if (!g_tag[1].done || !g_tag[3].done) {
                g_pc--;
                return;
            }
            wasmos_fs_fd_req_t h;
            memset(&h, 0, sizeof(h));
            h.fd = (uint32_t)g_fd[0];
            submit_write_tagged(4, g_fd[0], 0);
            submit_tagged(5, FS_IPC_READ_REQ, &h, sizeof(h), 0u, FSB_APP_OFFSET, 64u);
            return;
        }
        case 93: {
            if (!g_tag[4].done || !g_tag[5].done) {
                g_pc--;
                return;
            }
            wasmos_fs_fd_req_t h;
            memset(&h, 0, sizeof(h));
            h.fd = (uint32_t)g_fd[0];
            (void)submit(FS_IPC_CLOSE_REQ, &h, sizeof(h), 0u);
            return;
        }
        case 94: {
            char opener_path[FSB_PATH_MAX];
            if (snprintf(opener_path, sizeof(opener_path), "%s_opener", g_path) >=
                (int)sizeof(opener_path)) {
                finish(1);
                return;
            }
            submit_paths(FS_IPC_OPEN_REQ, opener_path, 0, 0u, 0u);
            return;
        }
        case 95: {
            if (g_status != 0) {
                printf("[fsb] stream opener open: %s\n", err_name(g_status));
                finish(1);
                return;
            }
            g_fd[1] = (int32_t)g_reply[0];
            wasmos_fs_fd_req_t h;
            memset(&h, 0, sizeof(h));
            h.fd = (uint32_t)g_fd[1];
            wasmos_sys_chan_target_t t = {
                (uint32_t)g_app, 0u, FSB_SNAP_OFFSET, 32u, WASMOS_SYS_CHAN_WRITE};
            if (wasmos_sys_chan_submit_to_cb(&g_chan[0],
                                             0,
                                             FS_IPC_READ_REQ,
                                             &h,
                                             (uint32_t)sizeof(h),
                                             &t,
                                             FSB_DEADLINE_MS,
                                             0,
                                             on_request,
                                             0) != 0) {
                finish(1);
            }
            return;
        }
        case 96: {
            uint32_t n = g_status == 0 ? g_reply[0] : 0u;
            uint32_t second = g_tag[5].status == 0 ? g_tag[5].reply[0] : 0u;
            char second_text[32];
            app_text(FSB_APP_OFFSET, second, second_text, sizeof(second_text));
            app_text(FSB_SNAP_OFFSET, n, g_opener_text, sizeof(g_opener_text));
            printf("[fsb] stream busy=%s write=%u first=%s lent=%u second=%s before=%d "
                   "between=%d opener=%s after=%d\n",
                   err_name(g_tag[2].status),
                   (unsigned)(g_tag[3].status == 0 ? g_tag[3].reply[0] : 0u),
                   g_tag[1].status == 0 ? g_tag[1].text : err_name(g_tag[1].status),
                   (unsigned)(g_tag[4].status == 0 ? g_tag[4].reply[0] : 0u),
                   second_text,
                   app_filled(0u, FSB_APP_OFFSET),
                   app_filled(FSB_APP_OFFSET + second, FSB_SNAP_OFFSET),
                   n ? g_opener_text : err_name(g_status),
                   app_filled(FSB_SNAP_OFFSET + n, FSB_APP_BYTES));
            wasmos_fs_fd_req_t h;
            memset(&h, 0, sizeof(h));
            h.fd = (uint32_t)g_fd[1];
            (void)submit(FS_IPC_CLOSE_REQ, &h, sizeof(h), 0u);
            return;
        }
        case 97:
            finish(0);
            return;
        default:
            finish(1);
            return;
        }
    }
}

/* --- discovery and the loop -------------------------------------------------- */

static int32_t lookup_send(int32_t* out_bid) {
    const char name[] = FSMGR_BACKEND_CLASS;
    int32_t bid = wasmos_xfer_buffer_acquire(FSB_PROVIDERS * (int32_t)sizeof(svc_class_entry_t));
    if (bid < 0) {
        return bid;
    }
    if (wasmos_xfer_buffer_write(bid, name, (int32_t)sizeof(name), 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_BUFFER;
    }
    *out_bid = bid;
    return wasmos_ipc_send(g_proc_endpoint,
                           g_endpoint,
                           SVC_IPC_LOOKUP_CLASS_REQ,
                           FSB_LOOKUP_REQUEST,
                           bid,
                           FSB_PROVIDERS,
                           0,
                           0);
}

/* The class lookup answered: pick the provider with g_instance. */
static int lookup_take(const wasmos_ipc_message_t* m, int32_t bid) {
    svc_class_entry_t e[FSB_PROVIDERS];
    int32_t n = m->arg0 < FSB_PROVIDERS ? m->arg0 : FSB_PROVIDERS;
    if (m->type != SVC_IPC_LOOKUP_CLASS_RESP || n <= 0 ||
        wasmos_xfer_buffer_read(bid, e, n * (int32_t)sizeof(e[0]), 0) != 0) {
        return 0;
    }
    for (int32_t i = 0; i < n; ++i) {
        if (e[i].instance == g_instance) {
            g_backend = e[i].endpoint;
            return 1;
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    static const struct {
        const char* name;
        fsb_case_t c;
    } cases[] = {
        {"info", FSB_CASE_INFO},
        {"read", FSB_CASE_READ},
        {"readdir", FSB_CASE_READDIR},
        {"badreq", FSB_CASE_BADREQ},
        {"pool", FSB_CASE_POOL},
        {"write", FSB_CASE_WRITE},
        {"symlink", FSB_CASE_SYMLINK},
        {"rename", FSB_CASE_RENAME},
        {"unmount", FSB_CASE_UNMOUNT},
        {"stream", FSB_CASE_STREAM},
    };
    int known = 0;
    if (argc >= 3) {
        for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            if (strcmp(argv[1], cases[i].name) == 0) {
                g_case = cases[i].c;
                known = 1;
            }
        }
    }
    if (!known) {
        printf("usage: fsb_probe info|read|readdir|badreq|pool|write|symlink|rename|unmount|stream "
               "<instance-hex> [path]\n");
        return 2;
    }
    g_instance = (uint32_t)strtol(argv[2], 0, 16);
    g_path = argc >= 4 ? argv[3] : "";

    g_proc_endpoint = wasmos_startup_proc_endpoint();
    g_endpoint = wasmos_ipc_create_endpoint();
    if (g_proc_endpoint < 0 || g_endpoint < 0 ||
        wasmos_sys_chan_client_init(&g_cl, (uint32_t)g_endpoint) != 0) {
        printf("[fsb] no endpoints\n");
        return 1;
    }
    int32_t sel = wasmos_ipc_select_create();
    if (sel < 0 || wasmos_ipc_select_add(sel, g_endpoint) != 0 ||
        wasmos_ipc_select_add(sel, (int32_t)g_cl.doorbell) != 0) {
        printf("[fsb] no select set\n");
        return 1;
    }
    int32_t bid = -1;
    int32_t rc = lookup_send(&bid);
    if (rc != 0) {
        printf("[fsb] class lookup not sent: %s\n", err_name(rc));
        return 1;
    }
    for (;;) {
        wasmos_sys_chan_client_poll(&g_cl);
        if (g_finished) {
            break;
        }
        int32_t ready = wasmos_ipc_select_wait_timeout(sel, 100);
        if (ready != g_endpoint) {
            continue;
        }
        wasmos_ipc_message_t m;
        if (wasmos_ipc_recv_message(g_endpoint, &m) < 0) {
            continue;
        }
        if (m.type == WASMOS_IPC_HANGUP) {
            wasmos_sys_chan_msg_t cm = {(uint32_t)m.type,
                                        (uint32_t)m.source,
                                        (uint32_t)m.arg0,
                                        (uint32_t)m.arg1,
                                        (uint32_t)m.arg2,
                                        (uint32_t)m.arg3};
            (void)wasmos_sys_chan_client_on_message(&g_cl, &cm);
        } else if (m.request_id == FSB_LOOKUP_REQUEST && bid >= 0) {
            int found = lookup_take(&m, bid);
            (void)wasmos_xfer_buffer_release(bid);
            bid = -1;
            if (!found) {
                printf("[fsb] no fs.backend with instance 0x%x\n", (unsigned)g_instance);
                return 1;
            }
            advance();
        }
    }
    return g_exit;
}

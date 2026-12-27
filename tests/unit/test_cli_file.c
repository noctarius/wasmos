/* test_cli_file.c - the shell's filesystem jobs and PATH lookup
 * (src/services/cli/cli_file.c), against a scripted fs-manager.
 *
 * cli_file.c is compiled on the host over the libsys FS futures
 * (ipc_future_wasm.c, coroutines_wasm.c, coroutines_core.c) and the shell's
 * event loop, and the
 * host calls it reaches are defined here. The fake kernel holds one queue, the
 * shell's endpoint. A request sent to the live fs-manager is answered at once,
 * except a READ of a stream file, which waits until the case types input (as
 * /dev/tty's does). fs-manager can end, and be registered again at another
 * endpoint: a send to an ended one fails with WASMOS_NOENT, and its hangup
 * reaches the shell when the shell awaits it (ipc_peer_await) or it had sent
 * there (docs/architecture/09-process-and-ipc.md, "Peer Hangup").
 *
 * Regression: #817 -- the shell resolved fs-manager's endpoint once and kept
 * it, so after fs-manager restarted at a new endpoint every job went to the
 * dead one, and a job whose fs-manager had already ended failed with
 * WASMOS_ERR_FS_BACKEND_IPC instead of WASMOS_PEER_GONE. A job resolves the
 * endpoint and awaits it when it starts, as libc does per call.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cli_file.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos_driver_abi.h"
#include "test_shuffle.h"

#define SHELL_EP 12
#define FS_EP_FIRST 11
#define FS_EP_SECOND 21
#define QUEUE_MAX 32
#define BUFFERS 8
#define BUFFER_SIZE 4096
#define FILES 8
#define FDS 8
/* The source of a kernel-owed message (IPC_ENDPOINT_NONE, src/kernel/include/ipc.h). */
#define KERNEL_SOURCE 0xFFFFFFFFu
/* What a wait answers when nothing can end it. */
#define NOTHING_WILL_COME WASMOS_ERR_LIBSYS_NO_REPLY

/* ---------------------------------------------------------- fake kernel */

static wasmos_ipc_message_t g_queue[QUEUE_MAX];
static int g_head;
static int g_count;

/* fs-manager's endpoint as the process manager knows it (wasmos_fs_endpoint),
 * and the ended ones. */
static int32_t g_fs_ep;
static int32_t g_ended[4];
static int g_ended_n;
/* The endpoints the shell awaits, and those fs-manager has sent to it from. */
static int32_t g_awaited[4];
static int g_awaited_n;
static int32_t g_sent_from[4];
static int g_sent_from_n;

/* Requests fs-manager received, by type, and the endpoint each went to. */
static int g_opens;
static int g_reads;
static int g_closes;
static int32_t g_last_dest;
/* The shell's own commands (CHDIR, READDIR) fs-manager has received; it
 * answers none of them, so each stays in flight. */
static int g_dir_requests;

/* Transfer buffers: what the shell wrote, and what fs-manager answers with. */
static struct {
    int used;
    char bytes[BUFFER_SIZE];
} g_buf[BUFFERS];

/* The files fs-manager serves: a path and either its text or the code its open
 * fails with. A stream file's reads wait for typed input. */
static struct {
    char path[96];
    const char* text;
    int32_t open_error;
    int stream;
} g_files[FILES];
static int g_files_n;

static struct {
    int file;
    uint32_t pos;
    int open;
} g_fds[FDS];

/* A stream's typed input not yet read, and the READ waiting for it. */
static char g_typed[256];
static uint32_t g_typed_len;
static wasmos_ipc_message_t g_held_read;
static int g_holding_read;

/* A full fs-manager queue: OPENs of `g_full_path` and READs answer WASMOS_FULL
 * at the send while their count lasts. `g_full_hits` counts those answers. */
static char g_full_path[96];
static int g_full_opens;
static int g_full_reads;
static int g_full_hits;

static int is_ended(int32_t ep) {
    for (int i = 0; i < g_ended_n; ++i) {
        if (g_ended[i] == ep) {
            return 1;
        }
    }
    return 0;
}

static int in_list(const int32_t* list, int n, int32_t ep) {
    for (int i = 0; i < n; ++i) {
        if (list[i] == ep) {
            return 1;
        }
    }
    return 0;
}

static void fake_reset(void) {
    memset(g_queue, 0, sizeof(g_queue));
    g_head = 0;
    g_count = 0;
    g_fs_ep = FS_EP_FIRST;
    g_ended_n = 0;
    g_awaited_n = 0;
    g_sent_from_n = 0;
    g_opens = 0;
    g_reads = 0;
    g_closes = 0;
    g_last_dest = -1;
    memset(g_buf, 0, sizeof(g_buf));
    memset(g_files, 0, sizeof(g_files));
    g_files_n = 0;
    memset(g_fds, 0, sizeof(g_fds));
    g_typed_len = 0;
    g_holding_read = 0;
    g_dir_requests = 0;
    g_full_path[0] = '\0';
    g_full_opens = 0;
    g_full_reads = 0;
    g_full_hits = 0;
}

static void add_file(const char* path, const char* text, int32_t open_error, int stream) {
    snprintf(g_files[g_files_n].path, sizeof(g_files[g_files_n].path), "%s", path);
    g_files[g_files_n].text = text;
    g_files[g_files_n].open_error = open_error;
    g_files[g_files_n].stream = stream;
    g_files_n++;
}

static void push(const wasmos_ipc_message_t* m) {
    if (g_count < QUEUE_MAX) {
        g_queue[(g_head + g_count) % QUEUE_MAX] = *m;
        g_count++;
    }
}

static int take(wasmos_ipc_message_t* out) {
    if (g_count == 0) {
        return 0;
    }
    *out = g_queue[g_head];
    g_head = (g_head + 1) % QUEUE_MAX;
    g_count--;
    return 1;
}

static void fs_reply(int32_t from, int32_t type, int32_t request_id, int32_t arg0) {
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = (uint32_t)type;
    m.request_id = (uint32_t)request_id;
    m.arg0 = (uint32_t)arg0;
    m.source = (uint32_t)from;
    m.destination = SHELL_EP;
    push(&m);
    if (!in_list(g_sent_from, g_sent_from_n, from) && g_sent_from_n < 4) {
        g_sent_from[g_sent_from_n++] = from;
    }
}

/* Answer a READ of descriptor slot `fd` from the bytes `avail` holds. */
static void fs_answer_read(const wasmos_ipc_message_t* req, const char* avail, uint32_t len) {
    const int32_t want = (int32_t)req->arg1;
    const int32_t bid = (int32_t)req->arg2;
    const uint32_t n = len < (uint32_t)want ? len : (uint32_t)want;
    memcpy(g_buf[bid].bytes, avail, n);
    fs_reply((int32_t)req->destination, FS_IPC_RESP, (int32_t)req->request_id, (int32_t)n);
}

static void fs_serve(const wasmos_ipc_message_t* req) {
    const int32_t id = (int32_t)req->request_id;
    const int32_t from = (int32_t)req->destination;
    switch (req->type) {
    case FS_IPC_OPEN_REQ: {
        const char* path = g_buf[(int32_t)req->arg2].bytes;
        g_opens++;
        for (int i = 0; i < g_files_n; ++i) {
            if (strcmp(g_files[i].path, path) != 0) {
                continue;
            }
            if (g_files[i].open_error != 0) {
                fs_reply(from, FS_IPC_ERROR, id, g_files[i].open_error);
                return;
            }
            for (int fd = 3; fd < FDS; ++fd) {
                if (!g_fds[fd].open) {
                    g_fds[fd].open = 1;
                    g_fds[fd].file = i;
                    g_fds[fd].pos = 0;
                    fs_reply(from, FS_IPC_RESP, id, fd);
                    return;
                }
            }
        }
        fs_reply(from, FS_IPC_ERROR, id, WASMOS_ERR_FS_NOT_FOUND);
        return;
    }
    case FS_IPC_READ_REQ: {
        const int32_t fd = (int32_t)req->arg0;
        g_reads++;
        if (fd < 3 || fd >= FDS || !g_fds[fd].open) {
            fs_reply(from, FS_IPC_ERROR, id, WASMOS_ERR_FS_BAD_FD);
            return;
        }
        if (g_files[g_fds[fd].file].stream) {
            if (g_typed_len == 0) {
                g_held_read = *req;
                g_holding_read = 1;
                return;
            }
            fs_answer_read(req, g_typed, g_typed_len);
            g_typed_len = 0;
            return;
        }
        const char* text = g_files[g_fds[fd].file].text;
        const uint32_t total = (uint32_t)strlen(text);
        const uint32_t left = total - g_fds[fd].pos;
        const uint32_t want = (uint32_t)req->arg1;
        const uint32_t n = left < want ? left : want;
        fs_answer_read(req, text + g_fds[fd].pos, n);
        g_fds[fd].pos += n;
        return;
    }
    case FS_IPC_CLOSE_REQ: {
        const int32_t fd = (int32_t)req->arg0;
        g_closes++;
        if (fd >= 3 && fd < FDS) {
            g_fds[fd].open = 0;
        }
        /* A READ waiting on the descriptor fails, as sysfs fails it
         * (docs/architecture/40-sysfs.md, "CLOSE"). */
        if (g_holding_read && (int32_t)g_held_read.arg0 == fd) {
            g_holding_read = 0;
            fs_reply(from, FS_IPC_ERROR, (int32_t)g_held_read.request_id, WASMOS_ERR_FS_BAD_FD);
        }
        fs_reply(from, FS_IPC_RESP, id, 0);
        return;
    }
    case FS_IPC_CHDIR_REQ:
    case FS_IPC_READDIR_REQ:
        g_dir_requests++;
        return;
    default:
        fs_reply(from, FS_IPC_ERROR, id, WASMOS_ERR_FS_BAD_ARGS);
    }
}

/* The case types `text` on the stream's terminal: a READ waiting for it is
 * answered. */
static void type_input(const char* text) {
    const uint32_t len = (uint32_t)strlen(text);
    memcpy(g_typed + g_typed_len, text, len);
    g_typed_len += len;
    if (g_holding_read) {
        g_holding_read = 0;
        fs_answer_read(&g_held_read, g_typed, g_typed_len);
        g_typed_len = 0;
    }
}

/* fs-manager ends. Its hangup is owed to the shell when the shell awaits it or
 * it had sent there. */
static void fs_end(void) {
    wasmos_ipc_message_t m;
    const int32_t ep = g_fs_ep;
    g_ended[g_ended_n++] = ep;
    g_holding_read = 0;
    if (!in_list(g_awaited, g_awaited_n, ep) && !in_list(g_sent_from, g_sent_from_n, ep)) {
        return;
    }
    memset(&m, 0, sizeof(m));
    m.type = WASMOS_IPC_HANGUP;
    m.source = KERNEL_SOURCE;
    m.destination = SHELL_EP;
    m.arg0 = (uint32_t)ep;
    push(&m);
}

/* fs-manager is registered again at `ep`, with its descriptors gone. */
static void fs_restart(int32_t ep) {
    g_fs_ep = ep;
    memset(g_fds, 0, sizeof(g_fds));
}

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    wasmos_ipc_message_t m;
    if ((dest != FS_EP_FIRST && dest != FS_EP_SECOND) || is_ended(dest) || dest != g_fs_ep) {
        return WASMOS_NOENT;
    }
    if (type == FS_IPC_OPEN_REQ && g_full_opens > 0 && strcmp(g_buf[a2].bytes, g_full_path) == 0) {
        g_full_opens--;
        g_full_hits++;
        return WASMOS_FULL;
    }
    if (type == FS_IPC_READ_REQ && g_full_reads > 0) {
        g_full_reads--;
        g_full_hits++;
        return WASMOS_FULL;
    }
    memset(&m, 0, sizeof(m));
    m.type = (uint32_t)type;
    m.request_id = (uint32_t)request_id;
    m.source = (uint32_t)src;
    m.destination = (uint32_t)dest;
    m.arg0 = (uint32_t)a0;
    m.arg1 = (uint32_t)a1;
    m.arg2 = (uint32_t)a2;
    m.arg3 = (uint32_t)a3;
    g_last_dest = dest;
    fs_serve(&m);
    return 0;
}

int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    if (endpoint != SHELL_EP) {
        return WASMOS_NOENT;
    }
    return take(out) ? 1 : NOTHING_WILL_COME;
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return endpoint == SHELL_EP ? take(out) : 0;
}

int32_t wasmos_ipc_create_endpoint(void) {
    return SHELL_EP;
}

int32_t wasmos_fs_endpoint(void) {
    return g_fs_ep;
}

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    if (is_ended(awaited)) {
        return WASMOS_NOENT;
    }
    if (waiter == SHELL_EP && !in_list(g_awaited, g_awaited_n, awaited) && g_awaited_n < 4) {
        g_awaited[g_awaited_n++] = awaited;
    }
    return 0;
}

int32_t wasmos_ipc_select_create(void) {
    return 1;
}

int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    (void)sel;
    return endpoint == SHELL_EP ? 0 : WASMOS_NOENT;
}

int32_t wasmos_ipc_select_destroy(int32_t sel) {
    (void)sel;
    return 0;
}

int32_t wasmos_ipc_select_wait(int32_t sel) {
    (void)sel;
    return g_count > 0 ? SHELL_EP : NOTHING_WILL_COME;
}

int32_t wasmos_ipc_select_wait_timeout(int32_t sel, int32_t timeout_ms) {
    (void)timeout_ms;
    return wasmos_ipc_select_wait(sel);
}

int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    (void)sel;
    (void)len;
    (void)timeout_ms;
    if (g_count == 0) {
        return NOTHING_WILL_COME;
    }
    return endpoint == SHELL_EP && take(out) ? 1 : 0;
}

int32_t wasmos_sched_yield(void) {
    return 0;
}

/* The loops here take no doorbell: a notification endpoint is never
 * raised. */
int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    return 0;
}

/* The loops here arm no timer, so the clock never has to move. */
int32_t wasmos_sched_ticks(void) {
    return 0;
}

int32_t wasmos_xfer_buffer_size(void) {
    return BUFFER_SIZE;
}

int32_t wasmos_xfer_buffer_acquire(int32_t size) {
    if (size <= 0 || size > BUFFER_SIZE) {
        return WASMOS_INVAL;
    }
    for (int i = 1; i < BUFFERS; ++i) {
        if (!g_buf[i].used) {
            g_buf[i].used = 1;
            memset(g_buf[i].bytes, 0, sizeof(g_buf[i].bytes));
            return i;
        }
    }
    return WASMOS_NOMEM;
}

int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    (void)grantee;
    (void)buffer_id;
    (void)flags;
    return 1;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    memcpy(g_buf[buffer_id].bytes + offset, src, (size_t)len);
    return 0;
}

int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    memcpy(dst, g_buf[buffer_id].bytes + offset, (size_t)len);
    return 0;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    g_buf[buffer_id].used = 0;
    return 0;
}

/* --------------------------------------------------------- the shell's side */

static wasmos_sys_event_loop_t g_loop;

/* What a job reported. */
static struct {
    int opened;
    int32_t open_status;
    int reads;
    int32_t last_read;
    char text[4096];
    uint32_t text_len;
    int closed;
    int read_on; /* ask for the next chunk after each one, to the end */
} g_seen;

static void seen_opened(cli_file_job_t* job, int32_t status) {
    g_seen.opened++;
    g_seen.open_status = status;
    if (status == 0 && g_seen.read_on) {
        (void)cli_file_read(job);
    }
}

static void seen_read(cli_file_job_t* job, int32_t len) {
    g_seen.reads++;
    g_seen.last_read = len;
    if (len > 0) {
        memcpy(g_seen.text + g_seen.text_len, job->chunk, (size_t)len);
        g_seen.text_len += (uint32_t)len;
        g_seen.text[g_seen.text_len] = '\0';
        if (g_seen.read_on) {
            (void)cli_file_read(job);
        }
    }
}

static void seen_closed(cli_file_job_t* job) {
    (void)job;
    g_seen.closed++;
}

static const cli_file_ops_t k_ops = {
    .opened = seen_opened,
    .read = seen_read,
    .closed = seen_closed,
};

static cli_file_job_t g_job;

static void shell_reset(void) {
    fake_reset();
    memset(&g_seen, 0, sizeof(g_seen));
    memset(&g_job, 0, sizeof(g_job));
    wasmos_sys_event_loop_init(&g_loop, SHELL_EP, 0xC000);
    cli_file_bind(&g_loop, SHELL_EP);
}

/* The shell's main loop, briefly: report what settled, deliver what arrived,
 * until nothing moves. */
static void run_job(cli_file_job_t* job) {
    for (int i = 0; i < 200; ++i) {
        if (cli_file_step(job)) {
            continue;
        }
        if (wasmos_sys_event_loop_drain(&g_loop, 4) <= 0) {
            return;
        }
    }
}

/* Open `path` and run the job until nothing moves; the open's outcome, from
 * either the call or ops->opened. */
static int32_t open_and_run(const char* path) {
    const int32_t rc = cli_file_open(&g_job, path, &k_ops, 0);
    if (rc != 0) {
        return rc;
    }
    run_job(&g_job);
    return g_seen.opened ? g_seen.open_status : 1;
}

/* ---------------------------------------------------------------- cases */

/* Regression: #817. A read that finds fs-manager's queue full is sent again:
 * the reader sees the whole file, not WASMOS_FULL. */
static int test_a_full_queue_on_a_read_is_sent_again(void) {
    shell_reset();
    add_file("/f.rc", "echo one\necho two\n", 0, 0);
    g_seen.read_on = 1;
    g_full_reads = 2;
    if (open_and_run("/f.rc") != 0) {
        return __LINE__;
    }
    if (g_seen.last_read != 0 || strcmp(g_seen.text, "echo one\necho two\n") != 0) {
        return __LINE__;
    }
    if (g_full_hits != 2) {
        return __LINE__;
    }
    return 0;
}

/* A file is read a chunk per request, in order, to its end, and closed. */
static int test_a_file_is_read_to_its_end(void) {
    static char text[2500];
    shell_reset();
    memset(text, 'a', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    text[1500] = 'b';
    add_file("/f.rc", text, 0, 0);
    g_seen.read_on = 1;
    if (open_and_run("/f.rc") != 0) {
        return __LINE__;
    }
    if (g_seen.reads != 4 || g_seen.last_read != 0 || g_seen.text_len != sizeof(text) - 1 ||
        strcmp(g_seen.text, text) != 0) {
        return __LINE__;
    }
    cli_file_close(&g_job);
    run_job(&g_job);
    if (g_seen.closed != 1 || g_closes != 1 || g_job.stage != CLI_FILE_IDLE) {
        return __LINE__;
    }
    return 0;
}

/* An open fs-manager refuses reports its code and leaves the job idle. */
static int test_an_open_that_fails_reports_its_code(void) {
    shell_reset();
    add_file("/locked", 0, WASMOS_ERR_FS_IO, 0);
    if (open_and_run("/locked") != WASMOS_ERR_FS_IO || g_job.stage != CLI_FILE_IDLE) {
        return __LINE__;
    }
    if (open_and_run("/absent") != WASMOS_ERR_FS_NOT_FOUND) {
        return __LINE__;
    }
    return 0;
}

/* Each chunk of a stream is reported when it arrives, before the stream ends:
 * a read waits for input, and the job reports nothing until it comes. */
static int test_a_stream_reports_each_chunk_as_it_arrives(void) {
    shell_reset();
    add_file("/dev/tty", 0, 0, 1);
    if (open_and_run("/dev/tty") != 0 || cli_file_read(&g_job) != 0) {
        return __LINE__;
    }
    run_job(&g_job);
    if (g_seen.reads != 0 || g_job.stage != CLI_FILE_READING) {
        return __LINE__;
    }
    type_input("echo one\n");
    run_job(&g_job);
    if (g_seen.reads != 1 || strcmp(g_seen.text, "echo one\n") != 0) {
        return __LINE__;
    }
    return 0;
}

/* A close does not wait for a read that waits for input: it is sent at once,
 * the read's answer is discarded, and the job ends idle. */
static int test_a_close_overtakes_a_waiting_read(void) {
    shell_reset();
    add_file("/dev/tty", 0, 0, 1);
    if (open_and_run("/dev/tty") != 0 || cli_file_read(&g_job) != 0) {
        return __LINE__;
    }
    run_job(&g_job);
    cli_file_close(&g_job);
    run_job(&g_job);
    if (g_closes != 1 || g_seen.closed != 1 || g_seen.reads != 0 || g_job.stage != CLI_FILE_IDLE) {
        return __LINE__;
    }
    /* Nothing of the job is left on the loop to be reported as unclaimed. */
    for (int i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        if (g_loop.intents[i].in_use) {
            return __LINE__;
        }
    }
    return 0;
}

/* A close asked for while the open is in flight closes the file once it
 * opens, and reports only closed. */
static int test_a_close_during_the_open_closes_what_opens(void) {
    shell_reset();
    add_file("/f.rc", "x\n", 0, 0);
    if (cli_file_open(&g_job, "/f.rc", &k_ops, 0) != 0) {
        return __LINE__;
    }
    cli_file_close(&g_job);
    run_job(&g_job);
    if (g_seen.opened != 0 || g_seen.closed != 1 || g_closes != 1) {
        return __LINE__;
    }
    return 0;
}

/* fs-manager's end, delivered as its hangup while a read waits, rejects the
 * read with WASMOS_PEER_GONE: the shell's loop dispatches the hangup, and the
 * IPC-future bridge rejects the read's future. */
static int test_a_hangup_rejects_the_waiting_read(void) {
    shell_reset();
    add_file("/dev/tty", 0, 0, 1);
    if (open_and_run("/dev/tty") != 0 || cli_file_read(&g_job) != 0) {
        return __LINE__;
    }
    run_job(&g_job);
    fs_end();
    run_job(&g_job);
    if (g_seen.reads != 1 || g_seen.last_read != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    return 0;
}

/* What fs-manager's answer to one of the shell's own commands carried, as
 * cli_file_fs_send's on_reply saw it. */
static struct {
    int calls;
    wasmos_ipc_message_t reply;
} g_dir_reply;

static void on_dir_reply(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    g_dir_reply.calls++;
    g_dir_reply.reply = *reply;
}

/* Regression: #798. fs-manager ends while a cd or ls of the shell's own is in
 * flight: the command's answer cannot come, so it completes as an
 * FS_IPC_ERROR carrying WASMOS_PEER_GONE, once, and the shell's prompt can
 * return. */
static int test_a_hangup_completes_a_shell_command_in_flight(void) {
    static const int32_t kinds[] = {FS_IPC_CHDIR_REQ, FS_IPC_READDIR_REQ};
    for (int k = 0; k < 2; ++k) {
        shell_reset();
        memset(&g_dir_reply, 0, sizeof(g_dir_reply));
        const int32_t ep = cli_file_fs_endpoint();
        if (ep < 0 || cli_file_fs_send(ep, kinds[k], 1, 0, 0, 0, on_dir_reply) != 0 ||
            g_dir_requests != 1) {
            return __LINE__;
        }
        run_job(&g_job);
        if (g_dir_reply.calls != 0) {
            return __LINE__;
        }
        fs_end();
        run_job(&g_job);
        if (g_dir_reply.calls != 1 || g_dir_reply.reply.type != FS_IPC_ERROR ||
            (int32_t)g_dir_reply.reply.arg0 != WASMOS_PEER_GONE) {
            return __LINE__;
        }
    }
    return 0;
}

/* A hangup of another endpoint changes nothing. */
static int test_a_hangup_of_another_peer_is_ignored(void) {
    shell_reset();
    add_file("/dev/tty", 0, 0, 1);
    if (open_and_run("/dev/tty") != 0 || cli_file_read(&g_job) != 0) {
        return __LINE__;
    }
    run_job(&g_job);
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = WASMOS_IPC_HANGUP;
    m.source = KERNEL_SOURCE;
    m.destination = SHELL_EP;
    m.arg0 = 99u;
    push(&m);
    run_job(&g_job);
    if (g_seen.reads != 0 || g_job.stage != CLI_FILE_READING) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #817. A job started after fs-manager ended reports
 * WASMOS_PEER_GONE, the code a lost fs-manager has everywhere else. */
static int test_a_job_after_fs_manager_ended_is_peer_gone(void) {
    shell_reset();
    add_file("/f.rc", "x\n", 0, 0);
    if (open_and_run("/f.rc") != 0) {
        return __LINE__;
    }
    cli_file_close(&g_job);
    run_job(&g_job);
    fs_end();
    memset(&g_seen, 0, sizeof(g_seen));
    if (open_and_run("/f.rc") != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #817. A job goes to the fs-manager registered when it starts: a
 * restarted fs-manager at a new endpoint serves the next job. */
static int test_a_job_goes_to_the_current_fs_manager(void) {
    shell_reset();
    add_file("/f.rc", "x\n", 0, 0);
    if (open_and_run("/f.rc") != 0 || g_last_dest != FS_EP_FIRST) {
        return __LINE__;
    }
    cli_file_close(&g_job);
    run_job(&g_job);
    fs_end();
    fs_restart(FS_EP_SECOND);
    memset(&g_seen, 0, sizeof(g_seen));
    if (open_and_run("/f.rc") != 0 || g_last_dest != FS_EP_SECOND) {
        return __LINE__;
    }
    /* Its end is reported to the shell: the shell awaits it. */
    if (!in_list(g_awaited, g_awaited_n, FS_EP_SECOND)) {
        return __LINE__;
    }
    return 0;
}

/* --- PATH lookup --- */

static cli_lookup_t g_lookup;
static struct {
    int done;
    int32_t status;
    char path[96];
} g_found;

static void lookup_done(void* user, int32_t status, const char* path) {
    (void)user;
    g_found.done++;
    g_found.status = status;
    snprintf(g_found.path, sizeof(g_found.path), "%s", path ? path : "");
}

static void lookup_reset(void) {
    shell_reset();
    memset(&g_lookup, 0, sizeof(g_lookup));
    memset(&g_found, 0, sizeof(g_found));
}

static void run_lookup(void) {
    for (int i = 0; i < 200; ++i) {
        if (cli_lookup_step(&g_lookup)) {
            continue;
        }
        if (wasmos_sys_event_loop_drain(&g_loop, 4) <= 0) {
            return;
        }
    }
}

/* The first $PATH directory holding the name is the answer; the candidate it
 * opened is closed before it is reported, and `done` never runs from begin. */
static int test_the_lookup_finds_the_first_path_directory_holding_it(void) {
    lookup_reset();
    add_file("/b/tool", "", 0, 0);
    add_file("/c/tool", "", 0, 0);
    if (cli_lookup_begin(&g_lookup, "tool", "/a:/b/:/c", "/home", lookup_done, 0) != 0 ||
        g_found.done != 0) {
        return __LINE__;
    }
    run_lookup();
    if (g_found.done != 1 || g_found.status != 0 || strcmp(g_found.path, "/b/tool") != 0) {
        return __LINE__;
    }
    if (g_opens != 2 || g_closes != 1 || g_lookup.active) {
        return __LINE__;
    }
    return 0;
}

/* After $PATH the working directory is probed. */
static int test_the_lookup_falls_back_to_the_working_directory(void) {
    lookup_reset();
    add_file("/home/tool", "", 0, 0);
    if (cli_lookup_begin(&g_lookup, "tool", "/a", "/home", lookup_done, 0) != 0) {
        return __LINE__;
    }
    run_lookup();
    if (g_found.status != 0 || strcmp(g_found.path, "/home/tool") != 0) {
        return __LINE__;
    }
    return 0;
}

/* A name found nowhere is WASMOS_ERR_FS_NOT_FOUND. A probe that fails for
 * any other reason than the file being absent ends the lookup with that
 * reason (Regression: #817): going on to the next directory could run a
 * same-named program the failed directory shadows. */
static int test_the_lookup_stops_at_the_first_hard_reason(void) {
    lookup_reset();
    if (cli_lookup_begin(&g_lookup, "tool", "/a:/b", "/", lookup_done, 0) != 0) {
        return __LINE__;
    }
    run_lookup();
    if (g_found.done != 1 || g_found.status != WASMOS_ERR_FS_NOT_FOUND || g_opens != 3) {
        return __LINE__;
    }
    lookup_reset();
    add_file("/b/tool", 0, WASMOS_ERR_FS_IO, 0);
    add_file("/c/tool", 0, WASMOS_ERR_FS_NO_FD, 0);
    if (cli_lookup_begin(&g_lookup, "tool", "/a:/b:/c", "/", lookup_done, 0) != 0) {
        return __LINE__;
    }
    run_lookup();
    if (g_found.status != WASMOS_ERR_FS_IO || g_opens != 2) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #817. A full fs-manager queue is a moment's congestion: the
 * probe it refused is sent again, and the first $PATH match is the answer,
 * not a later directory's same-named file. */
static int test_a_full_queue_on_a_probe_is_sent_again(void) {
    lookup_reset();
    add_file("/b/tool", "", 0, 0);
    add_file("/c/tool", "", 0, 0);
    snprintf(g_full_path, sizeof(g_full_path), "%s", "/b/tool");
    g_full_opens = 3;
    if (cli_lookup_begin(&g_lookup, "tool", "/a:/b:/c", "/", lookup_done, 0) != 0) {
        return __LINE__;
    }
    run_lookup();
    if (g_found.done != 1 || g_found.status != 0 || strcmp(g_found.path, "/b/tool") != 0) {
        return __LINE__;
    }
    if (g_full_hits != 3) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #817. A queue that stays full for WASMOS_SYS_FS_SEND_RETRY_LIMIT
 * sends ends the probe with a packed code, and the lookup stops there. */
static int test_a_queue_that_stays_full_ends_the_lookup(void) {
    lookup_reset();
    add_file("/b/tool", "", 0, 0);
    add_file("/c/tool", "", 0, 0);
    snprintf(g_full_path, sizeof(g_full_path), "%s", "/b/tool");
    g_full_opens = WASMOS_SYS_FS_SEND_RETRY_LIMIT + 10;
    if (cli_lookup_begin(&g_lookup, "tool", "/a:/b:/c", "/", lookup_done, 0) != 0) {
        return __LINE__;
    }
    for (int i = 0; i < WASMOS_SYS_FS_SEND_RETRY_LIMIT + 50 && !g_found.done; ++i) {
        run_lookup();
    }
    if (g_found.done != 1 || g_found.status != WASMOS_ERR_FS_BACKEND_IPC) {
        return __LINE__;
    }
    if (g_full_hits != WASMOS_SYS_FS_SEND_RETRY_LIMIT || g_opens != 1) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #817. A lookup after fs-manager ended names that: its reason is
 * WASMOS_PEER_GONE, not WASMOS_ERR_FS_BACKEND_IPC. */
static int test_the_lookup_reports_a_lost_fs_manager(void) {
    lookup_reset();
    fs_end();
    if (cli_lookup_begin(&g_lookup, "tool", "/a", "/", lookup_done, 0) != 0) {
        return __LINE__;
    }
    run_lookup();
    if (g_found.done != 1 || g_found.status != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    return 0;
}

/* A second lookup while one is active is refused. */
static int test_one_lookup_at_a_time(void) {
    lookup_reset();
    if (cli_lookup_begin(&g_lookup, "tool", "/a", "/", lookup_done, 0) != 0 ||
        cli_lookup_begin(&g_lookup, "other", "/a", "/", lookup_done, 0) != WASMOS_AGAIN) {
        return __LINE__;
    }
    run_lookup();
    return g_found.done == 1 ? 0 : __LINE__;
}

int main(void) {
    static const wasmos_test_case_t k_cases[] = {
        WASMOS_TEST_CASE(test_a_file_is_read_to_its_end),
        WASMOS_TEST_CASE(test_an_open_that_fails_reports_its_code),
        WASMOS_TEST_CASE(test_a_stream_reports_each_chunk_as_it_arrives),
        WASMOS_TEST_CASE(test_a_close_overtakes_a_waiting_read),
        WASMOS_TEST_CASE(test_a_close_during_the_open_closes_what_opens),
        WASMOS_TEST_CASE(test_a_hangup_rejects_the_waiting_read),
        WASMOS_TEST_CASE(test_a_hangup_completes_a_shell_command_in_flight),
        WASMOS_TEST_CASE(test_a_hangup_of_another_peer_is_ignored),
        WASMOS_TEST_CASE(test_a_job_after_fs_manager_ended_is_peer_gone),
        WASMOS_TEST_CASE(test_a_job_goes_to_the_current_fs_manager),
        WASMOS_TEST_CASE(test_the_lookup_finds_the_first_path_directory_holding_it),
        WASMOS_TEST_CASE(test_the_lookup_falls_back_to_the_working_directory),
        WASMOS_TEST_CASE(test_the_lookup_stops_at_the_first_hard_reason),
        WASMOS_TEST_CASE(test_a_full_queue_on_a_probe_is_sent_again),
        WASMOS_TEST_CASE(test_a_queue_that_stays_full_ends_the_lookup),
        WASMOS_TEST_CASE(test_a_full_queue_on_a_read_is_sent_again),
        WASMOS_TEST_CASE(test_the_lookup_reports_a_lost_fs_manager),
        WASMOS_TEST_CASE(test_one_lookup_at_a_time),
    };
    return wasmos_test_run_all(k_cases, sizeof(k_cases) / sizeof(k_cases[0]));
}

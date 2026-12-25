/* lsof -- list the files processes hold open.
 *
 *   lsof          every process's open files
 *   lsof <pid>    the files process <pid> holds open
 *
 * One line per open file: the process (pid and name), the fd it knows the file
 * by, and the absolute path it opened it as. The listing is fs-manager's, which
 * records every file it hands a client an fd for (FSMGR_IPC_LIST_OPEN_REQ); a
 * file a process opened and fs-manager never saw -- none today -- would not
 * appear. Another process's files need fs.inspect, which the console shell
 * holds and passes on (docs/architecture/18-filesystem-stack.md).
 *
 * The listing travels in a transfer buffer this utility owns and lends
 * fs-manager READ|WRITE: the request descriptor at its start, the records
 * written over it. A listing larger than one answer continues from the cursor
 * the answer returns. Each request is a future on one task: this tree adds no
 * synchronous request/reply (AGENTS.md). The future is rejected if fs-manager
 * ends before answering (an ipc_peer_await registered before each request
 * delivers its hangup) or has not answered within LSOF_REPLY_TIMEOUT_MS, so a
 * shell running `lsof` in the foreground always gets its prompt back.
 */
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define LSOF_BUFFER_BYTES 4096u
/* fs-manager answers a listing at once, from its own table; this is the bound
 * for one that is alive but not serving. */
#define LSOF_REPLY_TIMEOUT_MS 5000
#define LSOF_POLL_MS 250
#define LSOF_NAME_MAX 24u
#define LSOF_PATH_MAX 256u

typedef struct {
    uint32_t pid;
    uint32_t context_id;
    char name[LSOF_NAME_MAX];
} lsof_proc_t;

static lsof_proc_t* g_procs;
static uint32_t g_proc_count;

static wasmos_wasm_runtime_t g_runtime;
static wasmos_sys_event_loop_t g_loop;
static int32_t g_reply_endpoint = -1;

enum {
    LSOF_PC_START = 0,
    LSOF_PC_ANSWERED,
};

typedef struct {
    uint32_t pc;
    int32_t fs_endpoint;
    int32_t buffer;
    uint32_t context_id; /* whose files; 0 with `all` */
    uint32_t all;
    uint32_t cursor;
    uint32_t listed;
    wasmos_sys_wasm_ipc_future_t ipc;
    const char* failed;
    uint8_t chunk[LSOF_BUFFER_BYTES];
} lsof_ctx_t;

static lsof_ctx_t g_ctx;
/* Milliseconds the outstanding request has gone unanswered. */
static int32_t g_waited_ms;

/* Await `future`, resuming this task at `next_pc`; a stackless task re-enters
 * from the top, so its state lives in the context (trust has the same form). */
#define LSOF_AWAIT(ctx, future, next_pc)                                                           \
    do {                                                                                           \
        wasmos_future_t* _f = (future);                                                            \
        (ctx)->pc = (next_pc);                                                                     \
        if (_f) {                                                                                  \
            uintptr_t _v = 0;                                                                      \
            if (wasmos_future_await(_f, &_v) == WASMOS_WASM_AWAIT_PENDING) {                       \
                return WASMOS_WASM_TASK_YIELDED;                                                   \
            }                                                                                      \
        }                                                                                          \
    } while (0)

/* Record every live process's pid, context and name once, so each line can name
 * its owner: fs-manager lists files by the context that holds them. */
static void load_processes(void) {
    uint32_t cap = 0;
    for (int32_t index = 0;; ++index) {
        char name[LSOF_NAME_MAX];
        uint32_t parent = 0;
        wasmos_proc_stats_t stats;
        int32_t pid = wasmos_proc_info_stats(index,
                                             (int32_t)(uintptr_t)name,
                                             (int32_t)sizeof(name),
                                             (int32_t)(uintptr_t)&parent,
                                             (int32_t)(uintptr_t)&stats);
        if (pid < 0) {
            return;
        }
        if (g_proc_count == cap) {
            uint32_t next = cap ? cap * 2u : 32u;
            lsof_proc_t* grown = (lsof_proc_t*)realloc(g_procs, next * sizeof(*grown));
            if (!grown) {
                return;
            }
            g_procs = grown;
            cap = next;
        }
        g_procs[g_proc_count].pid = (uint32_t)pid;
        g_procs[g_proc_count].context_id = stats.context_id;
        memcpy(g_procs[g_proc_count].name, name, LSOF_NAME_MAX);
        g_procs[g_proc_count].name[LSOF_NAME_MAX - 1u] = '\0';
        g_proc_count++;
    }
}

static const lsof_proc_t* process_by_context(uint32_t context_id) {
    for (uint32_t i = 0; i < g_proc_count; ++i) {
        if (g_procs[i].context_id == context_id) {
            return &g_procs[i];
        }
    }
    return 0;
}

static const lsof_proc_t* process_by_pid(uint32_t pid) {
    for (uint32_t i = 0; i < g_proc_count; ++i) {
        if (g_procs[i].pid == pid) {
            return &g_procs[i];
        }
    }
    return 0;
}

/* Print the records of one answer. */
static void print_records(const uint8_t* buf, uint32_t len) {
    uint32_t off = 0;
    while (off + (uint32_t)sizeof(fsmgr_open_file_t) <= len) {
        fsmgr_open_file_t rec;
        char path[LSOF_PATH_MAX];
        memcpy(&rec, buf + off, sizeof(rec));
        uint32_t path_len = rec.path_len;
        if (path_len > len - off - (uint32_t)sizeof(rec)) {
            return;
        }
        uint32_t shown = path_len < LSOF_PATH_MAX - 1u ? path_len : LSOF_PATH_MAX - 1u;
        memcpy(path, buf + off + sizeof(rec), shown);
        path[shown] = '\0';
        const lsof_proc_t* proc = process_by_context(rec.context_id);
        (void)printf("%5u %-20s %4d %s\n",
                     proc ? (unsigned)proc->pid : 0u,
                     proc ? proc->name : "?",
                     (int)rec.fd,
                     shown ? path : "(unknown)");
        off += ((uint32_t)sizeof(rec) + path_len + 3u) & ~3u;
    }
}

static int32_t lsof_task(void* user, uintptr_t* out_value) {
    lsof_ctx_t* c = (lsof_ctx_t*)user;
    const wasmos_ipc_message_t* reply;

    if (out_value) {
        *out_value = 0;
    }
    for (;;) {
        switch (c->pc) {
        case LSOF_PC_START: {
            wasmos_fsmgr_list_open_desc_t desc;
            desc.version = FSMGR_LIST_OPEN_DESC_VERSION;
            desc.context_id = c->context_id;
            desc.all = c->all;
            desc.cursor = c->cursor;
            if (wasmos_xfer_buffer_write(c->buffer, &desc, (int32_t)sizeof(desc), 0) != 0) {
                c->failed = "cannot write the request";
                return WASMOS_ERR_FS_BUFFER;
            }
            /* Registered before every request: one record per (waiter,
             * awaited) pair, and a hangup for it ends the wait instead of
             * leaving it pending. */
            if (wasmos_ipc_peer_await(g_reply_endpoint, c->fs_endpoint) != 0) {
                c->failed = "fs-manager is not running";
                return WASMOS_PEER_GONE;
            }
            g_waited_ms = 0;
            wasmos_sys_wasm_ipc_future_init(&c->ipc, 0, 0);
            LSOF_AWAIT(c,
                       wasmos_sys_wasm_ipc_future_send(&g_loop,
                                                       &c->ipc,
                                                       c->fs_endpoint,
                                                       g_reply_endpoint,
                                                       FSMGR_IPC_LIST_OPEN_REQ,
                                                       c->buffer,
                                                       0,
                                                       (int32_t)LSOF_BUFFER_BYTES,
                                                       0,
                                                       0),
                       LSOF_PC_ANSWERED);
        }
            /* fallthrough */
        case LSOF_PC_ANSWERED:
        default:
            break;
        }
        if (c->ipc.future.state == WASMOS_FUTURE_FAILED) {
            c->failed = c->failed ? c->failed : "fs-manager did not answer";
            return c->ipc.future.status < 0 ? c->ipc.future.status : WASMOS_ERR_FS_BACKEND_IPC;
        }
        reply = wasmos_sys_wasm_ipc_future_reply(&c->ipc);
        if (!reply) {
            c->failed = "fs-manager did not answer";
            return WASMOS_ERR_FS_BACKEND_IPC;
        }
        if (reply->type != FSMGR_IPC_LIST_OPEN_RESP) {
            c->failed = "fs-manager refused it";
            return reply->arg0 < 0 ? reply->arg0 : WASMOS_ERR_FS_BACKEND_IPC;
        }
        uint32_t written = (uint32_t)reply->arg1;
        if (written > LSOF_BUFFER_BYTES) {
            written = LSOF_BUFFER_BYTES;
        }
        if (written != 0 &&
            wasmos_xfer_buffer_read(c->buffer, c->chunk, (int32_t)written, 0) != 0) {
            c->failed = "cannot read the listing";
            return WASMOS_ERR_FS_BUFFER;
        }
        print_records(c->chunk, written);
        c->listed += (uint32_t)reply->arg2;
        c->cursor = (uint32_t)reply->arg3;
        if (c->cursor == 0u || reply->arg2 <= 0) {
            return 0;
        }
        c->pc = LSOF_PC_START;
    }
}

/* fs-manager ended with a request outstanding: its answer cannot come. Any
 * other unsolicited message is not this utility's and is dropped. */
static void lsof_on_message(void* user, const wasmos_ipc_message_t* msg) {
    lsof_ctx_t* c = (lsof_ctx_t*)user;
    if (msg->type == WASMOS_IPC_HANGUP && msg->arg0 == c->fs_endpoint && c->ipc.active) {
        c->failed = "fs-manager ended before answering";
        wasmos_sys_wasm_ipc_future_cancel(&c->ipc, WASMOS_PEER_GONE);
    }
}

/* A poll window passed with nothing delivered. */
static void lsof_on_timeout(void* user) {
    lsof_ctx_t* c = (lsof_ctx_t*)user;
    if (!c->ipc.active) {
        return;
    }
    g_waited_ms += LSOF_POLL_MS;
    if (g_waited_ms >= LSOF_REPLY_TIMEOUT_MS) {
        c->failed = "fs-manager did not answer in time";
        wasmos_sys_wasm_ipc_future_cancel(&c->ipc, WASMOS_TIMEOUT);
    }
}

/* Run the task to completion. The poll parks when nothing is queued. */
static int32_t run(lsof_ctx_t* ctx) {
    wasmos_wasm_coroutine_t task;
    memset(&task, 0, sizeof(task));
    if (!wasmos_async_start(&g_runtime, &task, lsof_task, ctx)) {
        ctx->failed = "cannot start";
        return WASMOS_ERR_FS_BACKEND_IPC;
    }
    for (;;) {
        int32_t status = 0;
        (void)wasmos_wasm_coroutine_run_budget(&g_runtime, 32u);
        if (task.state == WASMOS_WASM_COROUTINE_DEAD) {
            return wasmos_wasm_coroutine_join(&task, &status);
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
}

/* Parse a decimal pid; 0 for anything else. */
static uint32_t parse_pid(const char* s) {
    uint32_t value = 0;
    while (*s == ' ') {
        s++;
    }
    if (*s < '0' || *s > '9') {
        return 0;
    }
    while (*s >= '0' && *s <= '9') {
        value = value * 10u + (uint32_t)(*s - '0');
        s++;
    }
    while (*s == ' ') {
        s++;
    }
    return *s ? 0 : value;
}

int main(void) {
    char args[64];
    uint32_t pid = 0;

    args[0] = '\0';
    (void)wasmos_startup_args(args, sizeof(args));
    const char* arg = args;
    while (*arg == ' ') {
        arg++;
    }
    if (*arg) {
        pid = parse_pid(arg);
        if (pid == 0) {
            (void)printf("usage: lsof [pid]\n");
            return 2;
        }
    }

    load_processes();
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.buffer = -1;
    if (pid != 0) {
        const lsof_proc_t* proc = process_by_pid(pid);
        if (!proc || proc->context_id == 0) {
            (void)printf("lsof: no process %u\n", (unsigned)pid);
            return 1;
        }
        g_ctx.context_id = proc->context_id;
    } else {
        g_ctx.all = 1u;
    }

    g_reply_endpoint = wasmos_ipc_create_endpoint();
    g_ctx.fs_endpoint = wasmos_fs_endpoint();
    if (g_reply_endpoint < 0 || g_ctx.fs_endpoint < 0) {
        (void)printf("lsof: no channel to fs-manager\n");
        return 1;
    }
    g_ctx.buffer = wasmos_xfer_buffer_acquire((int32_t)LSOF_BUFFER_BYTES);
    if (g_ctx.buffer < 0 ||
        wasmos_xfer_buffer_borrow(g_ctx.fs_endpoint,
                                  g_ctx.buffer,
                                  WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0) {
        (void)printf("lsof: cannot lend fs-manager a buffer\n");
        if (g_ctx.buffer >= 0) {
            (void)wasmos_xfer_buffer_release(g_ctx.buffer);
        }
        return 1;
    }
    wasmos_wasm_runtime_init(&g_runtime);
    wasmos_sys_event_loop_init(&g_loop, g_reply_endpoint, 0x5500);
    g_loop.default_on_message = lsof_on_message;
    g_loop.default_user = &g_ctx;
    g_loop.poll_timeout_ms = LSOF_POLL_MS;
    g_loop.on_timeout = lsof_on_timeout;
    g_loop.timeout_user = &g_ctx;

    (void)printf("  PID NAME                   FD PATH\n");
    int32_t status = run(&g_ctx);
    /* Releasing the buffer this tool owns tears the grant down with it. */
    (void)wasmos_xfer_buffer_release(g_ctx.buffer);
    if (status != 0) {
        (void)printf("lsof: %s: %s\n",
                     g_ctx.failed ? g_ctx.failed : "listing failed",
                     wasmos_error_code_name((wasmos_error_code_t)status));
        return 1;
    }
    (void)printf("%u open file(s)\n", (unsigned)g_ctx.listed);
    return 0;
}

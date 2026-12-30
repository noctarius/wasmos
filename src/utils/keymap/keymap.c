/* keymap -- see and change the keyboard layout.
 *
 * Usage: keymap
 *        keymap list
 *        keymap set <layout> [--save]
 *
 *   (none)  The layout the vt decodes with, as /sys/tty/keymap names it;
 *           "builtin" while the vt's built-in US layout decodes.
 *   list    The installed layouts: the files of /boot/system/keymaps, one
 *           name per line without ".kmap" (Kconfig "Keyboard layouts" picks
 *           which the build installs).
 *   set     Switch every console and graphical session to <layout> now. The
 *           vt answers once the layout is loaded; the layout in use stays when
 *           it is not installed or cannot be read. --save also writes
 *           /boot/system/keyboard, so the vt loads <layout> at every boot.
 *
 * Exit status: 0 done, 1 failed (the message names the code the vt or
 * fs-manager answered with), 2 a usage error.
 *
 * `set` needs keymap.set, which the console shell holds; the others need
 * nothing. The design is docs/architecture/19-virtual-terminal.md, "Keyboard
 * layouts"; the request is VT_IPC_SET_KEYMAP_REQ (abi/opcodes.yaml) with a
 * vt_keymap_request_t (wasmos/keymap.h) in a transfer buffer this utility owns
 * and lends the vt READ for the one request.
 *
 * Every exchange -- the reads, the vt lookup, the request and the save -- is a
 * future on one task: this tree adds no synchronous request/reply (AGENTS.md). */
#include <stdint.h>

#include "fcntl.h"
#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/keymap.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"

/* One READ_PATH of /sys/tty/keymap, or one READDIR chunk. */
#define KEYMAP_CHUNK 4096u
/* The configuration file --save writes: a comment and the layout line. It is
 * truncated and written in place. A temporary file renamed over it would make
 * the replacement atomic, and fs-fat's RENAME replaces an existing
 * destination, but QEMU's fat:rw: backend (vvfat), which every QEMU run's
 * /boot is, aborts on that replacing rename; TODO(#1239): the configuration's
 * move to the system volume (WFS) is where the save becomes a rename. Until
 * then a write that fails part-way leaves a truncated file, which the vt reads
 * as naming no layout or as malformed and answers with the default. */
#define KEYMAP_CONFIG_MAX 256u

static wasmos_wasm_runtime_t g_runtime;
static wasmos_sys_event_loop_t g_loop;
static int32_t g_reply_endpoint = -1;

typedef enum {
    KEYMAP_SHOW = 0,
    KEYMAP_LIST,
    KEYMAP_SET,
} keymap_verb_t;

enum {
    KEYMAP_PC_START = 0,
    KEYMAP_PC_SHOWN,
    KEYMAP_PC_CHDIR,
    KEYMAP_PC_LISTED,
    KEYMAP_PC_LOOKED_UP,
    KEYMAP_PC_SWITCHED,
    KEYMAP_PC_SPELLED,
    KEYMAP_PC_OPENED,
    KEYMAP_PC_WRITTEN,
    KEYMAP_PC_CLOSED,
};

typedef struct {
    uint32_t pc;
    keymap_verb_t verb;
    const char* name;
    char spelled[VT_KEYMAP_NAME_MAX + 1u]; /* the layout as the vt names it */
    uint32_t name_len;
    int save;
    int32_t fs_endpoint;
    int32_t vt;
    int32_t buffer;
    int32_t fd;
    int32_t rows;    /* the keys the switched layout has */
    uint32_t cursor; /* READDIR: where the next chunk starts */
    uint32_t listed; /* READDIR: layouts printed */
    int32_t write_status;
    uint32_t config_len;
    char chunk[KEYMAP_CHUNK + 1u];
    char config[KEYMAP_CONFIG_MAX];
    wasmos_sys_wasm_ipc_future_t ipc;
    wasmos_sys_wasm_fs_request_t op;
    const char* failed; /* what failed, for the message */
} keymap_ctx_t;

/* Await `future`, resuming this task at `next_pc`; a stackless task re-enters
 * from the top, so its state lives in the context (trust has the same form). */
#define KEYMAP_AWAIT(ctx, future, next_pc)                                                         \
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

/* Send a path request (READ_PATH, CHDIR) of `path` on the loop's fs channel,
 * its result to `dst` (at most `max` bytes): the file's bytes, or the
 * working directory a CHDIR resolved. */
static wasmos_future_t* keymap_path_send(keymap_ctx_t* c, uint32_t opcode, const char* path,
                                         void* dst, uint32_t max) {
    uint8_t payload[sizeof(wasmos_fs_path_req_t) + 64u];
    const uint32_t len = (uint32_t)strlen(path);
    wasmos_fs_path_req_t req;
    memset(&req, 0, sizeof(req));
    req.path_len = len;
    memcpy(payload, &req, sizeof(req));
    memcpy(payload + sizeof(req), path, len);
    return wasmos_sys_wasm_fs_request_send(
        &g_loop, &c->op, c->fs_endpoint, opcode, payload, (uint32_t)sizeof(req) + len, dst, max);
}

/* Print the layouts of one READDIR chunk: each "<name>.kmap\n" line as
 * "<name>"; directories and other files are not layouts. */
static void keymap_print_layouts(keymap_ctx_t* c, uint32_t len) {
    static const char ext[] = ".kmap";
    const char* p = c->chunk;
    const char* end = c->chunk + len;
    while (p < end) {
        const char* eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) {
            eol = end;
        }
        const uint32_t n = (uint32_t)(eol - p);
        if (n > sizeof(ext) - 1u && memcmp(eol - (sizeof(ext) - 1u), ext, sizeof(ext) - 1u) == 0) {
            (void)printf("%.*s\n", (int)(n - (sizeof(ext) - 1u)), p);
            c->listed++;
        }
        p = eol + 1;
    }
}

/* What the IPC future of c->ipc settled with: 0 once a reply resolved it, or
 * the code it was rejected with -- a send the loop refused (the destination
 * gone: PEER_GONE; or libsys's own refusal), or the peer's end while waiting.
 * WASMOS_ERR_VT_KEYMAP_NO_REPLY when it never settled (no future was made). */
static int32_t keymap_ipc_status(const keymap_ctx_t* c) {
    int32_t status = 0;
    uintptr_t value = 0;
    if (!wasmos_future_poll(&c->ipc.future, &status, &value)) {
        return WASMOS_ERR_VT_KEYMAP_NO_REPLY;
    }
    return status;
}

/* Ask the process manager for the vt's endpoint. */
static wasmos_future_t* keymap_lookup_vt(keymap_ctx_t* c) {
    int32_t name[4];
    wasmos_ipc_pack_name16("vt", name);
    wasmos_sys_wasm_ipc_future_init(&c->ipc, 0, 0);
    return wasmos_sys_wasm_ipc_future_send(&g_loop,
                                           &c->ipc,
                                           wasmos_startup_proc_endpoint(),
                                           g_reply_endpoint,
                                           SVC_IPC_LOOKUP_REQ,
                                           name[0],
                                           name[1],
                                           name[2],
                                           name[3],
                                           0);
}

/* Ask for the chunk of the working directory's listing at c->cursor. */
static wasmos_future_t* keymap_readdir_send(keymap_ctx_t* c) {
    const wasmos_fs_readdir_req_t rd = {.cursor = c->cursor, .path_len = 0};
    return wasmos_sys_wasm_fs_request_send(&g_loop,
                                           &c->op,
                                           c->fs_endpoint,
                                           FS_IPC_READDIR_REQ,
                                           &rd,
                                           (uint32_t)sizeof(rd),
                                           c->chunk,
                                           KEYMAP_CHUNK);
}

/* Write the request descriptor into a buffer of this utility's, lend it to
 * the vt READ and send VT_IPC_SET_KEYMAP_REQ; *out is the reply's future.
 * Returns 0, or the code the buffer refused with. */
static int32_t keymap_switch_send(keymap_ctx_t* c, wasmos_future_t** out) {
    const vt_keymap_request_t req = {VT_KEYMAP_REQUEST_VERSION, c->name_len};
    const int32_t size = (int32_t)(sizeof(req) + c->name_len);
    int32_t n;
    c->buffer = wasmos_xfer_buffer_acquire(size);
    if (c->buffer < 0) {
        return c->buffer;
    }
    n = wasmos_xfer_buffer_write(c->buffer, &req, (int32_t)sizeof(req), 0);
    if (n == 0) {
        n = wasmos_xfer_buffer_write(
            c->buffer, c->name, (int32_t)c->name_len, (int32_t)sizeof(req));
    }
    if (n == 0) {
        n = wasmos_xfer_buffer_borrow(c->vt, c->buffer, WASMOS_BUFFER_GRANT_READ);
    }
    if (n < 0) {
        return n;
    }
    wasmos_sys_wasm_ipc_future_init(&c->ipc, 0, 0);
    *out = wasmos_sys_wasm_ipc_future_send(
        &g_loop, &c->ipc, c->vt, g_reply_endpoint, VT_IPC_SET_KEYMAP_REQ, c->buffer, 0, size, 0, 0);
    return 0;
}

/* Take the layout's name as the vt spells it from `n` bytes of
 * /sys/tty/keymap in c->chunk ("<name>\n"), when it is the name asked for
 * ignoring case; else keep the name asked for. */
static void keymap_take_spelling(keymap_ctx_t* c, int32_t n) {
    uint32_t len = 0;
    memcpy(c->spelled, c->name, c->name_len);
    c->spelled[c->name_len] = '\0';
    if (n <= 0) {
        return;
    }
    while (len < (uint32_t)n && len <= VT_KEYMAP_NAME_MAX && c->chunk[len] != '\n') {
        ++len;
    }
    if (len != c->name_len) {
        return;
    }
    for (uint32_t i = 0; i < len; ++i) {
        char a = c->chunk[i];
        char b = c->name[i];
        a = a >= 'A' && a <= 'Z' ? (char)(a - 'A' + 'a') : a;
        b = b >= 'A' && b <= 'Z' ? (char)(b - 'A' + 'a') : b;
        if (a != b) {
            return;
        }
    }
    memcpy(c->spelled, c->chunk, len);
}

static int32_t keymap_task(void* user, uintptr_t* out_value) {
    keymap_ctx_t* c = (keymap_ctx_t*)user;
    const wasmos_ipc_message_t* reply;
    wasmos_ipc_message_t fs_reply;
    wasmos_future_t* future = 0;
    int32_t n;

    if (out_value) {
        *out_value = 0;
    }
    switch (c->pc) {
    case KEYMAP_PC_START:
        if (c->verb == KEYMAP_SHOW) {
            KEYMAP_AWAIT(c,
                         keymap_path_send(
                             c, FS_IPC_READ_PATH_REQ, VT_KEYMAP_SYSFS_PATH, c->chunk, KEYMAP_CHUNK),
                         KEYMAP_PC_SHOWN);
            goto shown;
        }
        if (c->verb == KEYMAP_LIST) {
            KEYMAP_AWAIT(
                c,
                keymap_path_send(c, FS_IPC_CHDIR_REQ, VT_KEYMAP_DIR, c->chunk, KEYMAP_CHUNK),
                KEYMAP_PC_CHDIR);
            goto chdir_done;
        }
        KEYMAP_AWAIT(c, keymap_lookup_vt(c), KEYMAP_PC_LOOKED_UP);
        goto looked_up;

    case KEYMAP_PC_SHOWN:
    shown:
        n = wasmos_sys_wasm_fs_request_result(&c->op, 0);
        if (n < 0) {
            c->failed = "cannot read " VT_KEYMAP_SYSFS_PATH;
            return n;
        }
        c->chunk[(uint32_t)n <= KEYMAP_CHUNK ? (uint32_t)n : KEYMAP_CHUNK] = '\0';
        return 0;

    case KEYMAP_PC_CHDIR:
    chdir_done:
        n = wasmos_sys_wasm_fs_request_result(&c->op, 0);
        if (n < 0) {
            c->failed = "cannot open " VT_KEYMAP_DIR;
            return n;
        }
        c->cursor = 0;
        for (;;) {
            KEYMAP_AWAIT(c, keymap_readdir_send(c), KEYMAP_PC_LISTED);
            /* fallthrough */
        case KEYMAP_PC_LISTED:
            n = wasmos_sys_wasm_fs_request_result(&c->op, &fs_reply);
            if (n < 0) {
                c->failed = "cannot list " VT_KEYMAP_DIR;
                return n;
            }
            if (fs_reply.arg1 < 0 || (uint32_t)fs_reply.arg1 > KEYMAP_CHUNK || fs_reply.arg3 < 0) {
                c->failed = "cannot list " VT_KEYMAP_DIR;
                return WASMOS_ERR_FS_BACKEND_IPC;
            }
            keymap_print_layouts(c, (uint32_t)fs_reply.arg1);
            /* Done when the backend says so; a chunk that brings nothing
             * would never end the listing. */
            if (fs_reply.arg3 == 0 || fs_reply.arg1 == 0) {
                return 0;
            }
            c->cursor = (uint32_t)fs_reply.arg3;
        }

    case KEYMAP_PC_LOOKED_UP:
    looked_up:
        n = keymap_ipc_status(c);
        if (n < 0) {
            c->failed = "cannot ask the process manager for the vt";
            return n;
        }
        reply = wasmos_sys_wasm_ipc_future_reply(&c->ipc);
        if (!reply || reply->type != SVC_IPC_LOOKUP_RESP || reply->arg0 < 0) {
            c->failed = "no vt service is running";
            return WASMOS_ERR_VT_KEYMAP_NO_VT;
        }
        c->vt = reply->arg0;
        n = keymap_switch_send(c, &future);
        if (n < 0) {
            c->failed = "cannot hand the request over";
            return n;
        }
        KEYMAP_AWAIT(c, future, KEYMAP_PC_SWITCHED);
        /* fallthrough */
    case KEYMAP_PC_SWITCHED:
        n = keymap_ipc_status(c);
        if (n < 0) {
            c->failed = "cannot send the request to the vt";
            return n;
        }
        reply = wasmos_sys_wasm_ipc_future_reply(&c->ipc);
        if (!reply || (reply->type != VT_IPC_RESP && reply->type != VT_IPC_ERROR)) {
            c->failed = "the vt did not answer";
            return WASMOS_ERR_VT_KEYMAP_NO_REPLY;
        }
        if (reply->type == VT_IPC_ERROR) {
            c->failed = reply->arg0 == WASMOS_ERR_VT_KEYMAP_NOT_INSTALLED
                            ? "it is not installed (keymap list)"
                            : "the vt refused it";
            return reply->arg0 < 0 ? reply->arg0 : WASMOS_ERR_VT_KEYMAP_NO_REPLY;
        }
        c->rows = reply->arg0;
        /* The vt names the layout as its file is spelled (a FAT lookup ignores
         * case), so the message and the saved configuration take its name. */
        KEYMAP_AWAIT(
            c,
            keymap_path_send(c, FS_IPC_READ_PATH_REQ, VT_KEYMAP_SYSFS_PATH, c->chunk, KEYMAP_CHUNK),
            KEYMAP_PC_SPELLED);
        /* fallthrough */
    case KEYMAP_PC_SPELLED:
        keymap_take_spelling(c, wasmos_sys_wasm_fs_request_result(&c->op, 0));
        if (!c->save) {
            return 0;
        }
        n = snprintf(c->config,
                     sizeof(c->config),
                     "# " VT_KEYMAP_CONFIG_PATH
                     " - the keyboard layout the vt loads at boot (keymap set --save).\n"
                     "layout %s\n",
                     c->spelled);
        c->config_len = n > 0 && (uint32_t)n < sizeof(c->config) ? (uint32_t)n : 0u;
        KEYMAP_AWAIT(c,
                     wasmos_sys_wasm_fs_open_async(&g_loop,
                                                   &c->op,
                                                   c->fs_endpoint,
                                                   VT_KEYMAP_CONFIG_PATH,
                                                   O_WRONLY | O_CREAT | O_TRUNC),
                     KEYMAP_PC_OPENED);
        /* fallthrough */
    case KEYMAP_PC_OPENED:
        c->fd = wasmos_sys_wasm_fs_request_result(&c->op, 0);
        if (c->fd < 0) {
            c->failed = "switched, but cannot open " VT_KEYMAP_CONFIG_PATH;
            return c->fd;
        }
        KEYMAP_AWAIT(c,
                     wasmos_sys_wasm_fs_write_async(
                         &g_loop, &c->op, c->fs_endpoint, c->fd, c->config, (int32_t)c->config_len),
                     KEYMAP_PC_WRITTEN);
        /* fallthrough */
    case KEYMAP_PC_WRITTEN:
        n = wasmos_sys_wasm_fs_request_result(&c->op, 0);
        c->write_status = n < 0 ? n : ((uint32_t)n != c->config_len ? WASMOS_ERR_FS_IO : 0);
        KEYMAP_AWAIT(c,
                     wasmos_sys_wasm_fs_close_async(&g_loop, &c->op, c->fs_endpoint, c->fd),
                     KEYMAP_PC_CLOSED);
        /* fallthrough */
    case KEYMAP_PC_CLOSED:
    default:
        break;
    }
    n = wasmos_sys_wasm_fs_request_result(&c->op, 0);
    if (c->write_status != 0 || n < 0) {
        c->failed = "switched, but cannot write " VT_KEYMAP_CONFIG_PATH;
        return c->write_status != 0 ? c->write_status : n;
    }
    return 0;
}

/* Run the task to completion. The poll parks when nothing is queued. */
static int32_t run(keymap_ctx_t* ctx) {
    wasmos_wasm_coroutine_t task;
    memset(&task, 0, sizeof(task));
    if (!wasmos_async_start(&g_runtime, &task, keymap_task, ctx)) {
        ctx->failed = "cannot start";
        return WASMOS_ERR_VT_KEYMAP_CLIENT_START;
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

/* The next whitespace-delimited token of *args, copied to `out`; its length. */
static uint32_t next_token(const char** args, char* out, uint32_t cap) {
    const char* p = *args;
    uint32_t n = 0;
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    while (*p != '\0' && *p != ' ' && *p != '\t') {
        if (n + 1u < cap) {
            out[n] = *p;
        }
        ++n;
        ++p;
    }
    out[n < cap ? n : cap - 1u] = '\0';
    *args = p;
    return n;
}

/* Whether `len` bytes at `name` are a layout name (wasmos/keymap.h). */
static int keymap_name_valid(const char* name, uint32_t len) {
    if (len == 0u || len > VT_KEYMAP_NAME_MAX) {
        return 0;
    }
    for (uint32_t i = 0; i < len; ++i) {
        char ch = name[i];
        int alnum =
            (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
        if (!alnum && (i == 0u || (ch != '_' && ch != '-'))) {
            return 0;
        }
    }
    return 1;
}

static keymap_ctx_t g_ctx;

static int usage(void) {
    (void)printf("usage: keymap | keymap list | keymap set <layout> [--save]\n");
    return 2;
}

int main(void) {
    char args[192];
    char verb[16];
    char name[VT_KEYMAP_NAME_MAX + 2u];
    char option[16];
    char extra[8];
    const char* cursor = args;

    args[0] = '\0';
    (void)wasmos_startup_args(args, sizeof(args));
    uint32_t verb_len = next_token(&cursor, verb, sizeof(verb));
    uint32_t name_len = next_token(&cursor, name, sizeof(name));
    uint32_t option_len = next_token(&cursor, option, sizeof(option));
    uint32_t extra_len = next_token(&cursor, extra, sizeof(extra));

    memset(&g_ctx, 0, sizeof(g_ctx));
    if (verb_len == 0u) {
        g_ctx.verb = KEYMAP_SHOW;
    } else if (strcmp(verb, "list") == 0 && name_len == 0u) {
        g_ctx.verb = KEYMAP_LIST;
    } else if (strcmp(verb, "set") == 0 && name_len > 0u && extra_len == 0u &&
               (option_len == 0u || strcmp(option, "--save") == 0)) {
        if (!keymap_name_valid(name, name_len)) {
            (void)printf("keymap: '%s' is not a layout name (letters, digits, '_' and '-', at "
                         "most %u)\n",
                         name,
                         (unsigned)VT_KEYMAP_NAME_MAX);
            return 2;
        }
        g_ctx.verb = KEYMAP_SET;
        g_ctx.name = name;
        g_ctx.name_len = name_len;
        g_ctx.save = option_len > 0u;
    } else {
        return usage();
    }

    g_reply_endpoint = wasmos_ipc_create_endpoint();
    g_ctx.fs_endpoint = wasmos_fs_endpoint();
    if (g_reply_endpoint < 0 || g_ctx.fs_endpoint < 0) {
        (void)printf("keymap: no channel to the system services\n");
        return 1;
    }
    wasmos_wasm_runtime_init(&g_runtime);
    wasmos_sys_event_loop_init(&g_loop, g_reply_endpoint, 0x5600);
    g_ctx.buffer = -1;
    g_ctx.fd = -1;

    int32_t status = run(&g_ctx);
    if (g_ctx.buffer >= 0) {
        (void)wasmos_xfer_buffer_release(g_ctx.buffer);
    }
    if (status != 0) {
        (void)printf("keymap: %s%s%s failed, %s: %s\n",
                     g_ctx.verb == KEYMAP_SET ? "set " : (g_ctx.verb == KEYMAP_LIST ? "list" : ""),
                     g_ctx.verb == KEYMAP_SET ? name : "",
                     g_ctx.verb == KEYMAP_SHOW ? "reading the layout" : "",
                     g_ctx.failed ? g_ctx.failed : "error",
                     wasmos_error_code_name((wasmos_error_code_t)status));
        return 1;
    }
    switch (g_ctx.verb) {
    case KEYMAP_SHOW:
        (void)printf("%s", g_ctx.chunk);
        break;
    case KEYMAP_LIST:
        if (g_ctx.listed == 0u) {
            (void)printf("keymap: no layout is installed in " VT_KEYMAP_DIR "\n");
            return 1;
        }
        break;
    default:
        (void)printf("keymap: %s (%d keys)%s\n",
                     g_ctx.spelled,
                     (int)g_ctx.rows,
                     g_ctx.save ? ", saved to " VT_KEYMAP_CONFIG_PATH : "");
        break;
    }
    return 0;
}

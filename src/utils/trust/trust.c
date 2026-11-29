/* trust -- see and change what the keyring trusts.
 *
 * Usage: trust list
 *        trust allow <package.wap>
 *        trust disallow <digest>
 *        trust add-key <key.pem>
 *        trust remove-key <id>
 *
 *   list        The trusted keys -- "key <algorithm> <id> <file>" -- and the
 *               packages allowed to start anyway -- "allow <digest> <path>",
 *               the digest's first 32 hex digits.
 *   allow       Let a package start although its signature is verified by no
 *               trusted key -- it was altered, or its publisher is unknown here
 *               -- as macOS and Windows let a user open an app from an
 *               unidentified developer. The package's SHA-512 digest is allowed,
 *               so exactly these bytes start, from bytecode and with ipc.basic
 *               only; any change to the package refuses it again.
 *   disallow    Withdraw an allowed package, named by the leading hex digits (8
 *               or more) of its digest as `list` shows it.
 *   add-key     Trust a publisher's key (a PEM "PUBLIC KEY" file, Ed25519 or RSA
 *               of 2048 to 4096 bits): every package it signs starts as a
 *               publisher's.
 *   remove-key  Withdraw a trusted key, named by the leading hex digits (8 or
 *               more) of its id as `list` shows it. The system key, compiled
 *               into the kernel, cannot be withdrawn.
 *
 * A withdrawal refuses the next start; a process already running keeps what it
 * was granted. Every change is kept in /boot/system/keys by the keyring service,
 * which answers only once the change is written there; changes need
 * keyring.admin, which the console shell holds, and `list` needs nothing
 * (docs/architecture/10, "Signed Packages").
 *
 * Every exchange -- the keyring lookup, the file reads and the request -- is a
 * future on one task: this tree adds no synchronous request/reply (AGENTS.md).
 * The payload travels in a transfer buffer this utility owns and lends to the
 * keyring for the one request: READ for a change, WRITE for the listing. */
#include <stdint.h>

#include "fcntl.h"
#include "monocypher-ed25519.h"
#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"

#define TRUST_DIGEST_LEN 64u
#define TRUST_PATH_MAX 128u
#define TRUST_PEM_MAX 4096u
#define TRUST_CHUNK 4096
/* The listing: 32 keys and 64 packages, each line under 256 bytes. */
#define TRUST_LIST_MAX 24576u

static wasmos_wasm_runtime_t g_runtime;
static wasmos_sys_event_loop_t g_loop;
static int32_t g_reply_endpoint = -1;

typedef enum {
    TRUST_LIST = 0,
    TRUST_ALLOW,
    TRUST_DISALLOW,
    TRUST_ADD_KEY,
    TRUST_REMOVE_KEY,
} trust_verb_t;

enum {
    TRUST_PC_START = 0,
    TRUST_PC_LOOKED_UP,
    TRUST_PC_OPENED,
    TRUST_PC_READ,
    TRUST_PC_CLOSED,
    TRUST_PC_ANSWERED,
};

typedef struct {
    uint32_t pc;
    trust_verb_t verb;
    const char* arg; /* the path or the hex digits */
    uint32_t arg_len;
    int32_t fs_endpoint;
    int32_t keyring;
    int32_t fd;
    int32_t buffer;
    uint32_t size; /* bytes read so far */
    int32_t read_status;
    crypto_sha512_ctx sha;
    uint8_t payload[TRUST_LIST_MAX];
    uint32_t payload_len;
    uint8_t chunk[TRUST_CHUNK];
    wasmos_sys_wasm_ipc_future_t ipc;
    wasmos_sys_wasm_fs_operation_t op;
    const char* failed; /* what failed, for the message */
} trust_ctx_t;

/* Await `future`, resuming this task at `next_pc`; a stackless task re-enters
 * from the top, so its state lives in the context (partprobe has the same
 * form). */
#define TRUST_AWAIT(ctx, future, next_pc)                                                          \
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

/* The request a verb sends. */
static int32_t trust_opcode(trust_verb_t verb) {
    switch (verb) {
    case TRUST_LIST:
        return KEYRING_IPC_LIST_REQ;
    case TRUST_ALLOW:
        return KEYRING_IPC_ALLOW_REQ;
    case TRUST_DISALLOW:
        return KEYRING_IPC_DISALLOW_REQ;
    case TRUST_ADD_KEY:
        return KEYRING_IPC_ADD_KEY_REQ;
    default:
        return KEYRING_IPC_REMOVE_KEY_REQ;
    }
}

/* Fill the payload for a verb that reads no file; the buffer size to lend. */
static uint32_t trust_payload_without_file(trust_ctx_t* c) {
    if (c->verb == TRUST_LIST) {
        c->payload_len = 0;
        return TRUST_LIST_MAX;
    }
    memcpy(c->payload, c->arg, c->arg_len);
    c->payload_len = c->arg_len;
    return c->arg_len;
}

static int32_t trust_task(void* user, uintptr_t* out_value) {
    trust_ctx_t* c = (trust_ctx_t*)user;
    const wasmos_ipc_message_t* reply;
    int32_t n;
    uint32_t lend = 0;

    if (out_value) {
        *out_value = 0;
    }
    switch (c->pc) {
    case TRUST_PC_START: {
        int32_t name[4];
        wasmos_ipc_pack_name16("keyring", name);
        wasmos_sys_wasm_ipc_future_init(&c->ipc, 0, 0);
        TRUST_AWAIT(c,
                    wasmos_sys_wasm_ipc_future_send(&g_loop,
                                                    &c->ipc,
                                                    wasmos_startup_proc_endpoint(),
                                                    g_reply_endpoint,
                                                    SVC_IPC_LOOKUP_REQ,
                                                    name[0],
                                                    name[1],
                                                    name[2],
                                                    name[3],
                                                    0),
                    TRUST_PC_LOOKED_UP);
    }
        /* fallthrough */
    case TRUST_PC_LOOKED_UP:
        reply = wasmos_sys_wasm_ipc_future_reply(&c->ipc);
        if (!reply || reply->type != SVC_IPC_LOOKUP_RESP || reply->arg0 < 0) {
            c->failed = "no keyring service is running";
            return WASMOS_ERR_KEYRING_NOT_RUNNING;
        }
        c->keyring = reply->arg0;
        if (c->verb != TRUST_ALLOW && c->verb != TRUST_ADD_KEY) {
            lend = trust_payload_without_file(c);
            goto send;
        }
        TRUST_AWAIT(c,
                    wasmos_sys_wasm_fs_open_async(
                        &g_loop, &c->op, c->fs_endpoint, g_reply_endpoint, c->arg, O_RDONLY, 0),
                    TRUST_PC_OPENED);
        /* fallthrough */
    case TRUST_PC_OPENED:
        c->fd = wasmos_sys_wasm_fs_operation_finish(&c->op, 0, 0, 0);
        if (c->fd < 0) {
            c->failed = "cannot open it";
            return c->fd;
        }
        crypto_sha512_init(&c->sha);
        c->size = 0;
        /* fallthrough */
    case TRUST_PC_READ:
        if (c->pc == TRUST_PC_READ) {
            n = wasmos_sys_wasm_fs_operation_finish(&c->op, c->chunk, TRUST_CHUNK, 0);
            if (n > 0 && c->verb == TRUST_ADD_KEY) {
                if (c->size + (uint32_t)n > TRUST_PEM_MAX) {
                    c->read_status = WASMOS_ERR_KEYRING_NOT_A_KEY;
                    n = 0;
                } else {
                    memcpy(c->payload + c->size, c->chunk, (uint32_t)n);
                }
            } else if (n > 0) {
                crypto_sha512_update(&c->sha, c->chunk, (size_t)n);
            } else if (n < 0) {
                c->read_status = n;
            }
            if (n > 0) {
                c->size += (uint32_t)n;
            }
        } else {
            n = 1; /* nothing read yet */
        }
        if (n > 0) {
            TRUST_AWAIT(
                c,
                wasmos_sys_wasm_fs_read_async(
                    &g_loop, &c->op, c->fs_endpoint, g_reply_endpoint, c->fd, 0, TRUST_CHUNK, 0),
                TRUST_PC_READ);
            return WASMOS_WASM_TASK_YIELDED; /* the future settled at once: read on */
        }
        TRUST_AWAIT(c,
                    wasmos_sys_wasm_fs_close_async(
                        &g_loop, &c->op, c->fs_endpoint, g_reply_endpoint, c->fd, 0),
                    TRUST_PC_CLOSED);
        /* fallthrough */
    case TRUST_PC_CLOSED:
        (void)wasmos_sys_wasm_fs_operation_finish(&c->op, 0, 0, 0);
        if (c->read_status != 0) {
            c->failed = c->verb == TRUST_ADD_KEY ? "cannot read a key from it" : "cannot read it";
            return c->read_status;
        }
        if (c->verb == TRUST_ADD_KEY && c->size == 0u) {
            c->failed = "the file is empty";
            return WASMOS_ERR_KEYRING_NOT_A_KEY;
        }
        if (c->verb == TRUST_ADD_KEY) {
            c->payload_len = c->size;
        } else {
            crypto_sha512_final(&c->sha, c->payload);
            memcpy(c->payload + TRUST_DIGEST_LEN, c->arg, c->arg_len);
            c->payload_len = TRUST_DIGEST_LEN + c->arg_len;
        }
        lend = c->payload_len;
    send:
        c->buffer = wasmos_xfer_buffer_acquire((int32_t)lend);
        if (c->buffer < 0) {
            c->failed = "cannot hand the request over";
            return c->buffer;
        }
        if (c->payload_len > 0u &&
            wasmos_xfer_buffer_write(c->buffer, c->payload, (int32_t)c->payload_len, 0) != 0) {
            c->failed = "cannot hand the request over";
            return WASMOS_ERR_KEYRING_STAGE;
        }
        n = wasmos_xfer_buffer_borrow(c->keyring,
                                      c->buffer,
                                      c->verb == TRUST_LIST ? WASMOS_BUFFER_GRANT_WRITE
                                                            : WASMOS_BUFFER_GRANT_READ);
        if (n < 0) {
            c->failed = "cannot hand the request over";
            return n;
        }
        wasmos_sys_wasm_ipc_future_init(&c->ipc, 0, 0);
        TRUST_AWAIT(c,
                    wasmos_sys_wasm_ipc_future_send(&g_loop,
                                                    &c->ipc,
                                                    c->keyring,
                                                    g_reply_endpoint,
                                                    trust_opcode(c->verb),
                                                    c->buffer,
                                                    0,
                                                    (int32_t)lend,
                                                    0,
                                                    0),
                    TRUST_PC_ANSWERED);
        /* fallthrough */
    case TRUST_PC_ANSWERED:
    default:
        break;
    }

    reply = wasmos_sys_wasm_ipc_future_reply(&c->ipc);
    if (!reply) {
        c->failed = "the keyring did not answer";
        return WASMOS_ERR_KEYRING_NO_REPLY;
    }
    if (reply->type != KEYRING_IPC_RESP) {
        c->failed = "the keyring refused it";
        return reply->type == KEYRING_IPC_ERROR && reply->arg0 < 0 ? reply->arg0
                                                                   : WASMOS_ERR_KEYRING_NO_REPLY;
    }
    if (c->verb == TRUST_LIST) {
        uint32_t written = (uint32_t)reply->arg1;
        if (written > TRUST_LIST_MAX - 1u) {
            written = TRUST_LIST_MAX - 1u;
        }
        n = wasmos_xfer_buffer_read(c->buffer, c->payload, (int32_t)written, 0);
        if (n != 0) {
            c->failed = "cannot read the listing";
            return n;
        }
        c->payload[written] = '\0';
        c->payload_len = written;
        c->size = (uint32_t)reply->arg2;
    }
    return 0;
}

/* Run the task to completion. The poll parks when nothing is queued. */
static int32_t run(trust_ctx_t* ctx) {
    wasmos_wasm_coroutine_t task;
    memset(&task, 0, sizeof(task));
    if (!wasmos_async_start(&g_runtime, &task, trust_task, ctx)) {
        ctx->failed = "cannot start";
        return WASMOS_ERR_KEYRING_CLIENT_START;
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

static trust_ctx_t g_ctx;

/* The verb `name` names, or -1. */
static int trust_verb(const char* name) {
    static const char* const names[] = {"list", "allow", "disallow", "add-key", "remove-key"};
    for (int i = 0; i < (int)(sizeof(names) / sizeof(names[0])); ++i) {
        if (strcmp(name, names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

/* What a verb did, for the success line. */
static const char* trust_done(trust_verb_t verb) {
    switch (verb) {
    case TRUST_ALLOW:
        return "may now start, from bytecode with ipc.basic only";
    case TRUST_DISALLOW:
        return "is no longer allowed to start";
    case TRUST_ADD_KEY:
        return "is trusted: the packages it signs now start";
    default:
        return "is no longer trusted";
    }
}

int main(void) {
    char args[192];
    char verb[16];
    char arg[TRUST_PATH_MAX + 1u];
    const char* cursor = args;

    args[0] = '\0';
    (void)wasmos_startup_args(args, sizeof(args));
    (void)next_token(&cursor, verb, sizeof(verb));
    uint32_t arg_len = next_token(&cursor, arg, sizeof(arg));
    int v = trust_verb(verb);
    if (v < 0 || ((trust_verb_t)v == TRUST_LIST) != (arg_len == 0u)) {
        (void)printf("usage: trust list | allow <package.wap> | disallow <digest> |"
                     " add-key <key.pem> | remove-key <id>\n");
        return 2;
    }
    if (arg_len > TRUST_PATH_MAX) {
        (void)printf("trust: the argument is longer than %u bytes\n", (unsigned)TRUST_PATH_MAX);
        return 2;
    }

    g_reply_endpoint = wasmos_ipc_create_endpoint();
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.fs_endpoint = wasmos_fs_endpoint();
    if (g_reply_endpoint < 0 || g_ctx.fs_endpoint < 0) {
        (void)printf("trust: no channel to the system services\n");
        return 1;
    }
    wasmos_wasm_runtime_init(&g_runtime);
    wasmos_sys_event_loop_init(&g_loop, g_reply_endpoint, 0x5400);
    g_ctx.verb = (trust_verb_t)v;
    g_ctx.arg = arg;
    g_ctx.arg_len = arg_len;
    g_ctx.fd = -1;
    g_ctx.buffer = -1;

    int32_t status = run(&g_ctx);
    if (g_ctx.buffer >= 0) {
        (void)wasmos_xfer_buffer_release(g_ctx.buffer);
    }
    if (status != 0) {
        (void)printf("trust: %s %s failed, %s: %s\n",
                     verb,
                     arg,
                     g_ctx.failed ? g_ctx.failed : "error",
                     wasmos_error_code_name((wasmos_error_code_t)status));
        return 1;
    }
    if (g_ctx.verb == TRUST_LIST) {
        (void)printf("%s", (const char*)g_ctx.payload);
        if (g_ctx.size > g_ctx.payload_len) {
            (void)printf("trust: the listing was cut at %u of %u bytes\n",
                         (unsigned)g_ctx.payload_len,
                         (unsigned)g_ctx.size);
        }
        return 0;
    }
    (void)printf("trust: %s %s\n", arg, trust_done(g_ctx.verb));
    return 0;
}

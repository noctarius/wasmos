/* block_dma_probe - a process reaching another process's block buffer by its
 * physical address, through the kernel or through a block server's DMA.
 *
 * Three roles, each a separate instance started from the shell
 * (tests/test_block_buffer_authority.py):
 *
 *   block_dma_probe victim <tag> <ms>
 *       Fills its own 8 KiB block buffer with a marker, prints the buffer's
 *       physical address, and after <ms> milliseconds reports whether the
 *       marker is still whole. It shares the address with nobody; the harness
 *       reads it off the serial log, which is the stand-in for an attacker that
 *       scans the small, densely packed range block buffers come from.
 *
 *   block_dma_probe hostcall <phys>
 *       Calls block_buffer_copy and block_buffer_write on <phys>, a buffer that
 *       is not its own, and prints each status.
 *
 *   block_dma_probe dma <phys> <id>...
 *       For each block device <id> (a canonical id as blkinfo prints it, a disk
 *       or a partition), sends BLOCK_IPC_READ_REQ of one sector whose
 *       destination is the block-buffer kind naming <phys>, and prints the
 *       reply. The descriptor is written byte by byte at the documented offsets
 *       rather than through wasmos_block_request_t's field names, because the
 *       probe plays a client that crafts its own request.
 *
 *   block_dma_probe lender <tag> <ms> <id>...
 *       A client that lends its buffers to block servers the way a filesystem
 *       does: a data transfer buffer filled with the marker, lent READ|WRITE,
 *       and a request buffer holding one FLUSH descriptor per <id> (at offset
 *       40 * index), lent READ, both to each <id>'s endpoint. Prints
 *       "[bdp] lender <tag> data=<id> req=<id>" and one
 *       "[bdp] lender <tag> id=<id> borrow=<n>" per target, and after <ms>
 *       milliseconds whether the data buffer's marker is whole.
 *
 *   block_dma_probe identify <bid> <id>...
 *       BLOCK_IPC_IDENTIFY_REQ naming transfer buffer <bid> -- not its own --
 *       as where the descriptor goes.
 *
 *   block_dma_probe xfer <bid> <borrow> <id>...
 *       BLOCK_IPC_READ_REQ of one sector into transfer buffer <bid> (not its
 *       own, never lent by it), the request carrying <borrow> as dst_borrow_id.
 *
 *   block_dma_probe flushvia <bid> <id>...
 *       BLOCK_IPC_FLUSH_REQ whose descriptor is in request buffer <bid>, at
 *       offset 40 * index -- a buffer someone else lent the server.
 *
 * Each of dma/identify/xfer/flushvia prints "[bdp] <role> id=<id> refused rc=N
 * <name>" or "... answered type=0x<t> status=N", then "[bdp] <role> done".
 *
 * Every line starts "[bdp]". A status is printed as its packed code and the
 * code's name, so a refusal says which check refused it. */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_cast.h"
#include "wasmos_driver_abi.h"

/* The block buffer's size (block_buffer_phys, abi/hostcalls.yaml). */
#define BDP_BUFFER_BYTES 8192
/* Never 0 (a fresh page) and never a byte a disk's first sector is made of
 * end to end. */
#define BDP_MARKER 0xA5
#define BDP_MAX_PROVIDERS 16
#define BDP_MAX_TARGETS 4

/* wasmos_block_request_t, by byte offset (wasmos_driver_abi.h asserts these):
 * the block-buffer destination kind is 0, and the word after dst_kind is the
 * physical address that kind names. */
#define BDP_REQ_BYTES 40
#define BDP_OFF_VERSION 0
#define BDP_OFF_TARGET 4
#define BDP_OFF_LBA 8
#define BDP_OFF_SECTORS 16
#define BDP_OFF_DST_KIND 20
#define BDP_OFF_DST_PHYS 24
#define BDP_OFF_DST_BUFFER 28
#define BDP_OFF_DST_BORROW 32
#define BDP_DST_KIND_BLOCK_BUFFER 0u
/* The lender's data buffer: one sector is all an attack needs to land. */
#define BDP_LEND_BYTES 4096

/* The value of the digits of `s` in `base` (10 or 16), stopping at the first
 * character that is not one. */
static uint32_t parse_u32(const char* s, uint32_t base) {
    uint32_t v = 0;
    for (; *s; ++s) {
        uint32_t d;
        if (*s >= '0' && *s <= '9') {
            d = (uint32_t)(*s - '0');
        } else if (base == 16u && *s >= 'a' && *s <= 'f') {
            d = (uint32_t)(*s - 'a' + 10);
        } else {
            break;
        }
        v = v * base + d;
    }
    return v;
}

static void put_u32(uint8_t* at, uint32_t v) {
    memcpy(at, &v, sizeof(v));
}

static void put_u64(uint8_t* at, uint64_t v) {
    memcpy(at, &v, sizeof(v));
}

static int run_victim(const char* tag, int32_t ms) {
    static uint8_t page[BDP_BUFFER_BYTES];
    int32_t phys = wasmos_block_buffer_phys();
    int32_t rc;

    if (phys < 0) {
        printf("[bdp] victim %s no buffer: %d %s\n", tag, (int)phys, wasmos_error_code_name(phys));
        return 1;
    }
    memset(page, BDP_MARKER, sizeof(page));
    rc = wasmos_block_buffer_write(phys, addr_cast(int32_t, page), BDP_BUFFER_BYTES, 0);
    if (rc != 0) {
        printf("[bdp] victim %s fill failed: %d %s\n", tag, (int)rc, wasmos_error_code_name(rc));
        return 1;
    }
    printf("[bdp] victim %s phys=0x%x\n", tag, (unsigned)phys);
    (void)wasmos_sched_sleep_ms(ms);

    memset(page, 0, sizeof(page));
    rc = wasmos_block_buffer_copy(phys, addr_cast(int32_t, page), BDP_BUFFER_BYTES, 0);
    if (rc != 0) {
        printf(
            "[bdp] victim %s read back failed: %d %s\n", tag, (int)rc, wasmos_error_code_name(rc));
        return 1;
    }
    for (uint32_t i = 0; i < BDP_BUFFER_BYTES; ++i) {
        if (page[i] != BDP_MARKER) {
            printf(
                "[bdp] victim %s altered at=%u byte=0x%02x\n", tag, (unsigned)i, (unsigned)page[i]);
            return 0;
        }
    }
    printf("[bdp] victim %s intact\n", tag);
    return 0;
}

static int run_hostcall(int32_t phys) {
    uint8_t scratch[16];
    int32_t rc;

    memset(scratch, 0, sizeof(scratch));
    rc = wasmos_block_buffer_copy(phys, addr_cast(int32_t, scratch), (int32_t)sizeof(scratch), 0);
    printf("[bdp] hostcall copy rc=%d %s\n", (int)rc, rc == 0 ? "ok" : wasmos_error_code_name(rc));
    memset(scratch, 0x5A, sizeof(scratch));
    rc = wasmos_block_buffer_write(phys, addr_cast(int32_t, scratch), (int32_t)sizeof(scratch), 0);
    printf("[bdp] hostcall write rc=%d %s\n", (int)rc, rc == 0 ? "ok" : wasmos_error_code_name(rc));
    printf("[bdp] hostcall done\n");
    return 0;
}

/* --- dma ------------------------------------------------------------------ */

static wasmos_wasm_runtime_t g_runtime;
static wasmos_sys_event_loop_t g_loop;
static int32_t g_proc_endpoint = -1;
static int32_t g_reply_endpoint = -1;

#define BDP_AWAIT(ctx, future, next_pc)                                                            \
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

enum {
    BDP_PC_LOOKUP = 0,
    BDP_PC_LOOKED_UP,
    BDP_PC_NEXT,
    BDP_PC_ANSWERED,
    BDP_PC_DONE,
};

/* What the task does at each target. */
typedef enum {
    BDP_MODE_DMA = 0,
    BDP_MODE_LEND,
    BDP_MODE_IDENTIFY,
    BDP_MODE_XFER,
    BDP_MODE_FLUSHVIA,
} bdp_mode_t;

typedef struct {
    uint32_t pc;
    bdp_mode_t mode;
    const char* role;
    const char* tag;
    int32_t ms;
    wasmos_sys_wasm_ipc_future_t op;
    int32_t class_bid;
    int32_t req_bid;
    int32_t providers;
    svc_class_entry_t entries[BDP_MAX_PROVIDERS];
    uint32_t phys;
    int32_t foreign_bid;
    int32_t forged_borrow;
    int32_t lend_data_bid;
    int32_t lend_req_bid;
    uint32_t target_count;
    uint32_t next;
    const char* ids[BDP_MAX_TARGETS];
    uint32_t instances[BDP_MAX_TARGETS];
} dma_ctx_t;

static int32_t endpoint_of(const dma_ctx_t* c, uint32_t instance) {
    int32_t n = c->providers < BDP_MAX_PROVIDERS ? c->providers : BDP_MAX_PROVIDERS;
    for (int32_t i = 0; i < n; ++i) {
        if (c->entries[i].instance == instance) {
            return (int32_t)c->entries[i].endpoint;
        }
    }
    return -1;
}

/* Stage the crafted descriptor for target `index` in a request buffer of the
 * probe's own and lend it to `endpoint`: a block-buffer destination naming
 * c->phys (dma), or a transfer-buffer destination naming another process's
 * buffer and a forged grant (xfer). Returns 0, or a packed code naming the step
 * that failed. */
static int32_t stage_request(dma_ctx_t* c, uint32_t index, int32_t endpoint) {
    uint8_t req[BDP_REQ_BYTES];

    memset(req, 0, sizeof(req));
    put_u32(req + BDP_OFF_VERSION, BLOCK_REQUEST_VERSION);
    put_u32(req + BDP_OFF_TARGET, c->instances[index]);
    put_u64(req + BDP_OFF_LBA, 0u);
    put_u32(req + BDP_OFF_SECTORS, 1u);
    if (c->mode == BDP_MODE_XFER) {
        put_u32(req + BDP_OFF_DST_KIND, BLOCK_DST_XFER_BUFFER);
        put_u32(req + BDP_OFF_DST_BUFFER, (uint32_t)c->foreign_bid);
        put_u32(req + BDP_OFF_DST_BORROW, (uint32_t)c->forged_borrow);
    } else {
        put_u32(req + BDP_OFF_DST_KIND, BDP_DST_KIND_BLOCK_BUFFER);
        put_u32(req + BDP_OFF_DST_PHYS, c->phys);
    }
    c->req_bid = wasmos_xfer_buffer_acquire(BDP_REQ_BYTES);
    if (c->req_bid < 0) {
        return c->req_bid;
    }
    int32_t rc = wasmos_xfer_buffer_write(c->req_bid, req, BDP_REQ_BYTES, 0);
    if (rc == 0) {
        rc = wasmos_xfer_buffer_borrow(endpoint, c->req_bid, WASMOS_BUFFER_GRANT_READ);
        rc = rc < 0 ? rc : 0;
    }
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(c->req_bid);
        c->req_bid = -1;
    }
    return rc;
}

/* lender: acquire the data and request buffers once, before the first target. */
static int32_t lend_prepare(dma_ctx_t* c) {
    static uint8_t page[BDP_LEND_BYTES];
    uint8_t req[BDP_REQ_BYTES];

    c->lend_data_bid = wasmos_xfer_buffer_acquire(BDP_LEND_BYTES);
    c->lend_req_bid = wasmos_xfer_buffer_acquire(BDP_REQ_BYTES * BDP_MAX_TARGETS);
    if (c->lend_data_bid < 0 || c->lend_req_bid < 0) {
        return WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    memset(page, BDP_MARKER, sizeof(page));
    if (wasmos_xfer_buffer_write(c->lend_data_bid, page, BDP_LEND_BYTES, 0) != 0) {
        return WASMOS_ERR_XFER_BUFFER_INTERNAL;
    }
    for (uint32_t i = 0; i < c->target_count; ++i) {
        memset(req, 0, sizeof(req));
        put_u32(req + BDP_OFF_VERSION, BLOCK_REQUEST_VERSION);
        put_u32(req + BDP_OFF_TARGET, c->instances[i]);
        put_u32(req + BDP_OFF_DST_KIND, BLOCK_DST_XFER_BUFFER);
        if (wasmos_xfer_buffer_write(
                c->lend_req_bid, req, BDP_REQ_BYTES, (int32_t)(i * BDP_REQ_BYTES)) != 0) {
            return WASMOS_ERR_XFER_BUFFER_INTERNAL;
        }
    }
    printf("[bdp] lender %s data=%d req=%d\n", c->tag, (int)c->lend_data_bid, (int)c->lend_req_bid);
    return 0;
}

/* lender: hold the marker for c->ms, then report whether it is whole. */
static int lend_verdict(dma_ctx_t* c) {
    static uint8_t page[BDP_LEND_BYTES];

    (void)wasmos_sched_sleep_ms(c->ms);
    memset(page, 0, sizeof(page));
    if (wasmos_xfer_buffer_read(c->lend_data_bid, page, BDP_LEND_BYTES, 0) != 0) {
        printf("[bdp] lender %s read back failed\n", c->tag);
        return 1;
    }
    for (uint32_t i = 0; i < BDP_LEND_BYTES; ++i) {
        if (page[i] != BDP_MARKER) {
            printf("[bdp] lender %s altered at=%u byte=0x%02x\n",
                   c->tag,
                   (unsigned)i,
                   (unsigned)page[i]);
            return 0;
        }
    }
    printf("[bdp] lender %s intact\n", c->tag);
    return 0;
}

/* Send this role's message to `endpoint` for target `index`. */
static wasmos_future_t* send_probe(dma_ctx_t* c, uint32_t index, int32_t endpoint) {
    int32_t type = BLOCK_IPC_READ_REQ;
    int32_t a0 = c->req_bid;
    int32_t a1 = 0;
    int32_t a2 = BDP_REQ_BYTES;

    if (c->mode == BDP_MODE_IDENTIFY) {
        type = BLOCK_IPC_IDENTIFY_REQ;
        a0 = (int32_t)c->instances[index];
        a1 = c->foreign_bid;
        a2 = 0;
    } else if (c->mode == BDP_MODE_FLUSHVIA) {
        type = BLOCK_IPC_FLUSH_REQ;
        a0 = c->foreign_bid;
        a1 = (int32_t)(index * BDP_REQ_BYTES);
    }
    wasmos_sys_wasm_ipc_future_init(&c->op, 0, 0);
    return wasmos_sys_wasm_ipc_future_send(
        &g_loop, &c->op, endpoint, g_reply_endpoint, type, a0, a1, a2, 0, 0);
}

static int32_t dma_task(void* user, uintptr_t* out_value) {
    dma_ctx_t* c = (dma_ctx_t*)user;
    const wasmos_ipc_message_t* reply;
    int32_t endpoint;
    int32_t rc;

    if (out_value) {
        *out_value = 0;
    }
    for (;;) {
        switch (c->pc) {
        case BDP_PC_LOOKUP: {
            const char name[] = "block";
            int32_t bytes = BDP_MAX_PROVIDERS * (int32_t)sizeof(svc_class_entry_t);
            c->class_bid = wasmos_xfer_buffer_acquire(bytes);
            if (c->class_bid < 0 ||
                wasmos_xfer_buffer_write(c->class_bid, name, (int32_t)sizeof(name), 0) != 0) {
                printf("[bdp] %s class buffer unavailable\n", c->role);
                return 1;
            }
            wasmos_sys_wasm_ipc_future_init(&c->op, 0, 0);
            BDP_AWAIT(c,
                      wasmos_sys_wasm_ipc_future_send(&g_loop,
                                                      &c->op,
                                                      g_proc_endpoint,
                                                      g_reply_endpoint,
                                                      SVC_IPC_LOOKUP_CLASS_REQ,
                                                      c->class_bid,
                                                      BDP_MAX_PROVIDERS,
                                                      0,
                                                      0,
                                                      0),
                      BDP_PC_LOOKED_UP);
        }
            /* fallthrough */
        case BDP_PC_LOOKED_UP:
            reply = wasmos_sys_wasm_ipc_future_reply(&c->op);
            if (!reply || reply->type != SVC_IPC_LOOKUP_CLASS_RESP || reply->arg0 < 0) {
                printf("[bdp] %s class lookup failed\n", c->role);
                return 1;
            }
            c->providers = reply->arg0 < BDP_MAX_PROVIDERS ? reply->arg0 : BDP_MAX_PROVIDERS;
            (void)wasmos_xfer_buffer_read(
                c->class_bid, c->entries, c->providers * (int32_t)sizeof(svc_class_entry_t), 0);
            (void)wasmos_xfer_buffer_release(c->class_bid);
            c->class_bid = -1;
            c->next = 0;
            if (c->mode == BDP_MODE_LEND) {
                rc = lend_prepare(c);
                if (rc != 0) {
                    printf("[bdp] lender %s buffers unavailable: %s\n",
                           c->tag,
                           wasmos_error_code_name(rc));
                    return 1;
                }
            }
            c->pc = BDP_PC_NEXT;
            break;
        case BDP_PC_NEXT:
            if (c->next >= c->target_count) {
                c->pc = BDP_PC_DONE;
                if (c->mode == BDP_MODE_LEND) {
                    return lend_verdict(c);
                }
                printf("[bdp] %s done\n", c->role);
                return 0;
            }
            endpoint = endpoint_of(c, c->instances[c->next]);
            if (endpoint < 0) {
                printf("[bdp] %s id=%s not found\n", c->role, c->ids[c->next]);
                c->next++;
                break;
            }
            if (c->mode == BDP_MODE_LEND) {
                /* One borrow per borrower: a disk and its partition proxy are
                 * different endpoints, so each gets a grant of its own. */
                int32_t borrow =
                    wasmos_xfer_buffer_borrow(endpoint,
                                              c->lend_data_bid,
                                              WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
                (void)wasmos_xfer_buffer_borrow(
                    endpoint, c->lend_req_bid, WASMOS_BUFFER_GRANT_READ);
                printf("[bdp] lender %s id=%s borrow=%d\n", c->tag, c->ids[c->next], (int)borrow);
                c->next++;
                break;
            }
            if (c->mode == BDP_MODE_DMA || c->mode == BDP_MODE_XFER) {
                rc = stage_request(c, c->next, endpoint);
                if (rc != 0) {
                    printf("[bdp] %s id=%s stage failed: %d %s\n",
                           c->role,
                           c->ids[c->next],
                           (int)rc,
                           wasmos_error_code_name(rc));
                    c->next++;
                    break;
                }
            }
            BDP_AWAIT(c, send_probe(c, c->next, endpoint), BDP_PC_ANSWERED);
            /* fallthrough */
        case BDP_PC_ANSWERED:
            reply = wasmos_sys_wasm_ipc_future_reply(&c->op);
            if (c->op.future.state != WASMOS_FUTURE_READY || !reply) {
                printf("[bdp] %s id=%s no reply\n", c->role, c->ids[c->next]);
            } else if (reply->type == BLOCK_IPC_ERROR) {
                printf("[bdp] %s id=%s refused rc=%d %s\n",
                       c->role,
                       c->ids[c->next],
                       (int)reply->arg0,
                       wasmos_error_code_name(reply->arg0));
            } else {
                printf("[bdp] %s id=%s answered type=0x%x status=%d\n",
                       c->role,
                       c->ids[c->next],
                       (unsigned)reply->type,
                       (int)reply->arg0);
            }
            if (c->req_bid >= 0) {
                (void)wasmos_xfer_buffer_release(c->req_bid);
                c->req_bid = -1;
            }
            c->next++;
            c->pc = BDP_PC_NEXT;
            break;
        default:
            return 0;
        }
    }
}

static int run_task(dma_ctx_t* ctx, int argc, char** argv) {
    wasmos_wasm_coroutine_t task;
    int32_t status = 0;

    ctx->class_bid = -1;
    ctx->req_bid = -1;
    ctx->lend_data_bid = -1;
    ctx->lend_req_bid = -1;
    for (int i = 0; i < argc && ctx->target_count < BDP_MAX_TARGETS; ++i) {
        ctx->ids[ctx->target_count] = argv[i];
        ctx->instances[ctx->target_count] = wasmos_block_fingerprint(argv[i]);
        ctx->target_count++;
    }

    g_proc_endpoint = wasmos_startup_proc_endpoint();
    g_reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_proc_endpoint < 0 || g_reply_endpoint < 0) {
        printf("[bdp] %s no process-manager channel\n", ctx->role);
        return 1;
    }
    wasmos_wasm_runtime_init(&g_runtime);
    wasmos_sys_event_loop_init(&g_loop, g_reply_endpoint, 0x5300);
    memset(&task, 0, sizeof(task));
    if (!wasmos_async_start(&g_runtime, &task, dma_task, ctx)) {
        printf("[bdp] %s task did not start\n", ctx->role);
        return 1;
    }
    for (;;) {
        (void)wasmos_wasm_coroutine_run_budget(&g_runtime, 32u);
        if (task.state == WASMOS_WASM_COROUTINE_DEAD) {
            return wasmos_wasm_coroutine_join(&task, &status) == 0 ? status : 1;
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
}

int main(int argc, char** argv) {
    static dma_ctx_t ctx;

    memset(&ctx, 0, sizeof(ctx));
    ctx.role = argc >= 2 ? argv[1] : "";
    if (argc >= 4 && strcmp(argv[1], "victim") == 0) {
        return run_victim(argv[2], (int32_t)parse_u32(argv[3], 10u));
    }
    if (argc >= 3 && strcmp(argv[1], "hostcall") == 0) {
        return run_hostcall((int32_t)parse_u32(argv[2], 16u));
    }
    if (argc >= 4 && strcmp(argv[1], "dma") == 0) {
        ctx.mode = BDP_MODE_DMA;
        ctx.phys = parse_u32(argv[2], 16u);
        return run_task(&ctx, argc - 3, argv + 3);
    }
    if (argc >= 5 && strcmp(argv[1], "lender") == 0) {
        ctx.mode = BDP_MODE_LEND;
        ctx.tag = argv[2];
        ctx.ms = (int32_t)parse_u32(argv[3], 10u);
        return run_task(&ctx, argc - 4, argv + 4);
    }
    if (argc >= 4 && strcmp(argv[1], "identify") == 0) {
        ctx.mode = BDP_MODE_IDENTIFY;
        ctx.foreign_bid = (int32_t)parse_u32(argv[2], 10u);
        return run_task(&ctx, argc - 3, argv + 3);
    }
    if (argc >= 5 && strcmp(argv[1], "xfer") == 0) {
        ctx.mode = BDP_MODE_XFER;
        ctx.foreign_bid = (int32_t)parse_u32(argv[2], 10u);
        ctx.forged_borrow = (int32_t)parse_u32(argv[3], 10u);
        return run_task(&ctx, argc - 4, argv + 4);
    }
    if (argc >= 4 && strcmp(argv[1], "flushvia") == 0) {
        ctx.mode = BDP_MODE_FLUSHVIA;
        ctx.foreign_bid = (int32_t)parse_u32(argv[2], 10u);
        return run_task(&ctx, argc - 3, argv + 3);
    }
    printf("usage: block_dma_probe victim <tag> <ms> | hostcall <phys> | dma <phys> <id>... | "
           "lender <tag> <ms> <id>... | identify <bid> <id>... | xfer <bid> <borrow> <id>... | "
           "flushvia <bid> <id>...\n");
    return 2;
}

/* spawn_refusal - asks the process manager for a watched spawn of the path it
 * is given (PROC_IPC_SPAWN_WATCHED) and reports the cause chain the process
 * manager wrote into the descriptor, read straight from the buffer rather than
 * from the reply's code word. With --verified the request carries
 * SPAWN_WATCH_FLAG_VERIFIED, as a launch of a package shown to the user as
 * verified does (docs/architecture/09-process-and-ipc.md, "Watched Spawn"):
 *
 *   [spawn-refusal] refused <arg1 name> chain <domain.CODE>@<origin> <- ... flags <n>
 *   [spawn-refusal] started pid <n>
 *
 * "chain none" means the process manager wrote no chain. The child of a spawn
 * that succeeds is left to run; it is the caller's to choose a path that is
 * refused. Log lines go to the kernel log. */
#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define SPAWN_REFUSAL_WAIT_POLLS 2000
#define SPAWN_REFUSAL_PATH_OFF ((uint32_t)sizeof(wasmos_spawn_watch_desc_t))

static wasmos_sys_event_loop_t g_loop;
static int32_t g_bid = -1;
static volatile int g_answered;

static void refusal_log(const char* line) {
    (void)wasmos_console_write(addr_cast(int32_t, line), (int32_t)strlen(line));
}

/* "<domain.CODE>@<origin> <- ..." for the chain in `err`, or "none". */
static void refusal_chain_text(const wasmos_error_t* err, char* out, size_t n) {
    size_t w = 0;
    out[0] = '\0';
    for (int i = 0; i < WASMOS_ERR_CHAIN_DEPTH && err->chain[i].domain != 0; ++i) {
        int len = snprintf(
            out + w,
            n - w,
            "%s%s@%u",
            i > 0 ? " <- " : "",
            wasmos_error_code_name(WASMOS_ERR_MAKE(err->chain[i].domain, err->chain[i].code)),
            (unsigned)err->chain[i].origin);
        if (len < 0 || (size_t)len >= n - w) {
            return;
        }
        w += (size_t)len;
    }
    if (w == 0) {
        (void)snprintf(out, n, "none");
    }
}

static void refusal_on_reply(void* user, const wasmos_ipc_message_t* msg) {
    char line[320];
    char chain[224];
    wasmos_error_t err;
    (void)user;
    g_answered = 1;
    if (msg->type == PROC_IPC_RESP) {
        (void)snprintf(line, sizeof(line), "[spawn-refusal] started pid %d\n", (int)msg->arg0);
        refusal_log(line);
        return;
    }
    wasmos_error_init(&err);
    if (wasmos_xfer_buffer_read(g_bid,
                                &err.flags,
                                (int32_t)sizeof(err.flags),
                                (int32_t)offsetof(wasmos_spawn_watch_desc_t, error_flags)) != 0 ||
        wasmos_xfer_buffer_read(g_bid,
                                err.chain,
                                (int32_t)sizeof(err.chain),
                                (int32_t)offsetof(wasmos_spawn_watch_desc_t, error_chain)) != 0) {
        wasmos_error_init(&err);
    }
    refusal_chain_text(&err, chain, sizeof(chain));
    (void)snprintf(line,
                   sizeof(line),
                   "[spawn-refusal] refused %s chain %s flags %u\n",
                   wasmos_error_code_name((wasmos_error_code_t)msg->arg1),
                   chain,
                   (unsigned)err.flags);
    refusal_log(line);
}

int main(int argc, char** argv) {
    const int verified = argc >= 2 && strcmp(argv[1], "--verified") == 0;
    if (argc < 2 + verified) {
        refusal_log("[spawn-refusal] usage: spawn_refusal [--verified] <path>\n");
        return 1;
    }
    const char* path = argv[1 + verified];
    uint32_t path_len = (uint32_t)strlen(path);
    int32_t proc_ep = wasmos_startup_proc_endpoint();
    int32_t ep = wasmos_ipc_create_endpoint();
    if (proc_ep < 0 || ep < 0 || path_len == 0 || path_len > SPAWN_WATCH_PATH_MAX) {
        refusal_log("[spawn-refusal] setup failed\n");
        return 1;
    }
    wasmos_spawn_watch_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = SPAWN_WATCH_DESC_VERSION;
    desc.notify_endpoint = (uint32_t)ep;
    desc.path_off = SPAWN_REFUSAL_PATH_OFF;
    desc.path_len = path_len;
    desc.flags = verified ? SPAWN_WATCH_FLAG_VERIFIED : 0u;
    /* The descriptor's buffer is this process's; the process manager is lent
     * READ|WRITE to read the request and write the answer, and the release at
     * the end revokes that. */
    const int32_t size = (int32_t)(SPAWN_REFUSAL_PATH_OFF + path_len);
    g_bid = wasmos_xfer_buffer_acquire(size);
    if (g_bid < 0 || wasmos_xfer_buffer_write(g_bid, &desc, (int32_t)sizeof(desc), 0) != 0 ||
        wasmos_xfer_buffer_write(g_bid, path, (int32_t)path_len, (int32_t)SPAWN_REFUSAL_PATH_OFF) !=
            0 ||
        wasmos_xfer_buffer_borrow(
            proc_ep, g_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0) {
        refusal_log("[spawn-refusal] buffer setup failed\n");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, ep, 0x100);
    if (wasmos_sys_intent_send(&g_loop,
                               proc_ep,
                               ep,
                               PROC_IPC_SPAWN_WATCHED,
                               g_bid,
                               0,
                               size,
                               0,
                               refusal_on_reply,
                               0,
                               0) != 0) {
        refusal_log("[spawn-refusal] request failed\n");
        (void)wasmos_xfer_buffer_release(g_bid);
        return 1;
    }
    for (int32_t i = 0; i < SPAWN_REFUSAL_WAIT_POLLS && !g_answered; ++i) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
    (void)wasmos_xfer_buffer_release(g_bid);
    return g_answered ? 0 : 1;
}

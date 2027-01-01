/* priv_deputy - an unprivileged process asking the process manager to spawn a
 * privileged package, priv_probe, which declares svc.control.
 *
 * It holds neither svc.control nor spawn.grant, so the kernel must refuse
 * priv_probe its svc.control: otherwise any process could start a privileged
 * package and steer it with arguments of its choosing. The kernel refuses the
 * spawn itself, before any child exists, and logs why; the answer this process
 * gets says so ("[priv-deputy] spawn refused proc_spawn.CAP_NOT_GRANTABLE"),
 * where a child that was created is "spawn started pid <n>". Log lines go to
 * the kernel log, "[priv-deputy] ...".
 *
 * `priv_deputy exit` sends the same request and exits without waiting for the
 * answer, so the process manager decides the grant while the requester is
 * exiting or already a zombie; it must still hold only what the requester held
 * when it asked. */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define PRIV_DEPUTY_WAIT_POLLS 2000

static const char k_path[] = "/examples/probes/priv_probe.wap";
static wasmos_sys_event_loop_t g_loop;
static volatile int g_answered;

static void deputy_log(const char* what, int32_t value) {
    char line[96];
    (void)snprintf(line, sizeof(line), "[priv-deputy] %s %d\n", what, (int)value);
    (void)wasmos_console_write(addr_cast(int32_t, line), (int32_t)strlen(line));
}

static void deputy_on_reply(void* user, const wasmos_ipc_message_t* msg) {
    char line[96];
    (void)user;
    if (msg && msg->type == PROC_IPC_RESP)
        (void)snprintf(line, sizeof(line), "[priv-deputy] spawn started pid %d\n", (int)msg->arg0);
    else
        (void)snprintf(line,
                       sizeof(line),
                       "[priv-deputy] spawn refused %s\n",
                       msg ? wasmos_error_code_name((wasmos_error_code_t)msg->arg1) : "?");
    (void)wasmos_console_write(addr_cast(int32_t, line), (int32_t)strlen(line));
    g_answered = 1;
}

int main(int argc, char** argv) {
    int exit_at_once = argc > 1 && strcmp(argv[1], "exit") == 0;
    int32_t proc_ep = wasmos_startup_proc_endpoint();
    int32_t ep = wasmos_ipc_create_endpoint();
    if (proc_ep < 0 || ep < 0) {
        deputy_log("no endpoint", -1);
        return 1;
    }
    /* The process manager reads the path from this buffer while it handles the
     * request, so the buffer is kept until the answer arrives. */
    int32_t path_len = (int32_t)(sizeof(k_path) - 1u);
    int32_t bid = wasmos_xfer_buffer_acquire(path_len + 1);
    if (bid < 0 || wasmos_xfer_buffer_write(bid, k_path, path_len, 0) != 0) {
        deputy_log("buffer setup failed", bid);
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, ep, 0x100);
    if (wasmos_sys_intent_send(&g_loop,
                               proc_ep,
                               ep,
                               PROC_IPC_SPAWN_PATH,
                               0,
                               (bid << 12) | (path_len & 0xFFF),
                               0,
                               0,
                               deputy_on_reply,
                               0,
                               0) != 0) {
        deputy_log("spawn request failed", -1);
        (void)wasmos_xfer_buffer_release(bid);
        return 1;
    }
    if (exit_at_once) {
        deputy_log("exiting after the request", 0);
        return 0; /* the buffer is released with the process */
    }
    for (int32_t i = 0; i < PRIV_DEPUTY_WAIT_POLLS && !g_answered; ++i) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
    (void)wasmos_xfer_buffer_release(bid);
    return g_answered ? 0 : 1;
}

/* spawn_reply_probe - prints the process manager's reply to a spawn answered
 * at the child's READY (tests/test_spawn_ready_codes.py).
 *
 * Usage: spawn_reply_probe [--sync <timeout_ms>] <path>
 *
 * Without --sync it sends PROC_IPC_SPAWN_PATH, which the process manager
 * answers at READY for a package that must report it (a service or driver);
 * with --sync, PROC_IPC_SPAWN_PATH_SYNC with that deadline. Neither asks for
 * auto-reap, so a child that ended stays a zombie this process may wait on.
 * The path travels in a transfer buffer this process owns, which the process
 * manager reads by ownership (abi/opcodes.yaml). Prints one line:
 *
 *   "[spawn-reply] resp pid <arg0> flags <arg1>"
 *   "[spawn-reply] error <name of arg1> op 0x<arg0> pid <arg2>"
 *   "[spawn-reply] other type 0x<type>"
 *
 * or a "[spawn-reply] ..." line naming why no request was sent. */
#include <stdint.h>
#include <stdlib.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

static wasmos_sys_event_loop_t g_loop;
static volatile int g_answered;

static void probe_log(const char* line) {
    (void)wasmos_console_write(addr_cast(int32_t, line), (int32_t)strlen(line));
}

static void probe_on_reply(void* user, const wasmos_ipc_message_t* msg) {
    char line[160];
    (void)user;
    g_answered = 1;
    if (msg->type == PROC_IPC_RESP) {
        (void)snprintf(line,
                       sizeof(line),
                       "[spawn-reply] resp pid %d flags %u\n",
                       (int)msg->arg0,
                       (unsigned)msg->arg1);
    } else if (msg->type == PROC_IPC_ERROR) {
        (void)snprintf(line,
                       sizeof(line),
                       "[spawn-reply] error %s op 0x%x pid %d\n",
                       wasmos_error_code_name((wasmos_error_code_t)msg->arg1),
                       (unsigned)msg->arg0,
                       (int)msg->arg2);
    } else {
        (void)snprintf(line, sizeof(line), "[spawn-reply] other type 0x%x\n", (unsigned)msg->type);
    }
    probe_log(line);
}

int main(int argc, char** argv) {
    int sync = argc >= 4 && strcmp(argv[1], "--sync") == 0;
    if (argc != (sync ? 4 : 2)) {
        probe_log("[spawn-reply] usage: spawn_reply_probe [--sync <timeout_ms>] <path>\n");
        return 1;
    }
    const char* path = argv[sync ? 3 : 1];
    int32_t timeout_ms = 0;
    if (sync) {
        char* end = 0;
        const long value = strtol(argv[2], &end, 10);
        if (end == argv[2] || *end != '\0' || value <= 0 || value > INT32_MAX) {
            probe_log("[spawn-reply] the timeout is not a positive number of ms\n");
            return 1;
        }
        timeout_ms = (int32_t)value;
    }
    const uint32_t path_len = (uint32_t)strlen(path);
    const int32_t proc_ep = wasmos_startup_proc_endpoint();
    const int32_t ep = wasmos_ipc_create_endpoint();
    if (proc_ep < 0 || ep < 0 || path_len == 0 || path_len > 0xFFFu) {
        probe_log("[spawn-reply] setup failed\n");
        return 1;
    }
    const int32_t bid = wasmos_xfer_buffer_acquire((int32_t)path_len + 1);
    if (bid < 0 || wasmos_xfer_buffer_write(bid, path, (int32_t)path_len, 0) != 0) {
        probe_log("[spawn-reply] buffer setup failed\n");
        return 1;
    }
    /* The spawn-path argument word abi/opcodes.yaml defines: the buffer id and
     * the path length. */
    const int32_t path_word = (int32_t)(((uint32_t)bid << 12) | path_len);
    wasmos_sys_event_loop_init(&g_loop, ep, 0x100);
    if (wasmos_sys_intent_send(&g_loop,
                               proc_ep,
                               ep,
                               sync ? PROC_IPC_SPAWN_PATH_SYNC : PROC_IPC_SPAWN_PATH,
                               0,
                               path_word,
                               0,
                               timeout_ms,
                               probe_on_reply,
                               0,
                               0) != 0) {
        probe_log("[spawn-reply] request failed\n");
        (void)wasmos_xfer_buffer_release(bid);
        return 1;
    }
    /* The loop parks until a message arrives (poll_timeout_ms 0). The process
     * manager answers at the child's READY, at its end, or at the deadline;
     * without --sync there is no deadline, so a child that neither reports
     * ready nor ends keeps this process waiting. */
    while (!g_answered) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
    (void)wasmos_xfer_buffer_release(bid);
    return 0;
}

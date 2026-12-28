/* fsb_probe - the test-only client of an fs backend's channel
 * (docs/architecture/33-completion-ports.md, "What a backend believes, and
 * from whom", "The backend protocol"; tests/test_fs_backend_channel.py).
 *
 *   fsb_probe <case> <instance>
 *   fsb_probe sum <path> <tag>
 *
 * It finds the backend registered under the `fs.backend` class with the class
 * instance <instance> (hex), opens a completion channel to it with the client
 * library of wasmos/chan.h, and runs one case, printing one "[fsb] ..." line
 * of what it observed:
 *
 *   info     BACKEND_INFO's reply words and its result, the mount name
 *   badreq   an FSMGR_IPC_* administration opcode completes BAD_REQUEST
 *   pool     three channels at once: any context but fs-manager's shares a
 *            pool of two, and the third is refused
 *   refuse   every opcode of the backend protocol but BACKEND_INFO, the
 *            UNMOUNT SHUTDOWN included, completes FS_NOT_AUTHORIZED; a
 *            BACKEND_INFO after them is still answered
 *   early    subscribes to the `fs.backend` class instead of looking it up,
 *            prints "[fsb] subscribed" once the subscription stands, and
 *            opens the channel on the ADD of <instance>, as soon as the
 *            backend registers: before it has answered fs-manager's first
 *            BACKEND_INFO, while it may still be bringing itself up. Then
 *            as info, printed as "[fsb] early ...". Gives up after
 *            FSB_EARLY_WAIT_MS without that ADD.
 *   ipcstat  no channel: sends the backend a plain-IPC FS_IPC_STAT_REQ of "/x"
 *            (the path in a buffer lent to it) and prints "[fsb] ipcstat
 *            type=0x<answer type> status=<code> answers=<n>", n the answers
 *            to it within FSB_IPCSTAT_LISTEN_MS: a backend serves fs requests
 *            on channels only and answers one arriving as IPC once, refused.
 *
 * `sum` is no channel case: it reads the file at <path> through fs-manager
 * with libc and prints "[fsb] sum tag=<tag> status=... bytes=<n>
 * fnv=<FNV-1a 32 of the bytes>", the load several of which, run at once,
 * put on one backend (tests/test_wfs_mount_read.py).
 *
 * This probe is not fs-manager: the backend admits it from the shared pool,
 * answers its BACKEND_INFO, and serves it nothing else. The probe holds one
 * channel per case unless the case opens more, and exits when the case ends;
 * its channels drop with it.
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
#define FSB_SUBSCRIBE_REQUEST 0x46534202
#define FSB_IPCSTAT_REQUEST 0x46534203
/* How long the ipcstat case listens for further answers after the first. */
#define FSB_IPCSTAT_LISTEN_MS 1000
/* How long the early case waits for the backend's ADD. */
#define FSB_EARLY_WAIT_MS 60000
#define FSB_TICK_MS 100
/* Every open and request ends by this deadline at the latest. */
#define FSB_DEADLINE_MS 10000
/* The channel's inline result space: results larger than this go into the
 * result buffer. */
#define FSB_INLINE 64u
#define FSB_SHUTDOWN_REASON_UNMOUNT 2u

typedef enum {
    FSB_CASE_INFO,
    FSB_CASE_BADREQ,
    FSB_CASE_POOL,
    FSB_CASE_REFUSE,
    FSB_CASE_EARLY,
    FSB_CASE_IPCSTAT,
} fsb_case_t;

static fsb_case_t g_case;
static uint32_t g_instance;
static int32_t g_proc_endpoint = -1;
static int32_t g_endpoint = -1; /* hangups, the class answers and events */
static uint32_t g_backend;      /* the backend's endpoint */
static wasmos_sys_chan_client_t g_cl;
static wasmos_sys_chan_t g_chan[3];
static int32_t g_open_status[3];
static int g_opened;
static int g_finished;
static int g_exit = 1;
static uint32_t g_pc;

/* The last request's end, copied out of its callback. */
static int32_t g_status;
static uint32_t g_reply[4];
static uint8_t g_result[512];
static uint32_t g_result_len;

/* The refuse case: the opcode asked last, how many were asked and refused,
 * and the first that was not refused, with its status. */
static uint32_t g_opcode;
static uint32_t g_asked;
static uint32_t g_refused;
static uint32_t g_other_opcode;
static int32_t g_other_status;

static void advance(void);
static void finish(int code);

/* The ipcstat case: its path buffer, the first answer and how many came. */
static int32_t g_ipc_bid = -1;
static int32_t g_ipc_type;
static int32_t g_ipc_status;
static uint32_t g_ipc_answers;
static uint32_t g_ipc_listened_ms;

/* Send the backend FS_IPC_STAT_REQ of "/x" as a message: arg0 the path's
 * length, arg2 the buffer holding it, arg3 the backend's borrow of it. */
static void ipcstat_send(void) {
    static const char path[] = "/x";
    int32_t borrow = -1;
    g_ipc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(path));
    if (g_ipc_bid >= 0 &&
        wasmos_xfer_buffer_write(g_ipc_bid, path, (int32_t)sizeof(path), 0) == 0) {
        borrow = wasmos_xfer_buffer_borrow(
            (int32_t)g_backend, g_ipc_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    }
    if (borrow < 0 || wasmos_ipc_send((int32_t)g_backend,
                                      g_endpoint,
                                      FS_IPC_STAT_REQ,
                                      FSB_IPCSTAT_REQUEST,
                                      (int32_t)sizeof(path) - 1,
                                      0,
                                      g_ipc_bid,
                                      borrow) != 0) {
        printf("[fsb] ipcstat not sent\n");
        finish(1);
    }
}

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

/* The refuse case's next request: opcode g_opcode with a payload that would
 * be well formed for it -- a path record and "/x", or the reason of an
 * UNMOUNT -- so the refusal is the backend's judgement of the sender, not of
 * the payload. */
static void submit_refused(void) {
    uint8_t payload[sizeof(wasmos_fs_path_req_t) + 2u];
    wasmos_fs_path_req_t h;
    memset(&h, 0, sizeof(h));
    if (g_opcode == (uint32_t)WASMOS_IPC_SHUTDOWN_REQ) {
        uint32_t reason = FSB_SHUTDOWN_REASON_UNMOUNT;
        (void)submit(g_opcode, &reason, sizeof(reason), 0u);
        return;
    }
    h.path_len = 2u;
    memcpy(payload, &h, sizeof(h));
    memcpy(payload + sizeof(h), "/x", 2u);
    (void)submit(g_opcode, payload, sizeof(payload), FSB_INLINE);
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
            if (g_case == FSB_CASE_IPCSTAT) {
                ipcstat_send();
                return;
            }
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
            if (g_case == FSB_CASE_INFO || g_case == FSB_CASE_EARLY) {
                /* Larger than the inline space: the result goes into a slice. */
                (void)submit(FSMGR_IPC_BACKEND_INFO_REQ, 0, 0, 128u);
                g_pc = 10;
            } else if (g_case == FSB_CASE_BADREQ) {
                uint8_t zero[16] = {0};
                (void)submit(FSMGR_IPC_MOUNT_REQ, zero, sizeof(zero), 0u);
                g_pc = 20;
            } else {
                g_opcode = (uint32_t)FS_IPC_OPEN_REQ;
                submit_refused();
                g_pc = 30;
            }
            return;

        /* info */
        case 10: {
            /* The result is the mount name, reply[2] bytes, then the source
             * id. The early case reports the same answer under its own name. */
            char name[64];
            uint32_t n = g_reply[2] <= g_result_len ? g_reply[2] : 0u;
            if (n >= sizeof(name)) {
                n = (uint32_t)sizeof(name) - 1u;
            }
            memcpy(name, g_result, n);
            name[n] = '\0';
            printf("[fsb] %s status=%s kind=%u type=%u name=%s\n",
                   g_case == FSB_CASE_EARLY ? "early" : "info",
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

        /* refuse: every opcode from FS_IPC_OPEN_REQ up to BACKEND_INFO, then
         * the UNMOUNT, then a BACKEND_INFO. */
        case 30:
            g_asked++;
            if (g_status == WASMOS_ERR_FS_NOT_AUTHORIZED) {
                g_refused++;
            } else if (g_other_opcode == 0u) {
                g_other_opcode = g_opcode;
                g_other_status = g_status;
            }
            if (g_opcode == (uint32_t)WASMOS_IPC_SHUTDOWN_REQ) {
                (void)submit(FSMGR_IPC_BACKEND_INFO_REQ, 0, 0, 128u);
                g_pc = 31;
                return;
            }
            g_opcode = g_opcode + 1u == (uint32_t)FSMGR_IPC_BACKEND_INFO_REQ
                           ? (uint32_t)WASMOS_IPC_SHUTDOWN_REQ
                           : g_opcode + 1u;
            submit_refused();
            g_pc = 30;
            return;
        case 31:
            printf("[fsb] refuse asked=%u refused=%u other=0x%x:%s info=%s\n",
                   (unsigned)g_asked,
                   (unsigned)g_refused,
                   (unsigned)g_other_opcode,
                   g_other_opcode ? err_name(g_other_status) : "none",
                   err_name(g_status));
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

/* Subscribe g_endpoint to the class's events. The class name travels in a
 * buffer this probe owns, released at the answer. */
static int32_t subscribe_send(int32_t* out_bid) {
    const char name[] = FSMGR_BACKEND_CLASS;
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(name));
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
                           SVC_IPC_SUBSCRIBE_CLASS_REQ,
                           FSB_SUBSCRIBE_REQUEST,
                           g_endpoint,
                           bid,
                           0,
                           0);
}

/* Read the file at `path` to its end and print its length and FNV-1a 32. */
static int sum_file(const char* path, const char* tag) {
    uint8_t chunk[512];
    uint32_t h = 2166136261u;
    uint32_t total = 0;
    size_t n;
    FILE* f = fopen(path, "rb");
    if (!f) {
        printf("[fsb] sum tag=%s status=open-failed bytes=0 fnv=0\n", tag);
        return 1;
    }
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        for (size_t i = 0; i < n; ++i) {
            h = (h ^ chunk[i]) * 16777619u;
        }
        total += (uint32_t)n;
    }
    int failed = ferror(f);
    fclose(f);
    printf("[fsb] sum tag=%s status=%s bytes=%u fnv=%08x\n",
           tag,
           failed ? "read-failed" : "ok",
           (unsigned)total,
           (unsigned)h);
    return failed ? 1 : 0;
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
        {"badreq", FSB_CASE_BADREQ},
        {"pool", FSB_CASE_POOL},
        {"refuse", FSB_CASE_REFUSE},
        {"early", FSB_CASE_EARLY},
        {"ipcstat", FSB_CASE_IPCSTAT},
    };
    int known = 0;
    if (argc >= 4 && strcmp(argv[1], "sum") == 0) {
        return sum_file(argv[2], argv[3]);
    }
    if (argc >= 3) {
        for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            if (strcmp(argv[1], cases[i].name) == 0) {
                g_case = cases[i].c;
                known = 1;
            }
        }
    }
    if (!known) {
        printf("usage: fsb_probe info|badreq|pool|refuse|early|ipcstat <instance-hex>\n"
               "       fsb_probe sum <path> <tag>\n");
        return 2;
    }
    /* strtoll: an instance is a full 32-bit value, which strtol (32-bit long
     * here) saturates at 0x7fffffff.
     * TODO(#1132): libc has no strtoul, so a negative or over-long argument
     * wraps silently instead of being refused; parse it as unsigned once
     * libc has strtoul. */
    g_instance = (uint32_t)strtoll(argv[2], 0, 16);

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
    int32_t rc = g_case == FSB_CASE_EARLY ? subscribe_send(&bid) : lookup_send(&bid);
    if (rc != 0) {
        printf("[fsb] class request not sent: %s\n", err_name(rc));
        return 1;
    }
    uint32_t waited_ms = 0;
    for (;;) {
        wasmos_sys_chan_client_poll(&g_cl);
        if (g_finished) {
            break;
        }
        if (g_case == FSB_CASE_EARLY && g_backend == 0u && waited_ms >= FSB_EARLY_WAIT_MS) {
            printf("[fsb] early status=timeout kind=0 type=0 name=\n");
            return 1;
        }
        int32_t ready = wasmos_ipc_select_wait_timeout(sel, FSB_TICK_MS);
        if (ready != g_endpoint) {
            waited_ms += FSB_TICK_MS;
            if (g_ipc_answers != 0u &&
                (g_ipc_listened_ms += FSB_TICK_MS) >= FSB_IPCSTAT_LISTEN_MS) {
                printf("[fsb] ipcstat type=0x%x status=%s answers=%u\n",
                       (unsigned)g_ipc_type,
                       err_name(g_ipc_status),
                       (unsigned)g_ipc_answers);
                (void)wasmos_xfer_buffer_release(g_ipc_bid);
                return 0;
            }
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
        } else if (m.request_id == FSB_IPCSTAT_REQUEST) {
            if (g_ipc_answers++ == 0u) {
                g_ipc_type = m.type;
                g_ipc_status = m.type == FS_IPC_ERROR ? m.arg0 : 0;
            }
        } else if (m.request_id == FSB_SUBSCRIBE_REQUEST && bid >= 0) {
            (void)wasmos_xfer_buffer_release(bid);
            bid = -1;
            if (m.type != SVC_IPC_SUBSCRIBE_CLASS_RESP) {
                printf("[fsb] subscription refused\n");
                return 1;
            }
            printf("[fsb] subscribed\n");
        } else if (m.type == SVC_IPC_CLASS_EVENT && g_case == FSB_CASE_EARLY && g_backend == 0u &&
                   m.arg0 == SVC_CLASS_EVENT_ADD && (uint32_t)m.arg1 == g_instance) {
            g_backend = (uint32_t)m.arg2;
            advance();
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

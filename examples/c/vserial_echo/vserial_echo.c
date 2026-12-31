/* vserial_echo - a client of the virtio console's named ports.
 *
 * Usage: vserial_echo <port-name> [echo | flood <bytes> | full]
 *
 * A client of the virtio console driver's named-port protocol
 * (VIRTIO_SERIAL_IPC_*, wasmos_driver_abi.h, docs/architecture/21). It awaits
 * the service "virtio-serial", owns one transfer buffer lent to the driver with
 * READ and WRITE, and sends every request as an IPC future on its event loop:
 * request descriptors at VS_DESC_OFFSET / VS_DESC2_OFFSET of the buffer, the
 * bytes they move at VS_DATA_OFFSET. Nothing waits on a reply outside the loop.
 *
 * Every line it prints starts "vserial-echo <port-name>: " and goes to its
 * output (the kernel log when it runs as a unit), which
 * tests/test_virtio_serial_ports.py reads. Every mode first
 *   1. opens a name no port carries and expects NO_SUCH_PORT
 *      ("unknown port refused"); a device without MULTIPORT answers
 *      NO_MULTIPORT instead ("no multiport"), and the program ends there with
 *      status 0;
 *   2. opens <port-name> ("open ok host=<0|1>").
 *
 * echo (the default):
 *   3. with the host side closed, sends one byte and expects NOT_CONNECTED
 *      ("write refused, host not connected");
 *   4. sends a READ and, while it waits, a CLOSE: the CLOSE is answered and the
 *      READ with CLOSED ("close answered the waiting read"), then opens the
 *      port again ("closed and reopened host=<0|1>");
 *   5. forever: READs what the host sent and WRITEs it back ("echoed <n>
 *      bytes" per READ). A port the device removes answers PORT_REMOVED
 *      ("port removed"); the program asks again every VS_REMOVED_RETRY_MS
 *      until the device adds the port back and the handle names nothing
 *      (BAD_HANDLE, "handle released"), then opens the new port by name
 *      ("re-added port opened host=<0|1>") and goes on echoing.
 * flood <bytes>: WRITEs <bytes> bytes, byte i being i % 251, and reports
 *   "flood wrote <bytes>"; then holds the port with a READ that the host never
 *   answers.
 * full: fills its own reply endpoint with messages to itself until the kernel
 *   refuses one, sends a WRITE of "full\n" while the queue is full, waits
 *   VS_FULL_HOLD_MS before draining it, and reports whether the WRITE's answer
 *   arrived within VS_FULL_DEADLINE_MS ("answer survived a full queue") or not
 *   ("answer lost"). The driver answers that WRITE while the queue is full.
 *
 * Any other answer ends it with the code ("<step> failed <code>") as its exit
 * status. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wasmos/api.h"
#include "wasmos/coroutine_wasm.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define VS_NAME_TIMEOUT_MS 10000
#define VS_POLL_MS 100
#define VS_BUF_SIZE 4096
#define VS_DESC_OFFSET 0u
#define VS_DESC2_OFFSET 32u
#define VS_DATA_OFFSET 64u
#define VS_CHUNK 1024u
#define VS_FLOOD_CHUNK 3072u
#define VS_REMOVED_RETRY_MS 200
#define VS_FULL_HOLD_MS 300
#define VS_FULL_DEADLINE_MS 5000
#define VS_SELF_MSG_TYPE 0x7F00
#define VS_UNKNOWN_NAME "wasmos.test.no-such-port"

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static int32_t g_reply_ep = -1;
static int32_t g_driver_ep = -1;
static int32_t g_buf = -1;
static const char* g_port = "";

/* RESP resolves; ERROR rejects with the packed code it carries. */
static int32_t vs_reply_status(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (reply->type == VIRTIO_SERIAL_IPC_RESP) {
        return 0;
    }
    if (reply->type == VIRTIO_SERIAL_IPC_ERROR && (int32_t)reply->arg0 < 0) {
        return (int32_t)reply->arg0;
    }
    return WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS;
}

/* Messages no future claims -- the ones `full` sends itself -- are dropped. */
static void vs_on_unclaimed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

static void vs_say(const char* what) {
    (void)printf("vserial-echo %s: %s\n", g_port, what);
}

/* Runs the loop until `future` settles. Returns 0 with the resolved value in
 * *out_value (optional), or the code it was rejected with. */
static int32_t vs_await(wasmos_future_t* future, uintptr_t* out_value) {
    int32_t status = WASMOS_ERR_LIBSYS_BAD_ARGS;
    uintptr_t value = 0;
    if (!future) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    while (!wasmos_future_poll(future, &status, &value)) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
        wasmos_sys_svc_watch_set_expire(&g_watches);
    }
    if (out_value) {
        *out_value = value;
    }
    return status;
}

/* Writes a descriptor naming `handle` and `len` bytes at `offset` at
 * `desc_offset` of the buffer and sends it as `type` through `op`. Returns the
 * future, or NULL when the descriptor could not be written. */
static wasmos_future_t* vs_send(wasmos_sys_wasm_ipc_future_t* op, int32_t type,
                                uint32_t desc_offset, uint32_t handle, uint32_t offset,
                                uint32_t len) {
    virtio_serial_request_t req = {VIRTIO_SERIAL_REQUEST_VERSION, handle, 0u, offset, len};
    if (wasmos_xfer_buffer_write(g_buf, &req, (int32_t)sizeof(req), (int32_t)desc_offset) < 0) {
        return 0;
    }
    wasmos_sys_wasm_ipc_future_init(op, vs_reply_status, 0);
    return wasmos_sys_wasm_ipc_future_send(&g_loop,
                                           op,
                                           g_driver_ep,
                                           g_reply_ep,
                                           type,
                                           g_buf,
                                           (int32_t)desc_offset,
                                           (int32_t)sizeof(req),
                                           0,
                                           0);
}

/* The reply arguments of a settled future. */
static void vs_reply_args(wasmos_sys_wasm_ipc_future_t* op, int32_t* a0, int32_t* a1) {
    const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(op);
    if (a0) {
        *a0 = reply ? (int32_t)reply->arg0 : 0;
    }
    if (a1) {
        *a1 = reply ? (int32_t)reply->arg1 : 0;
    }
}

/* Sends one request and awaits its reply. Returns 0 with the reply's arg0 and
 * arg1 in *a0 / *a1 (optional), or the code the request was refused with. */
static int32_t vs_request(int32_t type, uint32_t handle, uint32_t offset, uint32_t len, int32_t* a0,
                          int32_t* a1) {
    static wasmos_sys_wasm_ipc_future_t op;
    wasmos_future_t* future = vs_send(&op, type, VS_DESC_OFFSET, handle, offset, len);
    if (!future) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    int32_t rc = vs_await(future, 0);
    if (rc == 0) {
        vs_reply_args(&op, a0, a1);
    }
    return rc;
}

static int32_t vs_open(const char* name, int32_t* handle, int32_t* host) {
    uint32_t len = (uint32_t)strlen(name);
    int32_t rc = wasmos_xfer_buffer_write(g_buf, name, (int32_t)len, (int32_t)VS_DATA_OFFSET);
    if (rc < 0) {
        return rc;
    }
    return vs_request(VIRTIO_SERIAL_IPC_OPEN_REQ, 0u, VS_DATA_OFFSET, len, handle, host);
}

static int32_t vs_fail(const char* step, int32_t code) {
    (void)printf("vserial-echo %s: %s failed %d\n", g_port, step, (int)code);
    return code;
}

/* WRITEs the `len` bytes already at VS_DATA_OFFSET, in as many WRITEs as the
 * driver takes them in, each naming the bytes not yet taken. */
static int32_t vs_write_all(uint32_t handle, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        int32_t n = 0;
        int32_t rc = vs_request(
            VIRTIO_SERIAL_IPC_WRITE_REQ, handle, VS_DATA_OFFSET + done, len - done, &n, 0);
        if (rc != 0) {
            return rc;
        }
        if (n <= 0 || (uint32_t)n > len - done) {
            return WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS;
        }
        done += (uint32_t)n;
    }
    return 0;
}

/* A READ waiting on the driver, then a CLOSE behind it: the CLOSE answers the
 * READ with CLOSED. Then the port is opened again. */
static int32_t vs_close_check(int32_t* handle, int32_t* host) {
    static wasmos_sys_wasm_ipc_future_t read_op;
    static wasmos_sys_wasm_ipc_future_t close_op;
    wasmos_future_t* read_future = vs_send(&read_op,
                                           VIRTIO_SERIAL_IPC_READ_REQ,
                                           VS_DESC_OFFSET,
                                           (uint32_t)*handle,
                                           VS_DATA_OFFSET,
                                           VS_CHUNK);
    wasmos_future_t* close_future =
        vs_send(&close_op, VIRTIO_SERIAL_IPC_CLOSE_REQ, VS_DESC2_OFFSET, (uint32_t)*handle, 0u, 0u);
    int32_t rc = vs_await(close_future, 0);
    if (rc != 0) {
        return vs_fail("close", rc);
    }
    rc = vs_await(read_future, 0);
    if (rc != WASMOS_ERR_VSERIAL_CLOSED) {
        return vs_fail("read across a close", rc == 0 ? WASMOS_ERR_LIBSYS_BAD_ARGS : rc);
    }
    vs_say("close answered the waiting read");
    rc = vs_open(g_port, handle, host);
    if (rc != 0) {
        return vs_fail("reopen", rc);
    }
    (void)printf("vserial-echo %s: closed and reopened host=%d\n", g_port, (int)*host);
    return 0;
}

/* The device removed the port under `*handle`: asks until the device adds it
 * back (the handle then names nothing), and opens the new port by name. */
static int32_t vs_await_readd(int32_t* handle) {
    int32_t rc;
    vs_say("port removed");
    do {
        (void)wasmos_sched_sleep_ms(VS_REMOVED_RETRY_MS);
        rc = vs_request(
            VIRTIO_SERIAL_IPC_READ_REQ, (uint32_t)*handle, VS_DATA_OFFSET, VS_CHUNK, 0, 0);
    } while (rc == WASMOS_ERR_VSERIAL_PORT_REMOVED);
    if (rc != WASMOS_ERR_VSERIAL_BAD_HANDLE) {
        return vs_fail("read on a removed port", rc == 0 ? WASMOS_ERR_LIBSYS_BAD_ARGS : rc);
    }
    vs_say("handle released");
    int32_t host = 0;
    do {
        rc = vs_open(g_port, handle, &host);
        if (rc == WASMOS_ERR_VSERIAL_NO_SUCH_PORT || rc == WASMOS_ERR_VSERIAL_PORT_IN_USE) {
            (void)wasmos_sched_sleep_ms(VS_REMOVED_RETRY_MS);
        }
    } while (rc == WASMOS_ERR_VSERIAL_NO_SUCH_PORT || rc == WASMOS_ERR_VSERIAL_PORT_IN_USE);
    if (rc != 0) {
        return vs_fail("open of the re-added port", rc);
    }
    (void)printf("vserial-echo %s: re-added port opened host=%d\n", g_port, (int)host);
    return 0;
}

static int32_t vs_echo(int32_t handle, int32_t host) {
    int32_t rc;
    if (!host) {
        rc = wasmos_xfer_buffer_write(g_buf, "?", 1, (int32_t)VS_DATA_OFFSET);
        if (rc == 0) {
            rc =
                vs_request(VIRTIO_SERIAL_IPC_WRITE_REQ, (uint32_t)handle, VS_DATA_OFFSET, 1u, 0, 0);
        }
        if (rc != WASMOS_ERR_VSERIAL_NOT_CONNECTED) {
            return vs_fail("write with the host closed", rc == 0 ? WASMOS_ERR_LIBSYS_BAD_ARGS : rc);
        }
        vs_say("write refused, host not connected");
    }
    rc = vs_close_check(&handle, &host);
    if (rc != 0) {
        return rc;
    }
    for (;;) {
        int32_t n = 0;
        rc = vs_request(
            VIRTIO_SERIAL_IPC_READ_REQ, (uint32_t)handle, VS_DATA_OFFSET, VS_CHUNK, &n, 0);
        if (rc == WASMOS_ERR_VSERIAL_PORT_REMOVED) {
            rc = vs_await_readd(&handle);
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        if (rc != 0) {
            return vs_fail("read", rc);
        }
        if (n <= 0 || (uint32_t)n > VS_CHUNK) {
            return vs_fail("read", WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS);
        }
        rc = vs_write_all((uint32_t)handle, (uint32_t)n);
        if (rc != 0) {
            return vs_fail("write", rc);
        }
        (void)printf("vserial-echo %s: echoed %d bytes\n", g_port, (int)n);
    }
}

static int32_t vs_flood(int32_t handle, uint32_t total) {
    static uint8_t chunk[VS_FLOOD_CHUNK];
    uint32_t sent = 0;
    while (sent < total) {
        uint32_t n = total - sent < VS_FLOOD_CHUNK ? total - sent : VS_FLOOD_CHUNK;
        for (uint32_t i = 0; i < n; ++i) {
            chunk[i] = (uint8_t)((sent + i) % 251u);
        }
        int32_t rc = wasmos_xfer_buffer_write(g_buf, chunk, (int32_t)n, (int32_t)VS_DATA_OFFSET);
        if (rc == 0) {
            rc = vs_write_all((uint32_t)handle, n);
        }
        if (rc != 0) {
            return vs_fail("flood write", rc);
        }
        sent += n;
    }
    (void)printf("vserial-echo %s: flood wrote %u\n", g_port, (unsigned)total);
    int32_t rc =
        vs_request(VIRTIO_SERIAL_IPC_READ_REQ, (uint32_t)handle, VS_DATA_OFFSET, VS_CHUNK, 0, 0);
    return vs_fail("hold", rc == 0 ? WASMOS_ERR_LIBSYS_BAD_ARGS : rc);
}

static int32_t vs_full(int32_t handle) {
    static wasmos_sys_wasm_ipc_future_t op;
    int32_t filled = 0;
    while (wasmos_ipc_send(g_reply_ep, g_reply_ep, VS_SELF_MSG_TYPE, 0, 0, 0, 0, 0) == 0) {
        filled++;
    }
    int32_t rc = wasmos_xfer_buffer_write(g_buf, "full\n", 5, (int32_t)VS_DATA_OFFSET);
    wasmos_future_t* future = rc == 0 ? vs_send(&op,
                                                VIRTIO_SERIAL_IPC_WRITE_REQ,
                                                VS_DESC_OFFSET,
                                                (uint32_t)handle,
                                                VS_DATA_OFFSET,
                                                5u)
                                      : 0;
    if (!future) {
        return vs_fail("full write", WASMOS_ERR_LIBSYS_BAD_ARGS);
    }
    (void)wasmos_sched_sleep_ms(VS_FULL_HOLD_MS);
    int32_t deadline = wasmos_sched_ticks() + VS_FULL_DEADLINE_MS * WASMOS_SCHED_TICK_HZ / 1000;
    int32_t status = 0;
    uintptr_t value = 0;
    g_loop.poll_timeout_ms = VS_POLL_MS;
    while (!wasmos_future_poll(future, &status, &value)) {
        if (wasmos_sched_ticks() - deadline >= 0) {
            wasmos_sys_wasm_ipc_future_cancel(&op, WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS);
            (void)printf("vserial-echo %s: answer lost (queue held %d)\n", g_port, (int)filled);
            return WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS;
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
    g_loop.poll_timeout_ms = 0;
    if (status != 0) {
        return vs_fail("full write", status);
    }
    (void)printf(
        "vserial-echo %s: answer survived a full queue (queue held %d)\n", g_port, (int)filled);
    return 0;
}

int main(int argc, char** argv) {
    int32_t proc_endpoint = wasmos_startup_arg(0);
    int32_t handle = 0, host = 0;
    const char* mode = argc >= 3 ? argv[2] : "echo";
    if (argc < 2 || !argv[1][0]) {
        (void)printf("usage: vserial_echo <port-name> [echo | flood <bytes> | full]\n");
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    g_port = argv[1];
    if (proc_endpoint <= 0) {
        return WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;
    }
    g_reply_ep = wasmos_ipc_create_endpoint();
    if (g_reply_ep < 0) {
        return g_reply_ep;
    }
    wasmos_sys_event_loop_init(&g_loop, g_reply_ep, 1);
    g_loop.poll_timeout_ms = VS_POLL_MS;
    int32_t rc = wasmos_sys_event_set_default(&g_loop, vs_on_unclaimed, 0);
    if (rc == 0) {
        rc = wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint);
    }
    if (rc != 0) {
        return vs_fail("event loop", rc);
    }
    static wasmos_sys_svc_await_t await_driver;
    uintptr_t endpoint = 0;
    rc = vs_await(
        wasmos_sys_svc_await_start(&g_watches, &await_driver, "virtio-serial", VS_NAME_TIMEOUT_MS),
        &endpoint);
    if (rc != 0) {
        return vs_fail("await virtio-serial", rc);
    }
    g_driver_ep = (int32_t)endpoint;
    g_loop.poll_timeout_ms = 0;

    /* The client owns the buffer and lends it once for every request
     * (docs/architecture/12-dma-transfers.md); the process's end releases it. */
    g_buf = wasmos_xfer_buffer_acquire(VS_BUF_SIZE);
    if (g_buf <= 0) {
        return vs_fail("acquire", g_buf);
    }
    rc = wasmos_xfer_buffer_borrow(
        g_driver_ep, g_buf, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (rc <= 0) {
        return vs_fail("borrow", rc);
    }

    rc = vs_open(VS_UNKNOWN_NAME, &handle, &host);
    if (rc == WASMOS_ERR_VSERIAL_NO_MULTIPORT) {
        vs_say("no multiport");
        return 0;
    }
    if (rc != WASMOS_ERR_VSERIAL_NO_SUCH_PORT) {
        return vs_fail("open of an unknown port", rc == 0 ? WASMOS_ERR_LIBSYS_BAD_ARGS : rc);
    }
    vs_say("unknown port refused");

    rc = vs_open(g_port, &handle, &host);
    if (rc != 0) {
        return vs_fail("open", rc);
    }
    (void)printf("vserial-echo %s: open ok host=%d\n", g_port, (int)host);

    if (strcmp(mode, "flood") == 0 && argc >= 4) {
        return vs_flood(handle, (uint32_t)strtol(argv[3], 0, 10));
    }
    if (strcmp(mode, "full") == 0) {
        return vs_full(handle);
    }
    return vs_echo(handle, host);
}

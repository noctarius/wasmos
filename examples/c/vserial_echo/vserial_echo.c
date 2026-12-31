/* vserial_echo - echoes a virtio console named port back to the host.
 *
 * Usage: vserial_echo <port-name>
 *
 * A client of the virtio console driver's named-port protocol
 * (VIRTIO_SERIAL_IPC_*, wasmos_driver_abi.h, docs/architecture/21). It awaits
 * the service "virtio-serial", owns one transfer buffer lent to the driver with
 * READ and WRITE, and sends every request as an IPC future on its event loop:
 * the request descriptor at offset 0 of the buffer, the bytes it moves at
 * VS_DATA_OFFSET. Nothing waits on a reply outside the loop.
 *
 * What it does, each step reported on its output (the kernel log when it runs
 * as a unit), which tests/test_virtio_serial_ports.py reads:
 *   1. opens a name no port carries and expects NO_SUCH_PORT
 *      ("vserial-echo: unknown port refused"); a device without MULTIPORT
 *      answers NO_MULTIPORT instead ("vserial-echo: no multiport"), and the
 *      program ends there with status 0;
 *   2. opens <port-name> ("vserial-echo: open ok host=<0|1>");
 *   3. with the host side closed, sends one byte and expects NOT_CONNECTED
 *      ("vserial-echo: write refused, host not connected");
 *   4. forever: READs what the host sent and WRITEs it back
 *      ("vserial-echo: echoed <n> bytes" per READ).
 * Any other answer ends it with the code ("vserial-echo: <step> failed <code>")
 * as its exit status. */
#include <stdint.h>
#include <stdio.h>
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
#define VS_DATA_OFFSET 64u
#define VS_CHUNK 1024u
#define VS_UNKNOWN_NAME "wasmos.test.no-such-port"

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static int32_t g_reply_ep = -1;
static int32_t g_driver_ep = -1;
static int32_t g_buf = -1;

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

/* Sends one request whose descriptor names `handle` and `len` bytes at `offset`
 * of the buffer, and awaits its reply. Returns 0 with the reply's arg0 and arg1
 * in *a0 / *a1 (optional), or the code the request was refused with. */
static int32_t vs_request(int32_t type, uint32_t handle, uint32_t offset, uint32_t len, int32_t* a0,
                          int32_t* a1) {
    static wasmos_sys_wasm_ipc_future_t op;
    virtio_serial_request_t req = {VIRTIO_SERIAL_REQUEST_VERSION, handle, 0u, offset, len};
    int32_t rc = wasmos_xfer_buffer_write(g_buf, &req, (int32_t)sizeof(req), 0);
    if (rc < 0) {
        return rc;
    }
    wasmos_sys_wasm_ipc_future_init(&op, vs_reply_status, 0);
    rc = vs_await(
        wasmos_sys_wasm_ipc_future_send(
            &g_loop, &op, g_driver_ep, g_reply_ep, type, g_buf, 0, (int32_t)sizeof(req), 0, 0),
        0);
    if (rc == 0) {
        const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&op);
        if (a0) {
            *a0 = (int32_t)reply->arg0;
        }
        if (a1) {
            *a1 = (int32_t)reply->arg1;
        }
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
    (void)printf("vserial-echo: %s failed %d\n", step, (int)code);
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

int main(int argc, char** argv) {
    int32_t proc_endpoint = wasmos_startup_arg(0);
    int32_t handle = 0, host = 0;
    if (argc < 2 || !argv[1][0]) {
        (void)printf("usage: vserial_echo <port-name>\n");
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    if (proc_endpoint <= 0) {
        return WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;
    }
    g_reply_ep = wasmos_ipc_create_endpoint();
    if (g_reply_ep < 0) {
        return g_reply_ep;
    }
    wasmos_sys_event_loop_init(&g_loop, g_reply_ep, 1);
    g_loop.poll_timeout_ms = VS_POLL_MS;
    int32_t rc = wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint);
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
        (void)printf("vserial-echo: no multiport\n");
        return 0;
    }
    if (rc != WASMOS_ERR_VSERIAL_NO_SUCH_PORT) {
        return vs_fail("open of an unknown port", rc == 0 ? WASMOS_ERR_LIBSYS_BAD_ARGS : rc);
    }
    (void)printf("vserial-echo: unknown port refused\n");

    rc = vs_open(argv[1], &handle, &host);
    if (rc != 0) {
        return vs_fail("open", rc);
    }
    (void)printf("vserial-echo: open ok host=%d\n", (int)host);

    if (!host) {
        rc = wasmos_xfer_buffer_write(g_buf, "?", 1, (int32_t)VS_DATA_OFFSET);
        if (rc == 0) {
            rc =
                vs_request(VIRTIO_SERIAL_IPC_WRITE_REQ, (uint32_t)handle, VS_DATA_OFFSET, 1u, 0, 0);
        }
        if (rc != WASMOS_ERR_VSERIAL_NOT_CONNECTED) {
            return vs_fail("write with the host closed", rc == 0 ? WASMOS_ERR_LIBSYS_BAD_ARGS : rc);
        }
        (void)printf("vserial-echo: write refused, host not connected\n");
    }

    for (;;) {
        int32_t n = 0;
        rc = vs_request(
            VIRTIO_SERIAL_IPC_READ_REQ, (uint32_t)handle, VS_DATA_OFFSET, VS_CHUNK, &n, 0);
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
        (void)printf("vserial-echo: echoed %d bytes\n", (int)n);
    }
}

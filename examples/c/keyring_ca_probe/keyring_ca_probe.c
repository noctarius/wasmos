/* keyring_ca_probe - asks the keyring for its TLS CA roots
 * (KEYRING_IPC_CA_ROOTS_REQ; wasmos_keyring_ca_store_t in wasmos_driver_abi.h)
 * as any process may: it holds ipc.basic only.
 *
 * `keyring_ca_probe` looks the keyring up, lends it a 16-byte buffer -- too
 * small for any store -- then one of the size it answered, and prints, each
 * on a line of its own and prefixed "keyring_ca_probe: ":
 *   identity <0|1>                         whether the keyring's endpoint
 *                                          holds keyring.register
 *   refused <code> <name>                  the request's answer, when it fails
 *   small <written> <size>                 the answer for the small buffer
 *   store <version> <generation> <count> <size>
 *   root <index> <length> <fnv1a>          per root, its DER's length and
 *                                          32-bit FNV-1a, hex
 *   done
 * tests/test_keyring_ca_roots.py computes the roots of the bundle it installs
 * and compares.
 *
 * `keyring_ca_probe impostor <seconds>` registers the service name "keyring"
 * -- as any process may while the keyring is not running -- prints
 * "impostor registered" (or "impostor refused <code> <name>"), prints
 * "impostor asked <type>" for every CA roots request it receives, and ends
 * on the first KEYRING_IPC_LIST_REQ (`keyring_ca_probe list 0` sends one),
 * answering it keyring.NOT_RUNNING, or after <seconds>. A TLS client must
 * not ask it, since it lacks keyring.register.
 *
 * `keyring_ca_probe victim <seconds>` lends the keyring READ and WRITE on a 4096-byte
 * buffer of its own filled with 0xAA, without asking anything, prints
 * "victim <buffer id>", waits <seconds>, then prints "victim intact" when the
 * buffer still holds only 0xAA and "victim written" otherwise.
 * `keyring_ca_probe list|ca-roots|remove-key <buffer id>` sends
 * KEYRING_IPC_LIST_REQ, KEYRING_IPC_CA_ROOTS_REQ or KEYRING_IPC_REMOVE_KEY_REQ
 * naming that buffer, one this process does not own, and prints
 * "<request> <arg1> <arg2>" for an answer or "<request> <code> <name>" for a
 * refusal. The keyring must reach only a buffer the sender lent it.
 *
 * It is a one-shot program: every exchange is an IPC future on one event loop,
 * which main polls until the future settles. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

static wasmos_sys_event_loop_t g_loop;

static void print_code(const char* what, int32_t code) {
    const char* name = wasmos_error_code_name((wasmos_error_code_t)code);
    printf("keyring_ca_probe: %s %d %s\n", what, (int)code, name ? name : "?");
}

/* Sends one request on `op` and polls the loop until it settles: the reply, or
 * NULL with the rejection in *status. */
static const wasmos_ipc_message_t* exchange(wasmos_sys_wasm_ipc_future_t* op, int32_t dest,
                                            int32_t reply_ep, int32_t type, const int32_t args[4],
                                            int32_t* status) {
    uintptr_t value = 0;
    wasmos_sys_wasm_ipc_future_init(op, 0, 0);
    wasmos_future_t* f = wasmos_sys_wasm_ipc_future_send(
        &g_loop, op, dest, reply_ep, type, args[0], args[1], args[2], args[3], NULL);
    if (!f) {
        *status = WASMOS_ERR_LIBSYS_BAD_ARGS;
        return NULL;
    }
    while (!wasmos_future_poll(f, status, &value)) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
    }
    return *status == 0 ? wasmos_sys_wasm_ipc_future_reply(op) : NULL;
}

static uint32_t fnv1a(const uint8_t* p, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; ++i) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

/* One KEYRING_IPC_CA_ROOTS_REQ into a fresh buffer of `capacity` bytes lent
 * WRITE: 0 with the buffer (its borrow revoked) and the answer's written and
 * size, or the code it was refused with (no buffer held then). */
static int32_t ask(wasmos_sys_wasm_ipc_future_t* op, int32_t keyring, int32_t reply_ep,
                   int32_t capacity, int32_t* buffer, int32_t* written, int32_t* size) {
    *buffer = wasmos_xfer_buffer_acquire(capacity);
    if (*buffer < 0) {
        return *buffer;
    }
    int32_t grant = wasmos_xfer_buffer_borrow(keyring, *buffer, WASMOS_BUFFER_GRANT_WRITE);
    if (grant < 0) {
        (void)wasmos_xfer_buffer_release(*buffer);
        return grant;
    }
    const int32_t args[4] = {*buffer, 0, capacity, 0};
    int32_t status = 0;
    const wasmos_ipc_message_t* r =
        exchange(op, keyring, reply_ep, KEYRING_IPC_CA_ROOTS_REQ, args, &status);
    if (r && r->type != KEYRING_IPC_RESP) {
        status =
            r->type == KEYRING_IPC_ERROR && r->arg0 < 0 ? r->arg0 : WASMOS_ERR_KEYRING_NO_REPLY;
    }
    if (status != 0) {
        (void)wasmos_xfer_buffer_release(*buffer);
        return status;
    }
    (void)wasmos_xfer_buffer_unborrow(grant);
    *written = r->arg1;
    *size = r->arg2;
    return 0;
}

/* Prints the store the keyring wrote into `buffer`. */
static int print_store(int32_t buffer, uint32_t written) {
    int32_t at = wasmos_xfer_buffer_map(buffer);
    if (at < 0) {
        print_code("map", at);
        return 1;
    }
    const uint8_t* store = (const uint8_t*)(uintptr_t)at;
    wasmos_keyring_ca_store_t header;
    memcpy(&header, store, sizeof(header));
    printf("keyring_ca_probe: store %u %u %u %u\n",
           (unsigned)header.version,
           (unsigned)header.generation,
           (unsigned)header.count,
           (unsigned)header.size);
    if (header.size != written || header.count > (header.size - (uint32_t)sizeof(header)) /
                                                     sizeof(wasmos_keyring_ca_root_t)) {
        puts("keyring_ca_probe: store malformed");
        return 1;
    }
    for (uint32_t i = 0; i < header.count; ++i) {
        wasmos_keyring_ca_root_t root;
        memcpy(&root, store + sizeof(header) + i * sizeof(root), sizeof(root));
        if (root.offset > header.size || root.length > header.size - root.offset) {
            printf("keyring_ca_probe: root %u outside the store\n", (unsigned)i);
            return 1;
        }
        printf("keyring_ca_probe: root %u %u %08x\n",
               (unsigned)i,
               (unsigned)root.length,
               (unsigned)fnv1a(store + root.offset, root.length));
    }
    (void)wasmos_xfer_buffer_unmap(buffer);
    return 0;
}

static int read_roots(int32_t reply_ep) {
    static wasmos_sys_wasm_ipc_future_t op;
    int32_t name[4];
    int32_t status = 0;
    wasmos_ipc_pack_name16("keyring", name);
    const wasmos_ipc_message_t* r =
        exchange(&op, wasmos_startup_proc_endpoint(), reply_ep, SVC_IPC_LOOKUP_REQ, name, &status);
    if (!r || r->type != SVC_IPC_LOOKUP_RESP || r->arg0 < 0) {
        puts("keyring_ca_probe: no keyring");
        return 1;
    }
    const int32_t keyring = r->arg0;
    printf("keyring_ca_probe: identity %d\n",
           (int)wasmos_ipc_endpoint_has_cap(keyring, WASMOS_CAP_KEYRING_REGISTER));

    int32_t buffer = -1;
    int32_t written = 0;
    int32_t size = 0;
    int32_t rc = ask(&op, keyring, reply_ep, 16, &buffer, &written, &size);
    if (rc != 0) {
        print_code("refused", rc);
        puts("keyring_ca_probe: done");
        return 0;
    }
    (void)wasmos_xfer_buffer_release(buffer);
    printf("keyring_ca_probe: small %d %d\n", (int)written, (int)size);
    if (size <= 16) {
        return 1;
    }
    rc = ask(&op, keyring, reply_ep, size, &buffer, &written, &size);
    if (rc != 0) {
        print_code("refused", rc);
        return 1;
    }
    int failed = written != size || print_store(buffer, (uint32_t)written);
    (void)wasmos_xfer_buffer_release(buffer);
    if (!failed) {
        puts("keyring_ca_probe: done");
    }
    return failed;
}

/* The impostor's event loop: every CA roots request it receives is printed,
 * a LIST request ends it, and each park that times out counts one second
 * down. */
static int32_t g_seconds_left;
static int32_t g_impostor_ep;

static void impostor_on_request(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    printf("keyring_ca_probe: impostor asked %d\n", (int)msg->type);
}

static void impostor_on_end(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)wasmos_ipc_send(msg->source,
                          g_impostor_ep,
                          KEYRING_IPC_ERROR,
                          msg->request_id,
                          WASMOS_ERR_KEYRING_NOT_RUNNING,
                          0,
                          0,
                          0);
    g_seconds_left = 0;
}

static void impostor_tick(void* user) {
    (void)user;
    --g_seconds_left;
}

static int impostor(int32_t reply_ep, int32_t seconds) {
    static wasmos_sys_wasm_ipc_future_t op;
    svc_register_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)reply_ep;
    memcpy(desc.name, "keyring", sizeof("keyring"));
    int32_t staged = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (staged < 0) {
        puts("keyring_ca_probe: setup failed");
        return 1;
    }
    const int32_t args[4] = {0, (int32_t)sizeof(desc), staged, 0};
    int32_t status = 0;
    const wasmos_ipc_message_t* r = exchange(
        &op, wasmos_startup_proc_endpoint(), reply_ep, SVC_IPC_REGISTER_DESC_REQ, args, &status);
    (void)wasmos_xfer_buffer_release(staged);
    if (!r || r->type != SVC_IPC_REGISTER_RESP) {
        print_code("impostor refused", r ? r->arg0 : status);
        return 1;
    }
    puts("keyring_ca_probe: impostor registered");
    g_impostor_ep = reply_ep;
    if (wasmos_sys_event_register(&g_loop, KEYRING_IPC_CA_ROOTS_REQ, impostor_on_request, NULL) !=
            0 ||
        wasmos_sys_event_register(&g_loop, KEYRING_IPC_LIST_REQ, impostor_on_end, NULL) != 0) {
        puts("keyring_ca_probe: setup failed");
        return 1;
    }
    g_seconds_left = seconds;
    g_loop.poll_timeout_ms = 1000;
    g_loop.on_timeout = impostor_tick;
    while (g_seconds_left > 0) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
    }
    puts("keyring_ca_probe: impostor done");
    return 0;
}

/* Looks the keyring up: its endpoint, or a negative code. */
static int32_t lookup_keyring(int32_t reply_ep) {
    static wasmos_sys_wasm_ipc_future_t op;
    int32_t name[4];
    int32_t status = 0;
    wasmos_ipc_pack_name16("keyring", name);
    const wasmos_ipc_message_t* r =
        exchange(&op, wasmos_startup_proc_endpoint(), reply_ep, SVC_IPC_LOOKUP_REQ, name, &status);
    if (!r || r->type != SVC_IPC_LOOKUP_RESP || r->arg0 < 0) {
        return WASMOS_ERR_KEYRING_NOT_RUNNING;
    }
    return r->arg0;
}

#define VICTIM_BYTES 4096

static int victim(int32_t reply_ep, int32_t seconds) {
    static uint8_t bytes[VICTIM_BYTES];
    const int32_t keyring = lookup_keyring(reply_ep);
    const int32_t buffer = wasmos_xfer_buffer_acquire(VICTIM_BYTES);
    memset(bytes, 0xAA, sizeof(bytes));
    if (keyring < 0 || buffer < 0 ||
        wasmos_xfer_buffer_write(buffer, bytes, VICTIM_BYTES, 0) != 0 ||
        wasmos_xfer_buffer_borrow(
            keyring, buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0) {
        puts("keyring_ca_probe: setup failed");
        return 1;
    }
    printf("keyring_ca_probe: victim %d\n", (int)buffer);
    (void)wasmos_sched_sleep_ms(seconds * 1000);
    memset(bytes, 0, sizeof(bytes));
    int intact = wasmos_xfer_buffer_read(buffer, bytes, VICTIM_BYTES, 0) == 0;
    for (uint32_t i = 0; intact && i < VICTIM_BYTES; ++i) {
        intact = bytes[i] == 0xAA;
    }
    printf("keyring_ca_probe: victim %s\n", intact ? "intact" : "written");
    (void)wasmos_xfer_buffer_release(buffer);
    return 0;
}

/* Sends the keyring a request of `type` naming `buffer` (offset 0, `size`
 * bytes) and prints "<label> <arg1> <arg2>" for an answer, or
 * "<label> <code> <name>" for a refusal. */
static int ask_into(int32_t reply_ep, int32_t type, const char* label, int32_t buffer,
                    int32_t size) {
    static wasmos_sys_wasm_ipc_future_t op;
    const int32_t keyring = lookup_keyring(reply_ep);
    if (keyring < 0) {
        puts("keyring_ca_probe: no keyring");
        return 1;
    }
    const int32_t args[4] = {buffer, 0, size, 0};
    int32_t status = 0;
    const wasmos_ipc_message_t* r = exchange(&op, keyring, reply_ep, type, args, &status);
    if (r && r->type == KEYRING_IPC_RESP) {
        printf("keyring_ca_probe: %s %d %d\n", label, (int)r->arg1, (int)r->arg2);
        return 0;
    }
    print_code(label, r ? (r->arg0 < 0 ? r->arg0 : WASMOS_ERR_KEYRING_NO_REPLY) : status);
    return 0;
}

int main(int argc, char** argv) {
    int32_t reply_ep = wasmos_ipc_create_endpoint();
    if (reply_ep < 0) {
        puts("keyring_ca_probe: setup failed");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, reply_ep, 1);
    if (argc >= 3 && strcmp(argv[1], "impostor") == 0) {
        return impostor(reply_ep, (int32_t)atoi(argv[2]));
    }
    if (argc >= 3 && strcmp(argv[1], "victim") == 0) {
        return victim(reply_ep, (int32_t)atoi(argv[2]));
    }
    if (argc >= 3 && strcmp(argv[1], "list") == 0) {
        return ask_into(
            reply_ep, KEYRING_IPC_LIST_REQ, "list", (int32_t)atoi(argv[2]), VICTIM_BYTES);
    }
    if (argc >= 3 && strcmp(argv[1], "ca-roots") == 0) {
        return ask_into(
            reply_ep, KEYRING_IPC_CA_ROOTS_REQ, "ca-roots", (int32_t)atoi(argv[2]), VICTIM_BYTES);
    }
    if (argc >= 3 && strcmp(argv[1], "remove-key") == 0) {
        return ask_into(
            reply_ep, KEYRING_IPC_REMOVE_KEY_REQ, "remove-key", (int32_t)atoi(argv[2]), 8);
    }
    return read_roots(reply_ep);
}

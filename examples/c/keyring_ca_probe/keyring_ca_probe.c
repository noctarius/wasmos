/* keyring_ca_probe - reads the TLS CA roots the keyring publishes
 * (KEYRING_IPC_CA_ROOTS_REQ; wasmos_keyring_ca_store_t in wasmos_driver_abi.h)
 * as any process may: it holds ipc.basic only.
 *
 * It looks the keyring up, asks for the store, maps the READ borrow it is
 * lent and prints, each on a line of its own and prefixed
 * "keyring_ca_probe: ":
 *   refused <code> <name>                  the request's answer, when it fails
 *   writable <code> <name>                 asking for a writable window over the
 *                                          borrow (refused: the grant is READ)
 *   store <version> <generation> <count> <size>
 *   root <index> <length> <fnv1a>          per root, its DER's length and
 *                                          32-bit FNV-1a, hex
 *   again <code> <name>                    a second request: the process holds
 *                                          its borrow already
 *   done
 * tests/test_keyring_ca_roots.py computes the roots of the bundle it installs
 * and compares. Every exchange is a future on one event loop. */
#include <stdint.h>
#include <stdio.h>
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

/* The answer to a KEYRING_IPC_CA_ROOTS_REQ: 0 with the borrow and the size,
 * or the code it was refused with. */
static int32_t ask(wasmos_sys_wasm_ipc_future_t* op, int32_t keyring, int32_t reply_ep,
                   int32_t* borrow, int32_t* size) {
    static const int32_t none[4] = {0, 0, 0, 0};
    int32_t status = 0;
    const wasmos_ipc_message_t* r =
        exchange(op, keyring, reply_ep, KEYRING_IPC_CA_ROOTS_REQ, none, &status);
    if (!r) {
        return status;
    }
    if (r->type != KEYRING_IPC_RESP) {
        return r->type == KEYRING_IPC_ERROR && r->arg0 < 0 ? r->arg0 : WASMOS_ERR_KEYRING_NO_REPLY;
    }
    *borrow = r->arg1;
    *size = r->arg2;
    return 0;
}

int main(void) {
    static wasmos_sys_wasm_ipc_future_t op;
    int32_t reply_ep = wasmos_ipc_create_endpoint();
    if (reply_ep < 0) {
        puts("keyring_ca_probe: setup failed");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, reply_ep, 1);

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

    int32_t borrow = 0;
    int32_t size = 0;
    int32_t rc = ask(&op, keyring, reply_ep, &borrow, &size);
    if (rc != 0) {
        print_code("refused", rc);
        puts("keyring_ca_probe: done");
        return 0;
    }
    print_code("writable",
               wasmos_xfer_buffer_map_borrow(borrow,
                                             WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE));
    int32_t at = wasmos_xfer_buffer_map_borrow(borrow, WASMOS_BUFFER_GRANT_READ);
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
    if (header.size > (uint32_t)size || header.count > (header.size - (uint32_t)sizeof(header)) /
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
    int32_t again_borrow = 0;
    int32_t again_size = 0;
    print_code("again", ask(&op, keyring, reply_ep, &again_borrow, &again_size));
    puts("keyring_ca_probe: done");
    return 0;
}

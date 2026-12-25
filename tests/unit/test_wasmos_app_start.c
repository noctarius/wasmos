/* Host unit test for the status wasmos_app_start() returns
 * (src/kernel/wasmos_app.c): the process manager makes it the exit status of
 * a process that ends PROC_EXIT_REASON_START_FAILED, so every failure is a
 * packed code its spawner can name (abi/errors.yaml, app_start), never a bare
 * -1; and for wasmos_app_call_entry's result (app_entry).
 *
 * wasmos_app.c is compiled in for real with the subsystem registry under it;
 * the runtime start hooks are stubbed (stubs_app_runtime.c), and
 * stubs_app_wasm_start_rc is what the WASM runtime's start returns. Each case
 * returns 0 to pass or __LINE__ to fail (test_shuffle.h).
 *
 * Regression: #838 -- a NATIVE package built for the ring-0 loader
 * (native_abi 0) was admitted and run in ring 0 at any trust, so an unsigned
 * package spawned by path ran its code in kernel mode. Ring 0 needs the system
 * key's signature, at admission (wasmos_app_admit) and at start. */

#include "wasmos_app.h"
#include "wasmos_syscall_ids.h"
#include "wasmos_status.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "test_shuffle.h"

extern int stubs_app_wasm_start_rc;
extern int stubs_app_native_start_rc;
extern int32_t stubs_app_native_entry_status;

#define NATIVE_DRIVER (WASMOS_APP_FLAG_DRIVER | WASMOS_APP_FLAG_NATIVE)

static uint8_t g_blob[512];

static uint32_t put(uint32_t off, const void* bytes, uint32_t len) {
    memcpy(&g_blob[off], bytes, len);
    return off + len;
}

/* An unsigned package "t" with entry "m" for subsystem `tag` (at most
 * WASMOS_APP_SUBSYSTEM_TAG_LEN bytes), the payload "\0asm", and one capability request named `cap`
 * when it is not NULL. Returns the blob length. */
/* The header's native_abi in the next build(). */
static uint32_t g_native_abi;

static uint32_t build(uint32_t flags, const char* tag, const char* cap) {
    wasmos_app_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "WASMOSAP", 8);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = flags;
    hdr.name_len = 1;
    hdr.entry_len = 1;
    hdr.wasm_size = 4;
    hdr.cap_count = cap ? 1u : 0u;
    hdr.native_abi = g_native_abi;
    memcpy(hdr.subsystem_tag, tag, strlen(tag));

    uint32_t off = put(0, &hdr, sizeof(hdr));
    off = put(off, "t", 1);
    off = put(off, "m", 1);
    if (cap) {
        wasmos_cap_request_t req = {(uint32_t)strlen(cap), 0u};
        off = put(off, &req, sizeof(req));
        off = put(off, cap, (uint32_t)strlen(cap));
    }
    return put(off, "\0asm", 4);
}

static int start(const wasmos_app_desc_t* desc, uint32_t trust, wasmos_app_instance_t* app) {
    memset(app, 0, sizeof(*app));
    return wasmos_app_start(app, desc, 7u, 0u, trust, 0, 0u, 0, 0u);
}

/* The runtime's own reason reaches the spawner unchanged. */
static int test_a_runtime_start_failure_reaches_the_spawner(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_FLAG_APP, "WASM", 0), &desc) != 0) {
        return __LINE__;
    }
    stubs_app_wasm_start_rc = WASMOS_ERR_APP_START_ADDRESS_SPACE;
    int rc = start(&desc, WASMOS_APP_TRUST_UNSIGNED, &app);
    stubs_app_wasm_start_rc = WASMOS_ERR_APP_START_COMPILE;
    if (rc != WASMOS_ERR_APP_START_ADDRESS_SPACE || app.active) {
        return __LINE__;
    }
    return 0;
}

/* A start the runtime accepts leaves the instance active. */
static int test_a_started_package_is_active(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_FLAG_APP, "WASM", 0), &desc) != 0) {
        return __LINE__;
    }
    stubs_app_wasm_start_rc = 0;
    int rc = start(&desc, WASMOS_APP_TRUST_UNSIGNED, &app);
    stubs_app_wasm_start_rc = WASMOS_ERR_APP_START_COMPILE;
    if (rc != 0 || !app.active) {
        return __LINE__;
    }
    wasmos_app_stop(&app);
    return 0;
}

/* Start repeats admission's refusal of a package no trusted key verifies. */
static int test_an_untrusted_package_is_refused_by_name(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_FLAG_APP, "WASM", 0), &desc) != 0) {
        return __LINE__;
    }
    return start(&desc, WASMOS_APP_TRUST_INVALID, &app) == WASMOS_ERR_PROC_SPAWN_UNTRUSTED
               ? 0
               : __LINE__;
}

/* A subsystem tag no in-kernel subsystem answers to is NO_SUBSYSTEM. */
static int test_a_package_no_subsystem_starts_is_named(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_FLAG_APP, "ZZZZ", 0), &desc) != 0) {
        return __LINE__;
    }
    return start(&desc, WASMOS_APP_TRUST_UNSIGNED, &app) == WASMOS_ERR_APP_START_NO_SUBSYSTEM
               ? 0
               : __LINE__;
}

/* With no grant policy installed, a declared capability cannot be granted. */
static int test_a_capability_that_cannot_be_granted_is_named(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(WASMOS_APP_FLAG_APP, "WASM", "ipc.basic"), &desc) != 0 ||
        desc.cap_count != 1u) {
        return __LINE__;
    }
    wasmos_app_set_policy_hooks(0);
    return start(&desc, WASMOS_APP_TRUST_UNSIGNED, &app) == WASMOS_ERR_APP_START_CAP_GRANT
               ? 0
               : __LINE__;
}

/* A ring-0 native image that cannot be run fails the start with the loader's
 * code. */
static int test_a_native_image_that_cannot_run_is_named(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(NATIVE_DRIVER, "NATIVE", 0), &desc) != 0) {
        return __LINE__;
    }
    stubs_app_native_start_rc = WASMOS_ERR_APP_START_NATIVE_LOAD;
    return start(&desc, WASMOS_APP_TRUST_SYSTEM, &app) == WASMOS_ERR_APP_START_NATIVE_LOAD
               ? 0
               : __LINE__;
}

/* A ring-0 native driver runs its whole entry inside the start: one whose initialize
 * returned a failure has started, and that failure is its entry's status
 * (the process's exit status), not a failed start. */
static int test_a_native_entry_status_is_the_entry_result(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(NATIVE_DRIVER, "NATIVE", 0), &desc) != 0) {
        return __LINE__;
    }
    stubs_app_native_start_rc = 0;
    stubs_app_native_entry_status = WASMOS_ERR_DRIVER_DEVICE_INIT;
    int rc = start(&desc, WASMOS_APP_TRUST_SYSTEM, &app);
    stubs_app_native_start_rc = WASMOS_ERR_APP_START_NATIVE_LOAD;
    if (rc != 0 || !app.active) {
        return __LINE__;
    }
    int32_t status = 0;
    rc = wasmos_app_call_entry(&app, &status);
    wasmos_app_stop(&app);
    return rc == 0 && status == WASMOS_ERR_DRIVER_DEVICE_INIT ? 0 : __LINE__;
}

/* A native image tagged with this kernel's system-call table is only loaded
 * by the start (native_driver_load_ring3); its entry call enters it in user
 * mode (native_driver_enter_ring3) instead of replaying a status the start
 * recorded, and a refused entry's code is what the entry call returns. The
 * host stub refuses with app_entry START_FUNCTION; that the real
 * native_driver_enter_ring3 maps each process_enter_user refusal to it is
 * test_process_lifecycle's s_a_refused_user_entry_returns_its_reason. */
static int test_a_ring3_native_image_is_entered_by_the_entry_call(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    g_native_abi = WASMOS_NATIVE_SYSCALL_ABI_TAG;
    uint32_t len = build(NATIVE_DRIVER, "NATIVE", 0);
    g_native_abi = 0u;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    stubs_app_native_start_rc = 0;
    stubs_app_native_entry_status = WASMOS_ERR_DRIVER_DEVICE_INIT;
    int rc = start(&desc, WASMOS_APP_TRUST_UNSIGNED, &app);
    stubs_app_native_start_rc = WASMOS_ERR_APP_START_NATIVE_LOAD;
    if (rc != 0 || !app.active) {
        return __LINE__;
    }
    int32_t status = 7;
    rc = wasmos_app_call_entry(&app, &status);
    wasmos_app_stop(&app);
    return rc == WASMOS_ERR_APP_ENTRY_START_FUNCTION && status == 0 ? 0 : __LINE__;
}

/* A native image built against a system-call table this kernel does not have
 * is refused before anything is loaded. */
static int test_a_native_image_of_another_syscall_table_is_refused(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    g_native_abi = WASMOS_NATIVE_SYSCALL_ABI_TAG ^ 0x10u;
    uint32_t len = build(NATIVE_DRIVER, "NATIVE", 0);
    g_native_abi = 0u;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    stubs_app_native_start_rc = 0;
    int rc = start(&desc, WASMOS_APP_TRUST_UNSIGNED, &app);
    stubs_app_native_start_rc = WASMOS_ERR_APP_START_NATIVE_LOAD;
    return rc == WASMOS_ERR_DRIVER_ABI_MISMATCH && !app.active ? 0 : __LINE__;
}

/* The id of the build's system key, from seed 00 01 ... 1f
 * (stubs_signing_pubkey.c). */
static const uint8_t k_system_key_id[WASMOS_APP_SIG_KEY_ID_LEN] = {
    0x40, 0x2d, 0x8a, 0xb0, 0x0f, 0xef, 0xe6, 0xc9, 0x01, 0x52, 0x29, 0x75, 0xbd, 0xd2, 0xfd, 0xda};

/* Sign the package in g_blob with the system key as the packer does. Returns
 * the new length. */
static uint32_t sign_blob(uint32_t len) {
    uint8_t seed[32];
    uint8_t secret[64];
    uint8_t pub[32];
    for (uint32_t i = 0; i < 32; ++i) {
        seed[i] = (uint8_t)i;
    }
    crypto_ed25519_key_pair(secret, pub, seed);
    wasmos_app_header_t hdr;
    memcpy(&hdr, g_blob, sizeof(hdr));
    hdr.signature_size = WASMOS_APP_SIG_HEAD_LEN + WASMOS_APP_SIG_ED25519_LEN;
    memcpy(g_blob, &hdr, sizeof(hdr));
    uint16_t head[2] = {WASMOS_APP_SIG_ALG_ED25519, WASMOS_APP_SIG_ED25519_LEN};
    memcpy(&g_blob[len], head, sizeof(head));
    memcpy(&g_blob[len + 4u], k_system_key_id, WASMOS_APP_SIG_KEY_ID_LEN);
    crypto_ed25519_sign(&g_blob[len + WASMOS_APP_SIG_HEAD_LEN], secret, g_blob, len);
    return len + WASMOS_APP_SIG_HEAD_LEN + WASMOS_APP_SIG_ED25519_LEN;
}

/* Regression: #838 -- a ring-0 native package (native_abi 0) runs only when
 * the system key signed it: an unsigned, allowed or publisher-signed one is
 * refused by name before the loader, which would run it in kernel mode. */
static int test_a_ring0_native_image_needs_the_system_key(void) {
    static const uint32_t refused[] = {
        WASMOS_APP_TRUST_UNSIGNED, WASMOS_APP_TRUST_ALLOWED, WASMOS_APP_TRUST_PUBLISHER};
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    if (wasmos_app_parse(g_blob, build(NATIVE_DRIVER, "NATIVE", 0), &desc) != 0) {
        return __LINE__;
    }
    stubs_app_native_start_rc = 0;
    for (uint32_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        int rc = start(&desc, refused[i], &app);
        if (rc != WASMOS_ERR_PROC_SPAWN_RING0_NOT_SYSTEM || app.active) {
            stubs_app_native_start_rc = WASMOS_ERR_APP_START_NATIVE_LOAD;
            wasmos_app_stop(&app);
            return __LINE__;
        }
    }
    int rc = start(&desc, WASMOS_APP_TRUST_SYSTEM, &app);
    stubs_app_native_start_rc = WASMOS_ERR_APP_START_NATIVE_LOAD;
    int active = app.active;
    wasmos_app_stop(&app);
    return rc == 0 && active ? 0 : __LINE__;
}

/* Regression: #838 -- admission refuses an unsigned ring-0 native package by
 * name, and admits it once the system key signed it. */
static int test_admission_refuses_an_unsigned_ring0_native_image(void) {
    wasmos_app_desc_t desc;
    uint32_t trust = 0xFFu;
    uint32_t len = build(NATIVE_DRIVER, "NATIVE", 0);
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (wasmos_app_admit(&desc, &trust) != WASMOS_ERR_PROC_SPAWN_RING0_NOT_SYSTEM ||
        trust != WASMOS_APP_TRUST_UNSIGNED) {
        return __LINE__;
    }
    len = sign_blob(len);
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_admit(&desc, &trust) == 0 && trust == WASMOS_APP_TRUST_SYSTEM ? 0 : __LINE__;
}

/* A native package built for the ring-3 loader is admitted and started
 * unsigned: it runs in user mode behind the native system-call table. */
static int test_an_unsigned_ring3_native_image_is_admitted(void) {
    wasmos_app_desc_t desc;
    wasmos_app_instance_t app;
    uint32_t trust = 0xFFu;
    g_native_abi = WASMOS_NATIVE_SYSCALL_ABI_TAG;
    uint32_t len = build(NATIVE_DRIVER, "NATIVE", 0);
    g_native_abi = 0u;
    if (wasmos_app_parse(g_blob, len, &desc) != 0) {
        return __LINE__;
    }
    if (wasmos_app_admit(&desc, &trust) != 0 || trust != WASMOS_APP_TRUST_UNSIGNED) {
        return __LINE__;
    }
    stubs_app_native_start_rc = 0;
    int rc = start(&desc, trust, &app);
    stubs_app_native_start_rc = WASMOS_ERR_APP_START_NATIVE_LOAD;
    int active = app.active;
    wasmos_app_stop(&app);
    return rc == 0 && active ? 0 : __LINE__;
}

/* An entry call on an instance that is not running reaches no guest code and
 * names why (app_entry.NOT_STARTED), never a bare -1: the process manager makes
 * it the exit status. */
static int test_an_entry_call_on_a_stopped_instance_is_named(void) {
    wasmos_app_instance_t app;
    memset(&app, 0, sizeof(app));
    int32_t status = 7;
    if (wasmos_app_call_entry(&app, &status) != WASMOS_ERR_APP_ENTRY_NOT_STARTED || status != 0) {
        return __LINE__;
    }
    return wasmos_app_call_entry(NULL, NULL) == WASMOS_ERR_APP_ENTRY_NOT_STARTED ? 0 : __LINE__;
}

int main(void) {
    if (wasmos_app_init_subsystems() != 0) {
        printf("test_wasmos_app_start: subsystem registry did not initialize\n");
        return 1;
    }
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_runtime_start_failure_reaches_the_spawner),
        WASMOS_TEST_CASE(test_a_started_package_is_active),
        WASMOS_TEST_CASE(test_an_untrusted_package_is_refused_by_name),
        WASMOS_TEST_CASE(test_a_package_no_subsystem_starts_is_named),
        WASMOS_TEST_CASE(test_a_capability_that_cannot_be_granted_is_named),
        WASMOS_TEST_CASE(test_a_native_image_that_cannot_run_is_named),
        WASMOS_TEST_CASE(test_a_native_entry_status_is_the_entry_result),
        WASMOS_TEST_CASE(test_a_ring3_native_image_is_entered_by_the_entry_call),
        WASMOS_TEST_CASE(test_a_native_image_of_another_syscall_table_is_refused),
        WASMOS_TEST_CASE(test_an_entry_call_on_a_stopped_instance_is_named),
        WASMOS_TEST_CASE(test_a_ring0_native_image_needs_the_system_key),
        WASMOS_TEST_CASE(test_admission_refuses_an_unsigned_ring0_native_image),
        WASMOS_TEST_CASE(test_an_unsigned_ring3_native_image_is_admitted),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_wasmos_app_start: %d groups passed\n", groups);
    return 0;
}

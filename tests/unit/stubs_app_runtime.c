/* Runtime start hooks for host tests that link wasmos_app.c only to exercise
 * its parser. The tests never start a package, so every hook reports failure;
 * a test that does reach one sees a failed start rather than a crash. */

#include "native_driver.h"
#include "wasm_driver.h"

int native_driver_start(uint32_t context_id, const uint8_t* elf_data, uint32_t elf_size,
                        const char* name, const uint32_t* init_argv, uint32_t init_argc) {
    (void)context_id;
    (void)elf_data;
    (void)elf_size;
    (void)name;
    (void)init_argv;
    (void)init_argc;
    return -1;
}

int wasm_driver_start(wasm_driver_t* driver, const wasm_driver_manifest_t* manifest,
                      uint32_t owner_context_id) {
    (void)driver;
    (void)manifest;
    (void)owner_context_id;
    return -1;
}

static int stub_name_is(const uint8_t* bytes, uint32_t len, const char* lit) {
    uint32_t i = 0;
    while (lit[i] != '\0' && i < len && bytes[i] == (uint8_t)lit[i]) {
        ++i;
    }
    return i == len && lit[i] == '\0';
}

/* The host calls this stub runtime provides: wasmos.proc_exit and
 * wasmos.console_write, so a test can import one it has and one it lacks. */
int wasm_driver_import_known(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                             uint32_t name_len) {
    return stub_name_is(module, module_len, "wasmos") &&
           (stub_name_is(name, name_len, "proc_exit") ||
            stub_name_is(name, name_len, "console_write"));
}

void wasm_driver_stop(wasm_driver_t* driver) {
    (void)driver;
}

int wasm_driver_call_unlocked(wasm_driver_t* driver, const char* export_name, uint32_t argc,
                              uint32_t* argv, int32_t* out_result) {
    (void)driver;
    (void)export_name;
    (void)argc;
    (void)argv;
    (void)out_result;
    return -1;
}

/* The capability lookup wasmos_app_trust_register_as makes: the one context that
 * holds keyring.register is stubs_app_keyring_context, 0 (none) by default. */
#include "capability.h"

uint32_t stubs_app_keyring_context;

int capability_has(uint32_t context_id, capability_kind_t kind) {
    return kind == CAP_KEYRING_REGISTER && context_id != 0u &&
           context_id == stubs_app_keyring_context;
}

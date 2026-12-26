/* Runtime start hooks for host tests that link wasmos_app.c. A test that
 * starts a package (test_wasmos_app_start) sets what the runtimes' starts
 * return; each is a failed start, with a packed code, unless a test says
 * otherwise. */

#include "native_driver.h"
#include "wasm_driver.h"
#include "wasmos_status.h"

int stubs_app_wasm_start_rc = WASMOS_ERR_APP_START_COMPILE;

/* The native start: stubs_app_native_start_rc is its result, and when that is
 * 0 the entry "ran" and returned stubs_app_native_entry_status. */
int stubs_app_native_start_rc = WASMOS_ERR_APP_START_NATIVE_LOAD;
int32_t stubs_app_native_entry_status;

int native_driver_start(uint32_t context_id, const uint8_t* elf_data, uint32_t elf_size,
                        const char* name, const uint32_t* init_argv, uint32_t init_argc,
                        int32_t* out_entry_status) {
    (void)context_id;
    (void)elf_data;
    (void)elf_size;
    (void)name;
    (void)init_argv;
    (void)init_argc;
    if (stubs_app_native_start_rc == 0 && out_entry_status) {
        *out_entry_status = stubs_app_native_entry_status;
    }
    return stubs_app_native_start_rc;
}

int32_t native_driver_load_ring3(uint32_t context_id, const uint8_t* elf_data, uint32_t elf_size,
                                 const char* name, uint32_t stack_bytes,
                                 native_ring3_image_t* out) {
    (void)context_id;
    (void)elf_data;
    (void)elf_size;
    (void)name;
    (void)stack_bytes;
    if (stubs_app_native_start_rc == 0 && out) {
        out->entry_pc = 0x8800001000ull;
        out->stack_top = 0x8700011000ull;
    }
    return stubs_app_native_start_rc;
}

int32_t native_driver_enter_ring3(uint64_t entry_pc, uint64_t stack_top) {
    (void)entry_pc;
    (void)stack_top;
    return WASMOS_ERR_APP_ENTRY_START_FUNCTION;
}

int wasm_driver_start(wasm_driver_t* driver, const wasm_driver_manifest_t* manifest,
                      uint32_t owner_context_id) {
    (void)driver;
    (void)manifest;
    (void)owner_context_id;
    return stubs_app_wasm_start_rc;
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

/* The CPU features the runtime offers AOT binaries (wasm_driver_cpu_features):
 * the baseline unless a test says otherwise. */
uint32_t stubs_app_cpu_features = 0u;

uint32_t wasm_driver_cpu_features(void) {
    return stubs_app_cpu_features;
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

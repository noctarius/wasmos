/* wasm_driver.h - WASM module loader and driver/service instance runner,
 * backed by the WARP single-pass compiler (warp_driver.cpp).  The fields of
 * wasm_driver_t are opaque to callers outside warp_driver.cpp. */
#ifndef WASMOS_WASM_DRIVER_H
#define WASMOS_WASM_DRIVER_H

#include <stdint.h>
#include "ipc.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"

/* Parameters needed to instantiate and run a WASM module.  Every pointer is BORROWED:
 * wasm_driver_start copies this struct by value but not the memory it points at, so the
 * module bytes, the name, the export name and the argument array must outlive the driver
 * instance.  stack_size and heap_size are in BYTES. */
/* One library of a dylink.0 link set (docs/architecture/41-dynamic-libraries.md):
 * its soname, its module bytes, the AOT entry chosen for the library's own
 * trust (WASMOS_APP_AOT_*) and, for a native-backed library, the native
 * payload chosen the same way (WASMOS_APP_NATIVE_*). The pointers are borrowed
 * and must outlive the driver. */
typedef struct {
    const uint8_t* soname;
    uint32_t soname_len;
    const uint8_t* module_bytes;
    uint32_t module_size;
    const uint8_t* compiled_bytes;
    uint32_t compiled_size;
    uint32_t compiled_status;
    const uint8_t* native_bytes; /* NULL unless native_status is SELECTED */
    uint32_t native_size;
    uint32_t native_status;
} wasm_driver_library_t;

typedef struct {
    const char* name;
    const uint8_t* module_bytes;
    uint32_t module_size;
    const uint8_t* compiled_bytes; /* pre-compiled WARP native binary; NULL if JIT */
    uint32_t compiled_size;
    /* WASMOS_APP_AOT_* (wasmos_app.h): why compiled_bytes is or is not set. */
    uint32_t compiled_status;
    uint32_t stack_size;
    uint32_t heap_size;
    /* The libraries of the module's link set in load order, library_count of
     * them; NULL and 0 for a module that needs none. The array is borrowed for
     * wasm_driver_start only, the entries' bytes for the driver's life. */
    const wasm_driver_library_t* libraries;
    uint32_t library_count;
} wasm_driver_manifest_t;

/* Live WASM driver instance backed by vb::WasmModule (C++ object).
 * wasm_module is a heap-allocated vb::WasmModule * cast to void *. */
typedef struct {
    wasm_driver_manifest_t manifest;
    void* wasm_module; /* vb::WasmModule * */
    uint32_t owner_pid;
    uint32_t owner_context_id;
    uint32_t endpoint;     /* IPC endpoint for service requests */
    ksync_spinlock_t lock; /* guards WARP module re-entrancy */
    uint8_t active;
    /* 1 once the module's start function returned, or it has none; set only
     * then, so a call never runs an export of a module that is not started. */
    uint8_t started;
    /* 1 once the start function trapped or could not be run: every later call
     * is refused (WASMOS_ERR_APP_ENTRY_START_FUNCTION), never run without it. */
    uint8_t start_failed;
    uint64_t r3_user_root;   /* per-module user CR3 for ring-3 execution */
    uint64_t r3_stack_phys;  /* per-module ring-3 stack physical base */
    uint64_t r3_linmem_base; /* per-module user VA for WARP linMem register */
    /* The link set the module runs in (warp_driver.cpp, WarpLinkSet), NULL for
     * a module without dylink.0; one with an empty NEEDED list has a link set
     * of itself alone. */
    void* link_set;
} wasm_driver_t;

/* Kernel bring-up hook of the WASM driver subsystem; called once during kernel startup,
 * before any wasm_driver_start.  WARP keeps no kernel-global driver state, so it
 * prepares nothing. */
void wasm_driver_init(void);

/* Instantiate WARP for the WASM module described
 * by manifest, registering all host-call imports before returning. The manifest
 * is copied into *driver, but the pointers it holds (name, module_bytes) are
 * borrowed and must outlive the driver. Returns 0 on success or a negative packed code, which the
 * process manager makes the exit status of a START_FAILED process: WASMOS_INVAL for a NULL driver
 * or manifest, an empty module or a zero owner; WASMOS_NOMEM when the runtime's per-process state
 * cannot be allocated; WASMOS_ERR_APP_START_COMPILE when the module does not compile, load or link;
 * WASMOS_ERR_APP_START_ADDRESS_SPACE when its ring-3 address space cannot be built (WARP);
 * WASMOS_FULL when its IPC endpoint cannot be created. A module that carries dylink.0 starts as a
 * link set with manifest->library_count libraries, none included, and fails
 * with WASMOS_ERR_DL_* or one of the transport statuses above. */
int wasm_driver_start(wasm_driver_t* driver, const wasm_driver_manifest_t* manifest,
                      uint32_t owner_context_id);

/* Whether WARP provides the function import module.name: non-zero
 * when it links that host call, 0 when a module importing it would hold an unlinked
 * import. Answered from the same table the runtime links modules against (the
 * ring-3 symbol table), so
 * spawn admission refuses exactly what the runtime would leave unlinked. The names
 * are borrowed and length-counted. */
int wasm_driver_import_known(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                             uint32_t name_len);

/* The optional CPU features (WASMOS_APP_CPU_*) WARP generates code for on
 * this system: those every CPU implements (cpu_isa_features) that the build
 * permits (WASMOS_WARP_ARM64_LSE for WASMOS_APP_CPU_AARCH64_LSE). The JIT
 * compiles every module for them, and an AOT binary is used only when its
 * record requires none outside them (wasmos_app_aot_select). Constant once
 * first called. */
uint32_t wasm_driver_cpu_features(void);

/* Tear down a started driver: free the runtime and environment, drop it from the per-pid
 * registry, and reset the struct so it can be started again.  A NULL driver is ignored,
 * and stopping an inactive driver is harmless.  Does not free the module bytes the
 * manifest borrowed, and does not destroy the owner's mm_context. */
void wasm_driver_stop(wasm_driver_t* driver);

/* Call an arbitrary export by name with argc i32 arguments from argv,
 * serializing per-driver execution. Returns 0 when the call completed, else a
 * packed app_entry code (abi/errors.yaml). */
int wasm_driver_call(wasm_driver_t* driver, const char* export_name, uint32_t argc, uint32_t* argv);

/* Same as wasm_driver_call but bypasses the per-driver execution lock.
 * Callers must provide equivalent higher-level serialization if needed.
 * `out_result` (optional) receives the export's i32 result when the call
 * completed. Entry exports declare one; an export without a result reads 0 on
 * the ring-3 path, and is refused (TRAPPED) on the ring-0 path, whose call is
 * typed for one result. */
int wasm_driver_call_unlocked(wasm_driver_t* driver, const char* export_name, uint32_t argc,
                              uint32_t* argv, int32_t* out_result);

#endif

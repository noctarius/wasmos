/* wasm_driver.c - wasm3 WASM module loader and driver/service instance runner.
 * Instantiates a wasm3 environment and runtime per driver, registers all
 * hardware and IPC hostcall imports, and runs the module's entry export.  The
 * interpreter executes at CPL=0 and is the only runtime component that does; a
 * guest module has no privilege level of its own, being bytecode this loop walks
 * rather than native instructions.  See docs/architecture/11, *Which Workloads
 * Reach Ring 3*.
 *
 * driver->lock serializes wasm_driver_call_entry() and wasm_driver_call() for
 * one driver.  wasm_driver_call_unlocked() bypasses it by contract, and
 * wasm_driver_start()/_stop() do not take it at all. */
#include "wasm_driver.h"
#include "klog.h"
#include "process.h"
#include "serial.h"
#include "memory.h"
#include "paging.h"
#include "wasm3/link.h"
#include "wasm3/shim.h"
#include "thread.h"
#include "wasm3_trap.h"
#include "string.h"

/* Kernel bring-up hook (wasm_driver.h). The wasm3 driver keeps no
 * kernel-global state of its own, so there is nothing to prepare. */
void wasm_driver_init(void) {}

/* Per-pid runtime teardown hook (see process.h).  The wasm3 build has no
 * separate per-pid WARP state to release; wasm3's own per-pid tables are freed
 * via wasm3_heap_release().  No-op stub so process_reap() can call this
 * unconditionally.  The real implementation is in warp/link.cpp. */
void warp_release_pid(uint32_t pid) {
    (void)pid;
}

/* m3_Call under a trap checkpoint (wasm3_trap.h): a guest store into a
 * read-only window faults in the interpreter, and the fault handler resumes
 * here instead of panicking. The call then fails like any wasm3 trap, so every
 * caller's existing trap path tears the guest down. */
static M3Result wasm_driver_m3_call(IM3Function func, uint32_t argc, const void** args) {
    wasm3_trap_ckpt_t ckpt;
    M3Result res;
    wasm3_trap_push(&ckpt);
    if (warp_setjmp(ckpt.jbuf) == 0) {
        res = m3_Call(func, argc, args);
    } else {
        klog_printf("[wasm3] trap: guest store into a read-only window at %llx\n",
                    (unsigned long long)ckpt.fault_addr);
        res = "guest store into a read-only window";
    }
    wasm3_trap_pop(&ckpt);
    return res;
}

static void log_wasm3_error(const char* prefix, const char* error, IM3Runtime runtime) {
    klog_write(prefix);
    if (error && error[0]) {
        klog_write(error);
    } else {
        klog_write("unknown");
    }
    klog_write("\n");
    if (runtime) {
        M3ErrorInfo info;
        m3_GetErrorInfo(runtime, &info);
        if (info.message && info.message[0]) {
            klog_write("[wasm-driver] detail: ");
            klog_write(info.message);
            klog_write("\n");
        }
    }
}

static void wasm_driver_reset(wasm_driver_t* driver) {
    if (!driver) {
        return;
    }
    driver->module = 0;
    driver->runtime = 0;
    driver->env = 0;
    driver->owner_pid = 0;
    driver->owner_context_id = 0;
    driver->endpoint = IPC_ENDPOINT_NONE;
    driver->active = 0;
}

static uint32_t wasm_driver_enter_runtime(const wasm_driver_t* driver) {
    uint32_t pid = process_current_pid();
    if (driver && driver->owner_pid != 0) {
        pid = driver->owner_pid;
    }
    return wasm3_runtime_enter(pid);
}

static void wasm_driver_leave_runtime(uint32_t previous_pid) {
    wasm3_runtime_leave(previous_pid);
}

/* Builds a complete wasm3 instance in *driver: environment, runtime, parsed and
 * loaded module, linked host imports, and an IPC endpoint owned by
 * owner_context_id.  It does NOT run the entry export; wasm_driver_call_entry
 * does that.
 *
 * The manifest is copied by value, but its module_bytes and the string fields it
 * points at are BORROWED and must outlive the driver — the module bytes stay
 * referenced by the wasm3 runtime.
 *
 * The load switches CR3 to the owner's root and back, because linear memory
 * lives in the owner's user-VA window and m3_LoadModule writes through it.  The
 * caller can therefore be on any root.
 *
 * Returns 0 on success or a packed code (wasm_driver.h): WASMOS_INVAL for a
 * NULL driver or manifest, an empty module or a zero owner context;
 * WASMOS_NOMEM when the environment or runtime cannot be allocated;
 * WASMOS_ERR_APP_START_COMPILE for a parse, load or link failure; WASMOS_FULL
 * when the endpoint cannot be created. Every failure path frees what it had
 * already built, so *driver is left
 * inactive rather than half-constructed.  Does not take driver->lock: the driver
 * is not yet reachable from any caller. */
int wasm_driver_start(wasm_driver_t* driver, const wasm_driver_manifest_t* manifest,
                      uint32_t owner_context_id) {
    if (!driver || !manifest || !manifest->module_bytes || manifest->module_size == 0 ||
        owner_context_id == 0) {
        return WASMOS_INVAL;
    }

    wasm_driver_reset(driver);
    driver->manifest = *manifest;
    driver->owner_context_id = owner_context_id;
    ksync_mutex_init(&driver->lock);
    process_t* owner = process_find_by_context(owner_context_id);
    driver->owner_pid = owner ? owner->pid : process_current_pid();
    wasm3_heap_configure(
        driver->owner_pid, driver->manifest.heap_size, 2ULL * 1024ULL * 1024ULL * 1024ULL);

    uint32_t previous_pid = wasm_driver_enter_runtime(driver);

    driver->env = m3_NewEnvironment();
    if (!driver->env) {
        klog_write("[wasm-driver] env alloc failed\n");
        wasm_driver_leave_runtime(previous_pid);
        return WASMOS_NOMEM;
    }

    uint32_t stack_size = driver->manifest.stack_size ? driver->manifest.stack_size : (64u * 1024u);
    driver->runtime = m3_NewRuntime(driver->env, stack_size, NULL);
    if (!driver->runtime) {
        klog_write("[wasm-driver] runtime alloc failed\n");
        m3_FreeEnvironment(driver->env);
        driver->env = 0;
        wasm_driver_leave_runtime(previous_pid);
        return WASMOS_NOMEM;
    }

    M3Result res = m3_ParseModule(
        driver->env, &driver->module, driver->manifest.module_bytes, driver->manifest.module_size);
    if (res) {
        log_wasm3_error("[wasm-driver] parse failed: ", res, driver->runtime);
        m3_FreeRuntime(driver->runtime);
        m3_FreeEnvironment(driver->env);
        driver->runtime = 0;
        driver->env = 0;
        wasm_driver_leave_runtime(previous_pid);
        return WASMOS_ERR_APP_START_COMPILE;
    }

    /* Linear memory lives in the owner's user-VA window (PML4[1]):
     * m3_LoadModule -> InitMemory reserves it and writes the M3MemoryHeader and
     * data segments through that VA, so the owner address space must be ACTIVE
     * for the load.  Kernel-hosted drivers (e.g. chardev) run wasm_driver_start
     * from the kernel CR3, where PML4[1] is unmapped, so switch to the owner
     * root for the load and restore afterward.  No save/restore race: the
     * enclosing wasm_driver_enter_runtime disabled preemption and the load path
     * does not block. */
    uint64_t prev_root = paging_get_current_root_table();
    uint64_t owner_root = mm_context_root_table(owner_context_id);
    int switched_root = (owner_root != 0 && owner_root != prev_root);
    if (switched_root) {
        paging_switch_root(owner_root);
    }
    res = m3_LoadModule(driver->runtime, driver->module);
    if (switched_root) {
        paging_switch_root(prev_root);
    }
    if (res) {
        log_wasm3_error("[wasm-driver] load failed: ", res, driver->runtime);
        m3_FreeModule(driver->module);
        m3_FreeRuntime(driver->runtime);
        m3_FreeEnvironment(driver->env);
        driver->runtime = 0;
        driver->env = 0;
        driver->module = 0;
        wasm_driver_leave_runtime(previous_pid);
        return WASMOS_ERR_APP_START_COMPILE;
    }
    /* Linear memory is bound to the owner's user-VA window when the block is
     * reserved during m3_LoadModule (wasm3_linmem_reserve) and re-bound per
     * committed tail on grow, so no post-load rebind is needed here.  A rebind
     * would also fault: m3_GetMemory dereferences the header through the user VA,
     * which is only mapped under the owner CR3 (this runs under the caller's). */

    if (wasm3_link_wasmos(driver->module) != 0 || wasm3_link_env(driver->module) != 0) {
        klog_write("[wasm-driver] link failed\n");
        m3_FreeRuntime(driver->runtime);
        m3_FreeEnvironment(driver->env);
        driver->runtime = 0;
        driver->env = 0;
        driver->module = 0;
        wasm_driver_leave_runtime(previous_pid);
        return WASMOS_ERR_APP_START_COMPILE;
    }

    if (ipc_endpoint_create(owner_context_id, &driver->endpoint) != 0) {
        klog_write("[wasm-driver] endpoint allocation failed\n");
        m3_FreeRuntime(driver->runtime);
        m3_FreeEnvironment(driver->env);
        wasm_driver_reset(driver);
        wasm_driver_leave_runtime(previous_pid);
        return WASMOS_FULL;
    }

    driver->active = 1;
    trace_write("[wasm-driver] started\n");
    wasm_driver_leave_runtime(previous_pid);
    return 0;
}

/* Frees the wasm3 runtime and environment, unregisters the driver, and resets
 * the structure to inactive.  The driver's IPC endpoint is not destroyed here.
 *
 * Does NOT take driver->lock, so it must not race a wasm_driver_call on another
 * CPU — the caller has to have quiesced the driver first.  A NULL driver, and a
 * driver that was never started, are both no-ops. */
void wasm_driver_stop(wasm_driver_t* driver) {
    if (!driver) {
        return;
    }
    uint32_t previous_pid = wasm_driver_enter_runtime(driver);
    if (driver->runtime) {
        m3_FreeRuntime(driver->runtime);
    }
    if (driver->env) {
        m3_FreeEnvironment(driver->env);
    }
    wasm_driver_leave_runtime(previous_pid);
    wasm_driver_reset(driver);
}

int wasm_driver_import_known(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                             uint32_t name_len) {
    return wasm3_import_known(module, module_len, name, name_len);
}

/* Reports the driver's IPC endpoint.  Returns 0 with *out_endpoint set, or -1
 * for a NULL argument, a driver that is not active, or one without an endpoint —
 * the three are indistinguishable. */
int wasm_driver_endpoint(const wasm_driver_t* driver, uint32_t* out_endpoint) {
    if (!driver || !out_endpoint || !driver->active || driver->endpoint == IPC_ENDPOINT_NONE) {
        return -1;
    }
    *out_endpoint = driver->endpoint;
    return 0;
}

/* Runs the manifest's entry export with the manifest's entry_argv, under
 * driver->lock.
 *
 * BLOCKS for as long as the guest runs — a driver whose entry is an event loop
 * never returns from here — and holds the lock throughout, so no concurrent
 * wasm_driver_call can proceed meanwhile.  entry_argc above 4 is refused; a NULL
 * entry_argv is read as four zeros.
 *
 * Returns 0 when the guest returned normally, else an app_entry code
 * (abi/errors.yaml): NOT_STARTED for an inactive driver or a lock that cannot be
 * taken (a driver being torn down), NO_EXPORT for a missing entry export,
 * TOO_MANY_ARGS for an argument count over 4, and TRAPPED for a wasm3 trap; the
 * wasm3 error is logged. */
int wasm_driver_call_entry(wasm_driver_t* driver) {
    uint32_t argv[4] = {0, 0, 0, 0};
    uint32_t argc = 0;

    if (!driver || !driver->active || !driver->runtime || !driver->manifest.entry_export) {
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }

    argc = driver->manifest.entry_argc;
    if (argc > 4) {
        klog_write("[wasm-driver] entry args too large\n");
        return WASMOS_ERR_APP_ENTRY_TOO_MANY_ARGS;
    }
    for (uint32_t i = 0; i < argc; ++i) {
        argv[i] = driver->manifest.entry_argv ? driver->manifest.entry_argv[i] : 0;
    }

    IM3Function func = NULL;
    if (ksync_mutex_lock(&driver->lock) != KSYNC_MUTEX_OK) {
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }
    uint32_t previous_pid = wasm_driver_enter_runtime(driver);
    M3Result res = m3_FindFunction(&func, driver->runtime, driver->manifest.entry_export);
    if (res) {
        log_wasm3_error("[wasm-driver] entry lookup failed: ", res, driver->runtime);
        wasm_driver_leave_runtime(previous_pid);
        (void)ksync_mutex_unlock(&driver->lock);
        return WASMOS_ERR_APP_ENTRY_NO_EXPORT;
    }
    const void* args[4] = {&argv[0], &argv[1], &argv[2], &argv[3]};
    res = wasm_driver_m3_call(func, argc, args);
    if (res) {
        log_wasm3_error("[wasm-driver] entry failed: ", res, driver->runtime);
        wasm_driver_leave_runtime(previous_pid);
        (void)ksync_mutex_unlock(&driver->lock);
        return WASMOS_ERR_APP_ENTRY_TRAPPED;
    }
    wasm_driver_leave_runtime(previous_pid);
    (void)ksync_mutex_unlock(&driver->lock);
    return 0;
}

/* Calls a named export under driver->lock, blocking until the guest returns.
 *
 * argv must point at an array of at least FOUR uint32_t regardless of argc, and
 * argc must not exceed 4: the argument pointers handed to wasm3 are always taken
 * from argv[0..3].  Unlike wasm_driver_call_entry, this does not check argc.
 * The values are passed by address, so a guest can write back through them.
 *
 * Returns 0 on success, else an app_entry code (abi/errors.yaml): NOT_STARTED
 * for a NULL driver, an inactive driver or a lock that cannot be taken,
 * NO_EXPORT for a NULL name or an export that does not exist, and TRAPPED for a
 * trap during the call; the wasm3 message is logged rather than returned. */
int wasm_driver_call(wasm_driver_t* driver, const char* export_name, uint32_t argc,
                     uint32_t* argv) {
    if (!driver || !driver->active || !driver->runtime) {
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }
    if (!export_name) {
        return WASMOS_ERR_APP_ENTRY_NO_EXPORT;
    }

    if (ksync_mutex_lock(&driver->lock) != KSYNC_MUTEX_OK) {
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }
    uint32_t previous_pid = wasm_driver_enter_runtime(driver);
    IM3Function func = NULL;
    M3Result res = m3_FindFunction(&func, driver->runtime, export_name);
    int rc = 0;
    if (res) {
        log_wasm3_error("[wasm-driver] lookup failed: ", res, driver->runtime);
        rc = WASMOS_ERR_APP_ENTRY_NO_EXPORT;
    } else {
        const void* args[4] = {&argv[0], &argv[1], &argv[2], &argv[3]};
        res = wasm_driver_m3_call(func, argc, args);
        if (res) {
            log_wasm3_error("[wasm-driver] call failed: ", res, driver->runtime);
            rc = WASMOS_ERR_APP_ENTRY_TRAPPED;
        }
    }
    wasm_driver_leave_runtime(previous_pid);
    (void)ksync_mutex_unlock(&driver->lock);
    return rc;
}

/* wasm_driver_call without driver->lock.  It exists for re-entrant call sites:
 * a host call made from inside a running export cannot retake a lock the same
 * thread already holds.  The caller therefore GUARANTEES it is already inside
 * that driver, and using it from anywhere else races every other caller.
 *
 * Same argv/argc requirements and same return convention as wasm_driver_call. */
int wasm_driver_call_unlocked(wasm_driver_t* driver, const char* export_name, uint32_t argc,
                              uint32_t* argv, int32_t* out_result) {
    if (!driver || !driver->active || !driver->runtime) {
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }
    if (!export_name) {
        return WASMOS_ERR_APP_ENTRY_NO_EXPORT;
    }
    uint32_t previous_pid = wasm_driver_enter_runtime(driver);
    IM3Function func = NULL;
    M3Result res = m3_FindFunction(&func, driver->runtime, export_name);
    if (res) {
        log_wasm3_error("[wasm-driver] lookup failed: ", res, driver->runtime);
        wasm_driver_leave_runtime(previous_pid);
        return WASMOS_ERR_APP_ENTRY_NO_EXPORT;
    }
    const void* args[4] = {&argv[0], &argv[1], &argv[2], &argv[3]};
    res = wasm_driver_m3_call(func, argc, args);
    if (res) {
        log_wasm3_error("[wasm-driver] call failed: ", res, driver->runtime);
        wasm_driver_leave_runtime(previous_pid);
        return WASMOS_ERR_APP_ENTRY_TRAPPED;
    }

    int32_t ret_i32 = 0;
    if (m3_GetRetCount(func) > 0) {
        const void* ret_ptrs[1] = {&ret_i32};
        if (m3_GetResults(func, 1, ret_ptrs) != m3Err_none) {
            ret_i32 = 0;
        }
    }
    if (out_result) {
        *out_result = ret_i32;
    }

    wasm_driver_leave_runtime(previous_pid);
    return 0;
}

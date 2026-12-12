/* warp_driver.cpp - WARP JIT-backed WASM module loader and driver runner.
 *
 * Exposes the same wasm_driver_* API as wasm_driver.c (only one of the two is
 * compiled, selected by WASMOS_WASM_RUNTIME) but backs it with vb::WasmModule,
 * the single-pass JIT compiler, and runs the compiled code in ring 3.
 *
 * Exception strategy: try/catch requires a working C++ unwinder, so the
 * per-thread exception checkpoint (include/warp_exception.h) is used instead.  Each call into
 * WARP arms a warp_setjmp checkpoint first; __cxa_throw longjmps directly back to
 * it, so an exception never propagates through kernel call frames — and nothing between
 * the throw and the checkpoint is unwound.  The WARP_CALL macro below packages that
 * pattern, but the call sites open-code it so they can run their own recovery. */

#include <cstdint>
#ifndef WASMOS_WARP_RUNTIME_LOAD_AOT
#define WASMOS_WARP_RUNTIME_LOAD_AOT 1
#endif
#include <new>

extern "C" {
#include "wasm_driver.h"
#include "wasmos_app.h"
#include "klog.h"
#include "serial.h"
#include "process.h"
#include "thread.h"
#include "warp_exception.h"
#include "sync/spinlock.h"
#include "ipc.h"
#include "string.h"
#include "paging.h"
#include "warp_driver_ring3_call_policy.h"
#ifdef WASMOS_WASM_RUNTIME_WARP
#include "warp_ring3.h"
#include "arch/warp_ring3_arch.h"
#include "cpu.h"
#include "cpu_local.h"
#endif
}

#define private public
#include "src/WasmModule/WasmModule.hpp"
#undef private
#include "src/core/runtime/MemoryHelper.hpp"
#include "src/core/runtime/TrapException.hpp"
#include "src/core/common/Span.hpp"
#include "src/core/common/ILogger.hpp"
#include "warp/shim.h"
#include "warp/link.h"

#ifdef WASMOS_WASM_RUNTIME_WARP
extern "C" {
/* from mem_utils_kernel.cpp */
int warp_mem_ring3_map_jit(uint64_t user_root, uint8_t const* jit_ptr, size_t jit_size);
int warp_mem_ring3_map_linmem(uint64_t user_root, uint8_t const* linmem_ptr);
void warp_mem_ring3_release_root(uint64_t user_root);
uint64_t warp_mem_linmem_basedata_length(uint8_t const* linmem_ptr);
}
/* basedataoffsets.hpp supplies BD::FromEnd::jobMemoryDataPtrPtr at compile time
 * without modifying any WARP source. */
#include "src/core/common/basedataoffsets.hpp"
namespace BD = Basedata;

/* Forward declarations for static ring-3 helpers defined later in this file. */
static void warp_r3_patch_basedata(uint8_t* linmem_kernel_ptr, uint64_t basedataLength,
                                   uint64_t stack_phys, uint64_t r3_linmem_base,
                                   uint64_t jit_kernel_base, uint64_t jit_size, uint64_t custom_ctx,
                                   uint64_t runtime_ptr);
static int warp_r3_call_export(vb::WasmModule* mod, const char* name, uint32_t argc,
                               const uint32_t* argv, uint64_t user_root, uint64_t stack_phys,
                               uint64_t r3_linmem_base, int32_t* out_result);
#endif

// ---------------------------------------------------------------------------
// Exception checkpoint (include/warp_exception.h)
// ---------------------------------------------------------------------------

/* Checkpoints do not nest: arming a second one on the same thread overwrites the
 * first, and the code below always disarms (`active = 0`) before returning through a
 * path that could throw again.  The checkpoint belongs to the calling thread, so it
 * survives the thread blocking inside the call and resuming on another CPU. */

/* WARP_CALL(err_ret, expr):
 *   - Arms the calling thread's exception checkpoint.
 *   - Evaluates `expr`, then disarms the checkpoint.
 *   - If __cxa_throw fires anywhere inside `expr`, it longjmps back here and the macro
 *     RETURNS `err_ret` from the ENCLOSING function — it does not resume after the
 *     macro, so anything the enclosing function still had to undo (a switched CR3, a
 *     held lock) is skipped. Usable only in a function whose return type `err_ret`
 *     converts to, and only where a checkpoint is not already armed.
 * Currently unreferenced: the call sites below open-code this pattern so they can run
 * their own recovery between the longjmp landing and the return. */
#define WARP_CALL(err_ret, expr)                                                                   \
    do {                                                                                           \
        warp_exception_checkpoint_t* _ckpt = warp_exception_get_checkpoint();                      \
        _ckpt->active = 1;                                                                         \
        if (warp_setjmp(_ckpt->jbuf)) {                                                            \
            klog_write("[warp-driver] WARP exception caught\n");                                   \
            _ckpt->active = 0;                                                                     \
            return (err_ret);                                                                      \
        }                                                                                          \
        (expr);                                                                                    \
        _ckpt->active = 0;                                                                         \
    } while (0)

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/* Stack fence handed to every ring-0 WARP entry point: the bottom of the canonical
 * higher half.  WARP's ACTIVE_STACK_OVERFLOW_CHECK traps when the stack pointer is at
 * or below it, comparing SIGNED on x86_64 (jle) and UNSIGNED on aarch64 (b.ls); every
 * kernel stack is above this address under both comparisons, so it never trips.  It
 * is therefore a disabling value, not a real guard: ring-0 WARP code gets no stack
 * overflow detection.  The ring-3 path replaces it with a genuine fence inside the user
 * stack (see warp_r3_patch_basedata). */
static const uint8_t* const k_stack_fence = reinterpret_cast<const uint8_t*>(0xFFFF800000000000ULL);

/* The driver's vb::WasmModule, stored type-erased in the C struct.  Undefined for a
 * driver whose wasm_module is null; every caller checks driver->active first. */
static inline vb::WasmModule* module_of(wasm_driver_t* d) noexcept {
    return static_cast<vb::WasmModule*>(d->wasm_module);
}

/* ILogger routing WARP diagnostics through klog_write. */
namespace {
class KernelLogger final : public vb::ILogger {
  public:
    KernelLogger& operator<<(char const* const msg) override {
        if (msg)
            klog_write(msg);
        return *this;
    }
    KernelLogger& operator<<(const vb::Span<char const>& msg) override {
        if (msg.data() && msg.size() > 0) {
            /* Span may not be null-terminated; copy to a stack buffer. */
            char buf[128];
            size_t n = msg.size() < 127 ? msg.size() : 127;
            __builtin_memcpy(buf, msg.data(), n);
            buf[n] = '\0';
            klog_write(buf);
        }
        return *this;
    }
    KernelLogger& operator<<(uint32_t const v) override {
        serial_write_hex64(v);
        return *this;
    }
};
static KernelLogger g_logger;
} // namespace

// ---------------------------------------------------------------------------
// Module start
// ---------------------------------------------------------------------------

/* Run the module's WASM start function under an exception checkpoint.  When `user_root`
 * is non-zero the call is made with that user CR3 loaded, because start() still executes
 * in ring 0 yet may call imports whose DYNAMIC_LINK pointers are user-space trampoline
 * VAs that only resolve in the module's own address space; the previous root is restored
 * before returning.  Returns 0 on success, -1 if WARP threw — in which case the CR3 is
 * NOT restored here, since the longjmp bypasses the restore. */
static int warp_driver_start_module(vb::WasmModule* mod, uint64_t user_root) {
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf) != 0) {
        klog_write("[warp-driver] exception during start\n");
        ckpt->active = 0;
        return -1;
    }
#ifdef WASMOS_WASM_RUNTIME_WARP
    /* Switch to the WARP user CR3 so ring-0 JIT code can reach trampoline VAs
     * (DYNAMIC_LINK) when start() calls any imported functions. */
    uint64_t old_cr3 = 0;
    if (user_root) {
        old_cr3 = paging_get_current_root_table();
        paging_switch_root(user_root);
    }
#else
    (void)user_root;
#endif
    mod->start(k_stack_fence);
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (old_cr3)
        paging_switch_root(old_cr3);
#endif
    ckpt->active = 0;
    return 0;
}

/* Idempotently run start() once per driver, then, for a ring-3 driver, finish the
 * address-space setup that only becomes possible after start(): the first WASM page is
 * probed so a ring-3 wrapper does not immediately fault on WARP's own bookkeeping
 * offsets, the linear-memory allocation is (re)published into the user root, and the
 * basedata is patched for user-space execution.  Returns 0 when the driver is started,
 * -1 for an inactive driver, a start() exception, or a linmem mapping failure. */
static int warp_driver_ensure_started(wasm_driver_t* driver, uint64_t user_root,
                                      uint64_t stack_phys) {
    if (!driver || !driver->active || !driver->wasm_module) {
        return -1;
    }
    if (driver->started) {
        return 0;
    }
    if (warp_driver_start_module(module_of(driver), user_root) != 0) {
        return -1;
    }
    driver->started = 1;
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (user_root) {
        vb::WasmModule* mod = module_of(driver);
        vb::Span<uint8_t const> compiled = mod->getCompiledBinary();
        /* Prime the first WASM page so ring-3 wrappers do not immediately trap
         * on the initial 0x1000/0x1004 stacktrace bookkeeping probes. */
        (void)mod->getLinearMemoryRegion(0xFFFFu, 1u);
        uint8_t* linmem = mod->getLinearMemoryRegion(0, 0);
        driver->r3_linmem_base =
            WARP_R3_LINMEM_BASE + (reinterpret_cast<uint64_t>(linmem) & 0xFFFULL);
        if (warp_mem_ring3_map_linmem(user_root, linmem) != 0) {
            return -1;
        }
        uint64_t bd_len = warp_mem_linmem_basedata_length(linmem);
        warp_r3_patch_basedata(linmem,
                               bd_len,
                               stack_phys,
                               driver->r3_linmem_base,
                               reinterpret_cast<uint64_t>(compiled.data()),
                               static_cast<uint64_t>(compiled.size()),
                               reinterpret_cast<uint64_t>(mod->getContext()),
                               reinterpret_cast<uint64_t>(&mod->runtime_));
    }
#else
    (void)stack_phys;
#endif
    return 0;
}

// ---------------------------------------------------------------------------
// Call helper — invokes an exported function with 0-4 i32 args
// ---------------------------------------------------------------------------

/* Invoke exported function `name` with `argc` i32 arguments from `argv`.  With a
 * non-zero `user_root` this becomes a ring-3 call via warp_r3_call_export; otherwise the
 * JIT wrapper is called directly in ring 0 under an exception checkpoint.  `argc` above
 * 4 is NOT rejected: the extra arguments are dropped and only argv[0..3] are passed, so
 * `argv` must have at least 4 readable elements whenever argc >= 4.  Returns 0 when the
 * call completed, -1 when WARP threw or the guest trapped. */
/* Call export `name` with up to four i32 arguments. Returns 0 when the call
 * completed, -1 when WARP threw or the guest trapped; `out_result` (optional)
 * then receives the export's i32 result, 0 for an export without one. */
static int call_export_mod(vb::WasmModule* mod, const char* name, uint32_t argc,
                           const uint32_t* argv, uint64_t user_root = 0, uint64_t stack_phys = 0,
                           int32_t* out_result = nullptr) {
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (user_root)
        return warp_r3_call_export(
            mod,
            name,
            argc,
            argv,
            user_root,
            stack_phys,
            WARP_R3_LINMEM_BASE +
                (reinterpret_cast<uint64_t>(mod->getLinearMemoryRegion(0, 0)) & 0xFFFULL),
            out_result);
#else
    (void)user_root;
    (void)stack_phys;
#endif
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf)) {
        klog_write("[warp-driver] exception during export call\n");
        ckpt->active = 0;
        return -1;
    }
    std::array<vb::WasmValue, 1> results{};
    switch (argc) {
    case 0:
        results = mod->callExportedFunctionWithName<1>(k_stack_fence, name);
        break;
    case 1:
        results = mod->callExportedFunctionWithName<1>(k_stack_fence, name, argv[0]);
        break;
    case 2:
        results = mod->callExportedFunctionWithName<1>(k_stack_fence, name, argv[0], argv[1]);
        break;
    case 3:
        results =
            mod->callExportedFunctionWithName<1>(k_stack_fence, name, argv[0], argv[1], argv[2]);
        break;
    default:
        results = mod->callExportedFunctionWithName<1>(
            k_stack_fence, name, argv[0], argv[1], argv[2], argv[3]);
        break;
    }
    ckpt->active = 0;
    if (out_result) {
        *out_result = results[0].i32;
    }
    return 0;
}

/* call_export_mod with the driver's ring-3 root and stack filled in.  Currently
 * unreferenced; the public entry points call call_export_mod directly so they can drop
 * the lock first. */
__attribute__((unused)) static int call_export(wasm_driver_t* driver, const char* name,
                                               uint32_t argc, const uint32_t* argv) {
#ifdef WASMOS_WASM_RUNTIME_WARP
    return call_export_mod(
        module_of(driver), name, argc, argv, driver->r3_user_root, driver->r3_stack_phys);
#else
    return call_export_mod(module_of(driver), name, argc, argv);
#endif
}

#ifdef WASMOS_WASM_RUNTIME_WARP
// ---------------------------------------------------------------------------
// Ring-3 execution helpers
// ---------------------------------------------------------------------------

/* Kernel direct-map base for physical → virtual alias translation */
static constexpr uint64_t kHalfBase = KERNEL_HIGHER_HALF_BASE;

/* Patch the basedata so ring-3 JIT code can reload linMem correctly after
 * any hostcall (LINEAR_MEMORY_BOUNDS_CHECKS=1 caches/restores linMem base
 * around every import call via a double-indirect pointer).
 *
 * A "proxy" pointer is placed in the ring-3 stack at WARP_R3_STACK_BASE+0:
 *   proxy = WARP_R3_LINMEM_BASE - basedataLength  (user VA of alloc start)
 * Then patch basedata[jobMemoryDataPtrPtr] = WARP_R3_STACK_BASE (user VA).
 *
 * In ring-3, the JIT wrapper does:
 *   mov r, [RSI - BD::FromEnd::jobMemoryDataPtrPtr]  → loads WARP_R3_STACK_BASE
 *   mov r, [r]                                        → loads alloc-start user VA
 *   add r, basedataLength                             → gets WARP_R3_LINMEM_BASE
 */
static void warp_r3_patch_basedata(uint8_t* linmem_kernel_ptr, uint64_t basedataLength,
                                   uint64_t stack_phys, uint64_t r3_linmem_base,
                                   uint64_t jit_kernel_base, uint64_t jit_size, uint64_t custom_ctx,
                                   uint64_t runtime_ptr) {
    if (!linmem_kernel_ptr || basedataLength == 0)
        return;

    auto patch_jit_va = [jit_kernel_base, jit_size](uint64_t* slot) {
        if (!slot || !*slot)
            return;
        uint64_t v = *slot;
        if (v < jit_kernel_base || v >= jit_kernel_base + jit_size)
            return;
        *slot = WARP_R3_JIT_BASE + (v - jit_kernel_base);
    };

    /* Write alloc-start user VA into the proxy slot (ring-3 stack bottom). */
    uint64_t* proxy_kernel = reinterpret_cast<uint64_t*>(stack_phys | kHalfBase);
    *proxy_kernel = r3_linmem_base - basedataLength;

    /* Patch the basedata jobMemoryDataPtrPtr field to point to the proxy. */
    uint64_t* bd_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::jobMemoryDataPtrPtr));
    *bd_field = static_cast<uint64_t>(WARP_R3_STACK_BASE);

    /* Patch the memory helper pointer to a ring-3 syscall trampoline.
     * The kernel currently handles only in-bounds requests here; growth that
     * would require remapping remains a deferred ring-3 gap. */
    uint64_t* mh_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::memoryHelperPtr));
    *mh_field = static_cast<uint64_t>(WARP_R3_MEMHELPER_TRAMPOLINE);

    /* ACTIVE_STACK_OVERFLOW_CHECK compares RSP against basedata.stackFence and
     * traps when RSP falls below it. The kernel start() path seeds this with a
     * higher-half fence, which is invalid once exports execute on the user
     * ring-3 stack. */
    uint64_t* sf_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::stackFence));
    *sf_field = static_cast<uint64_t>(WARP_R3_STACK_BASE + 64ULL);

    uint64_t* nsf_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::nativeStackFence));
    *nsf_field = static_cast<uint64_t>(WARP_R3_STACK_BASE + 64ULL + 4096ULL);

    uint64_t* ctx_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::customCtxOffset));
    *ctx_field = custom_ctx;

    uint64_t* runtime_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::runtimePtrOffset));
    *runtime_field = runtime_ptr;

    /* AOT and some JIT paths consult compiled-binary metadata through basedata.
     * Translate any embedded kernel compiled-binary aliases to the user JIT VA. */
    patch_jit_va(reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::tableAddressOffset)));
    patch_jit_va(reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::binaryModuleStartAddressOffset)));
    patch_jit_va(reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::linkStatusAddressOffset)));
}

/* Ring-3 user VA of the JIT wrapper for exported function `name`.  Resolves the kernel
 * address through WARP's runtime under an exception checkpoint, then rebases it into the
 * user JIT window by its offset within the compiled binary.  Returns 0 when the lookup
 * threw or the resolved address lies outside the compiled binary — which is the check
 * that keeps a bad export from being turned into an arbitrary user VA. */
static uint64_t warp_r3_resolve_export(vb::WasmModule* mod, const char* name) {
    vb::Span<char const> name_span(name, __builtin_strlen(name));
    uint8_t const* kernel_fn = nullptr;
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf)) {
        ckpt->active = 0;
        return 0;
    }
    {
        auto const raw_fn =
            mod->runtime_.getRawExportedFunctionByName(name_span, vb::Span<char const>{});
        kernel_fn = raw_fn.info().fncPtr();
    }
    ckpt->active = 0;

    vb::Span<uint8_t const> compiled = mod->getCompiledBinary();
    if (kernel_fn < compiled.data() || kernel_fn >= compiled.data() + compiled.size()) {
        return 0;
    }
    uint64_t offset = static_cast<uint64_t>(kernel_fn - compiled.data());
    return WARP_R3_JIT_BASE + offset;
}

/* Invoke WASM export 'name' in ring 3, blocking the kernel thread until
 * the WARP_RETURN syscall fires.  Returns 0 on success, -1 on error.
 *
 * Entry/exit contract.  What is saved is exactly the calling process's page-table root,
 * into t->warp_r3_old_cr3, and the resume point, into t->warp_r3_jbuf; both live on the
 * THREAD, not on cpu_local, because the guest can block inside a host call and be
 * resumed on a different CPU, and the WARP_RETURN handler must find this thread's
 * landing pad wherever it fires.  Nothing else is saved: the guest's general registers
 * are set up by arch_warp_r3_enter, and the kernel keeps no copy.
 *
 * The checkpoint covers the whole guest execution, from the setjmp to WARP_RETURN.  It
 * is NOT the C++ exception checkpoint — that one (warp_exception_get_checkpoint) is
 * armed here only around warp_r3_resolve_export; the guest itself leaves
 * through the return trampoline or faults, it does not unwind into this frame.
 *
 * Between arming t->warp_r3_active and the entry into ring 3 nothing may block, reschedule, or
 * switch the root table: the CR3 is already the guest's, so a context switch out of
 * here would restore a root that no longer matches the saved one.  The caller therefore
 * drops driver->lock and the runtime binding before calling in (see
 * warp_driver_ring3_call_policy_resolve) rather than holding them across the guest.
 * After the longjmp lands, the kernel root is restored first and only then is the
 * guest's trap code read out of the ring-3 stack through its kernel alias. */
static int warp_r3_call_export(vb::WasmModule* mod, const char* name, uint32_t argc,
                               const uint32_t* argv, uint64_t user_root, uint64_t stack_phys,
                               uint64_t r3_linmem_base, int32_t* out_result) {
    uint64_t r3_fn_va = warp_r3_resolve_export(mod, name);
    if (r3_fn_va == 0) {
        klog_write("[warp-r3] failed to resolve export\n");
        /* TODO: a missing export and a guest trap (below) both return -1, and the
         * process manager maps any failed entry to PROC_EXIT_REASON_TRAPPED
         * (process_manager_spawn.c, wasmos_app_call_entry's caller), so a module
         * without its entry export is reported as having trapped. The return is
         * kernel-internal; distinguishing them needs a reason in
         * wasmos_app_call_entry's result, on both runtimes (wasm_driver.c). */
        return -1;
    }

    /* Set up ring-3 call frame on the user stack (via kernel alias).
     *
     * Layout (from WARP_R3_STACK_BASE upward, using kernel alias for writes):
     *   [+0]  proxy_ptr: alloc-start user VA (for bounds-check restore)
     *   [+8]  serArgs[0..3]: up to 4 × uint64_t serialized WASM args
     *   [+40] trapCode: uint64_t, 0 = no trap
     *   [+48] results: uint64_t (space for one i32 return value)
     *   [+56] entryTarget: uint64_t, loaded by the debug entry trampoline
     *   [+64] entryRsp: uint64_t, captures the user stack pointer at entry
     * The return address (WARP_R3_RET_TRAMPOLINE) and the initial stack pointer
     * are arch_warp_r3_enter's to place. */
    uint8_t* kstack = reinterpret_cast<uint8_t*>(stack_phys | kHalfBase);

    /* proxy_ptr is already set by warp_r3_patch_basedata. */

    /* serArgs at kstack+8, user VA = WARP_R3_STACK_BASE + 8 */
    uint64_t* ser_args = reinterpret_cast<uint64_t*>(kstack + WARP_R3_FRAME_SER_ARGS);
    for (uint32_t i = 0; i < 4; ++i)
        ser_args[i] = (i < argc) ? static_cast<uint64_t>(argv[i]) : 0ULL;

    /* trapCode, results, and entry trampoline scratch */
    uint64_t* trap_code_k = reinterpret_cast<uint64_t*>(kstack + WARP_R3_FRAME_TRAP_CODE);
    uint64_t* results_k = reinterpret_cast<uint64_t*>(kstack + WARP_R3_FRAME_RESULTS);
    uint64_t* entry_target_k = reinterpret_cast<uint64_t*>(kstack + WARP_R3_FRAME_ENTRY_TARGET);
    *trap_code_k = 0;
    *results_k = 0;
    *entry_target_k = r3_fn_va;

    /* The JIT wrapper's arguments:
     *   0 = serArgs user VA
     *   1 = per-module linMem user VA (preserves low-page offset)
     *   2 = trapCode user VA
     *   3 = results user VA */
    arch_warp_r3_call_t call = {};
    call.entry_va = WARP_R3_ENTRY_TRAMPOLINE;
    call.return_va = WARP_R3_RET_TRAMPOLINE;
    call.stack_top_va = WARP_R3_STACK_TOP;
    call.stack_top_kernel = kstack + WARP_R3_STACK_SIZE;
    call.args[0] = WARP_R3_STACK_BASE + 8u;
    call.args[1] = r3_linmem_base;
    call.args[2] = WARP_R3_STACK_BASE + 40u;
    call.args[3] = WARP_R3_STACK_BASE + 48u;

    /* Switch to WARP user CR3; kernel higher-half is still accessible
     * because paging_create_address_space shares PML4[511].
     * The call state (old_cr3 / active / jbuf) lives in the calling thread, not
     * cpu-local: a ring-3 call can block in a hostcall and resume on another
     * CPU, so WARP_RETURN must longjmp to this thread's checkpoint regardless of
     * which CPU it fires on. */
    thread_t* t = cpu_local()->current_thread;
    /* Capture the calling process's root table (each ring-3 WARP process has its
     * own; it is not the global kernel root) so WARP_RETURN can restore it. */
    t->warp_r3_old_cr3 = paging_get_current_root_table();
    paging_switch_root(user_root);

    /* The interrupt state the call starts in. The jump back lands from the
     * WARP_RETURN syscall, which runs with interrupts masked (an x86_64 interrupt
     * gate, an aarch64 exception), and the jump buffer restores no PSTATE/RFLAGS,
     * so without this the driver thread would continue with interrupts masked and
     * never be preempted. Not modified between the setjmp and the jump. */
    arch_irq_flags_t irq_state = arch_irq_save();
    arch_irq_restore(irq_state);

    /* Checkpoint: longjmp from WARP_RETURN syscall handler lands here. */
    t->warp_r3_active = 1;
    if (warp_setjmp(t->warp_r3_jbuf) != 0) {
        /* WARP_RETURN fired — restore the kernel root first, with interrupts
         * still masked, then the interrupt state the call began in. */
        paging_switch_root(t->warp_r3_old_cr3);
        t->warp_r3_entry_sp = 0;
        arch_irq_restore(irq_state);
        uint64_t tc = *reinterpret_cast<uint64_t*>(kstack + WARP_R3_FRAME_TRAP_CODE);
        if (tc == 0) {
            /* The wrapper stores an i32 result in the zeroed results slot; an
             * export without one leaves it 0. */
            if (out_result) {
                *out_result = static_cast<int32_t>(
                    *reinterpret_cast<uint64_t*>(kstack + WARP_R3_FRAME_RESULTS));
            }
            return 0;
        }
        /* A guest trap never reaches __cxa_throw: the JIT returns its code here. The
         * message is WARP's own for that code (TrapException::what). */
        vb::TrapException trap(static_cast<vb::TrapCode>(tc));
        klog_printf(
            "[warp] trap in %s: %s (code %u)\n", name, trap.what(), static_cast<unsigned>(tc));
        return -1;
    }

    /* Ring-3 exceptions enter below this frame, on every CPU the call runs on
     * (thread_t.warp_r3_entry_sp); this CPU's entry stack is set here, the
     * dispatch sets it on any CPU the thread resumes on. */
    t->warp_r3_entry_sp = arch_read_sp();
    cpu_set_kernel_stack(static_cast<uint64_t>(t->warp_r3_entry_sp - 16u));

    /* Enter the debug entry trampoline, which captures the user stack pointer
     * and jumps to the real JIT wrapper stored in entryTarget. Never returns
     * here; resumes above. */
    arch_warp_r3_enter(&call);
}

/* Kernel side of WASMOS_SYSCALL_WARP_MEMORY_HELPER: a ring-3 guest asking for its
 * linear memory to be grown to at least `min_linmem_len` bytes.  `original_linmem_user_va`
 * is a USER VA (the guest's current linMem base) and `basedata_len` the byte distance
 * from the allocation start to that base.
 *
 * Returns the USER VA of the allocation start (linMem base minus basedata) that the
 * guest must reload, 0 on refusal, and ~0 when WARP's own helper signals that outcome.
 * A request already covered by the committed size returns the existing base without
 * growing.  On a real growth the new allocation is republished into the CURRENT user
 * root and the ring-3 stack's proxy slot at WARP_R3_STACK_BASE is rewritten, because
 * that slot is what the JIT's bounds-check reload dereferences.
 *
 * The current CR3 must already be the calling guest's root — it is, because this runs
 * on the INT 0x80 path out of that guest and before any root switch. */
extern "C" uint64_t warp_r3_memory_helper(uint64_t min_linmem_len, uint32_t basedata_len,
                                          uint64_t original_linmem_user_va) {
    if (basedata_len == 0 || original_linmem_user_va < USER_VA_MIN) {
        return 0;
    }

    uint8_t* linmem_user = reinterpret_cast<uint8_t*>(original_linmem_user_va);
    uint32_t actual_linmem = *reinterpret_cast<uint32_t*>(
        linmem_user - static_cast<ptrdiff_t>(BD::FromEnd::actualLinMemByteSize));
    if (min_linmem_len <= actual_linmem) {
        return original_linmem_user_va - static_cast<uint64_t>(basedata_len);
    }

    uint8_t* new_memory_base =
        vb::MemoryHelper::extensionRequest(min_linmem_len, basedata_len, linmem_user);
    if (!new_memory_base) {
        return 0;
    }
    if (reinterpret_cast<uintptr_t>(new_memory_base) == ~static_cast<uintptr_t>(0)) {
        return ~0ULL;
    }

    uint8_t* new_linmem_kernel = new_memory_base + basedata_len;
    uint64_t user_root = paging_get_current_root_table();
    if (warp_mem_ring3_map_linmem(user_root, new_linmem_kernel) != 0) {
        return 0;
    }

    uint64_t new_linmem_user_va =
        WARP_R3_LINMEM_BASE + (reinterpret_cast<uint64_t>(new_linmem_kernel) & 0xFFFULL);
    uint64_t new_memory_base_user_va = new_linmem_user_va - static_cast<uint64_t>(basedata_len);
    *reinterpret_cast<uint64_t*>(WARP_R3_STACK_BASE) = new_memory_base_user_va;
    return new_memory_base_user_va;
}
#endif /* WASMOS_WASM_RUNTIME_WARP */

/* Arm the one-shot linmem over-reservation for a module about to initialize.
 * The hint names the pid whose linear-memory block should move into a dedicated
 * per-app VA slot with a pinned base.  reserve_bytes carries the pid signal; the
 * slot itself is the fixed WARP_LINMEM_VA_STRIDE window, committed on demand.
 *
 * WHERE this is armed is load-bearing, so do not hoist it.  The hint is claimed
 * by the next page-backed warp_krealloc growth on the CPU bound to that pid, and
 * the compiler's own buffers are page-backed and grow constantly — so arming it
 * before compile() hands the VA slot to a compiler scratch buffer while the real
 * linear memory never gets one — the compiler makes an order of magnitude more
 * page-backed claims than the single linmem block does.  Arm it only immediately
 * before the runtime-setup phase that allocates linear memory.
 *
 * The arming is stored in the pid's own heap config (warp_heap_configure must
 * have run) and claimed only for cpu_local()->wasm3_heap_bound_pid, so a spawn
 * arming its hint on another CPU at the same time can neither steal nor
 * overwrite this one. A lost arming leaves the linear memory in a contiguous
 * direct-mapped block for the app's lifetime. */
static void warp_linmem_reserve_hint_for(uint32_t pid, uint64_t initial_linmem) {
    /* Generous default: back every WARP app with a large reserved window so it
     * can grow on demand and host zero-copy overlays, rather than the tiny
     * per-driver heap declared in the manifest.  This only sizes the reserved-VA
     * placement/scan window inside the fixed WARP_LINMEM_VA_STRIDE slot; physical
     * pages are still committed lazily.  Mirrors the
     * wasm3 side, where InitMemory floors maxPages to the 2 GiB slot. */
    const uint64_t floor = 512ULL * 1024ULL * 1024ULL; /* 512 MiB */
    if (initial_linmem < floor) {
        initial_linmem = floor;
    }
    warp_linmem_reserve_hint(pid, initial_linmem);
}

// ---------------------------------------------------------------------------
// Public C API
// ---------------------------------------------------------------------------

extern "C" {

/* Nothing to initialize under WARP: the only state this owned was the VM
 * thread-slot table, retired with the thread_* host calls. The symbol stays
 * because kernel.c calls it for whichever runtime is built. */
void wasm_driver_init(void) {}

int wasm_driver_start(wasm_driver_t* driver, const wasm_driver_manifest_t* manifest,
                      uint32_t owner_context_id) {
    if (!driver || !manifest || !manifest->module_bytes || !manifest->module_size ||
        !owner_context_id) {
        return -1;
    }

    driver->manifest = *manifest;
    driver->wasm_module = nullptr;
    driver->owner_context_id = owner_context_id;
    driver->active = 0;
    driver->started = 0;
    ksync_spinlock_init(&driver->lock);
#ifdef WASMOS_WASM_RUNTIME_WARP
    driver->r3_user_root = 0;
    driver->r3_stack_phys = 0;
    driver->r3_linmem_base = 0;
#endif

    process_t* owner = process_find_by_context(owner_context_id);
    driver->owner_pid = owner ? owner->pid : process_current_pid();

    klog_write("[warp-driver] start: ");
    klog_write(manifest->name ? manifest->name : "?");
    klog_write("\n");

    warp_heap_configure(driver->owner_pid, manifest->heap_size, 2ULL * 1024ULL * 1024ULL * 1024ULL);

    uint32_t prev = warp_runtime_enter(driver->owner_pid);

    /* Allocate and compile/load the WASM module; catch any WARP exceptions. */
    /* volatile: assigned after the checkpoints below are armed and read in their
     * landing pads, and a non-volatile local modified between warp_setjmp and the
     * jump holds an unspecified value there (arch/warp_jmp.h) -- in practice the
     * nullptr it held at the setjmp, so the half-built module would leak. */
    vb::WasmModule* volatile mod = nullptr;
    void* warp_ctx = warp_context_for_pid(driver->owner_pid);
    if (!warp_ctx) {
        warp_runtime_leave(prev);
        return -1;
    }
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();

    /* AOT path: try loading a pre-compiled binary if one was embedded in the
     * .wap.  On failure — a WARP exception, or a stale blob whose imports do not
     * match the current hostcall table — control falls through to the JIT path
     * below and the module object is deleted and rebuilt fresh.  Building with
     * WASMOS_WARP_RUNTIME_LOAD_AOT=OFF skips this path entirely, forcing every
     * app through the JIT while leaving the packed artifacts byte-identical, so
     * an AOT and a JIT boot differ only in the kernel and stay A/B comparable. */
    int use_jit = 1;
    /* A package that carries AOT code this kernel will not run is compiled at
     * load instead (wasmos_app_aot_select). The name ends the line: console
     * output is test input, and a utility's own errors start with "<name>:". */
    if (WASMOS_WARP_RUNTIME_LOAD_AOT) {
        const char* why = nullptr;
        if (manifest->compiled_status == WASMOS_APP_AOT_OTHER_ARCH) {
            why = "no AOT binary for this architecture";
        } else if (manifest->compiled_status == WASMOS_APP_AOT_UNTRUSTED) {
            why = "AOT binary of a package not signed by a trusted key";
        } else if (manifest->compiled_status == WASMOS_APP_AOT_STALE_ABI) {
            why = "AOT binary compiled against another host-call table";
        }
        if (why) {
            klog_printf("[warp-driver] %s, compiling %s at load\n",
                        why,
                        manifest->name ? manifest->name : "?");
        }
    }
    /* An AOT binary rebinds its imports by POSITION in the host-call table
     * (wasmos_symbols_aot.inc); wasmos_app_aot_select hands over only a binary
     * whose .wap record names this kernel's table (WASMOS_HOSTCALL_ABI_TAG). */
    if (WASMOS_WARP_RUNTIME_LOAD_AOT && manifest->compiled_bytes != nullptr &&
        manifest->compiled_size > 0) {
        ckpt->active = 1;
        if (warp_setjmp(ckpt->jbuf)) {
            /* AOT load failed — discard the half-initialised module and let
             * the JIT path below handle it. */
            ckpt->active = 0;
            klog_printf("[warp-driver] AOT load failed for %s, falling back to JIT\n",
                        manifest->name ? manifest->name : "?");
            delete mod;
            mod = nullptr;
        } else {
            klog_printf("[warp-driver] using AOT binary for %s\n",
                        manifest->name ? manifest->name : "?");
            mod = new vb::WasmModule(UINT64_MAX, g_logger, false, warp_ctx, 10U);
            /* Arm the linmem-block identification: the first warp_krealloc grow
             * (inside initFromCompiledBinary) moves the block into a dedicated
             * per-app VA slot (reserve VA, commit on demand, base pinned). */
            warp_linmem_reserve_hint_for(driver->owner_pid, manifest->heap_size);
            vb::Span<uint8_t const> compiled(manifest->compiled_bytes, manifest->compiled_size);
            vb::Span<uint8_t const> empty_debug(nullptr, 0);
            /* initFromCompiledBinary requires DYNAMIC_LINK symbols, which the
             * ring-3 table is (see the JIT path below for the full rationale). */
            mod->initFromCompiledBinary(compiled, warp_wasmos_symbols_ring3(), empty_debug);
            ckpt->active = 0;
            use_jit = 0;
        }
    }

    /* JIT path: used when no AOT binary was present or AOT loading failed. */
    if (use_jit) {
        ckpt->active = 1;
        if (warp_setjmp(ckpt->jbuf)) {
            klog_write("[warp-driver] module compilation failed\n");
            /* Re-arm the checkpoint before calling the WasmModule destructor.
             * If the destructor throws (e.g. while freeing partially-compiled
             * JIT code), the exception is caught here rather than reaching the
             * top-level handler and causing a kernel panic. */
            ckpt->active = 1;
            if (warp_setjmp(ckpt->jbuf) == 0) {
                delete mod;
            }
            ckpt->active = 0;
            mod = nullptr;
            warp_runtime_leave(prev);
            return -1;
        }
        mod = new vb::WasmModule(UINT64_MAX, g_logger, false, warp_ctx, 10U);
        vb::Span<uint8_t const> bc(manifest->module_bytes, manifest->module_size);
        /* This is initFromBytecode split open (compile -> setupRuntime) purely so
         * the reserve hint can be armed between the two phases — see
         * warp_linmem_reserve_hint_for for why arming it any earlier misfires.
         * CompileResult owns the spans handed to setupRuntime, so `res` must stay
         * in scope across initFromCompiledBinary.
         *
         * Ring 3 is the only WARP execution model, so the symbol table is not a
         * build-time choice: initFromCompiledBinary rejects STATIC linkage, and
         * the ring-3 table is the DYNAMIC one.  warp_wasmos_symbols_ring3() is
         * itself declared under WASMOS_WASM_RUNTIME_WARP (warp/link.h), so a
         * build that somehow compiled this file without the runtime fails here
         * on an undeclared identifier rather than silently taking a wrong path. */
        vb::Span<vb::NativeSymbol const> syms = warp_wasmos_symbols_ring3();
        vb::WasmModule::CompileResult res = mod->compile(bc, syms);
        warp_linmem_reserve_hint_for(driver->owner_pid, manifest->heap_size);
        mod->initFromCompiledBinary(res.getModule().span(), syms, res.getDebugSymbol().span());
        ckpt->active = 0;
    }

    warp_bind_module(mod, driver->owner_pid);

#ifdef WASMOS_WASM_RUNTIME_WARP
    /* Set up per-module ring-3 user address space and dual-map JIT+linmem. */
    {
        uint64_t user_root = 0;
        uint64_t stack_phys = 0;
        if (warp_r3_setup(&user_root, &stack_phys) != 0) {
            klog_write("[warp-r3] setup failed\n");
            delete mod;
            warp_runtime_leave(prev);
            return -1;
        }
        vb::Span<uint8_t const> jit = mod->getCompiledBinary();
        uint8_t* linmem = mod->getLinearMemoryRegion(0, 0);
        int jit_rc = warp_mem_ring3_map_jit(user_root, jit.data(), jit.size());
        int lm_rc = warp_mem_ring3_map_linmem(user_root, linmem);
        if (jit_rc != 0 || lm_rc != 0) {
            klog_write("[warp-r3] dual-map failed\n");
            warp_r3_teardown(user_root, stack_phys);
            delete mod;
            warp_runtime_leave(prev);
            return -1;
        }
        driver->r3_user_root = user_root;
        driver->r3_stack_phys = stack_phys;
        driver->r3_linmem_base =
            WARP_R3_LINMEM_BASE + (reinterpret_cast<uint64_t>(linmem) & 0xFFFULL);
    }
#endif

    if (ipc_endpoint_create(owner_context_id, &driver->endpoint) != IPC_OK) {
        klog_write("[warp-driver] endpoint alloc failed\n");
        delete mod;
        warp_runtime_leave(prev);
        return -1;
    }

    driver->wasm_module = mod;
    driver->active = 1;
    warp_runtime_leave(prev);
    return 0;
}

void wasm_driver_stop(wasm_driver_t* driver) {
    if (!driver || !driver->active)
        return;
    uint32_t prev = warp_runtime_enter(driver->owner_pid);
    /* Before the slot and the ring-3 root go: a revoke must not detach a
     * window from either once they are released. */
    wasm_xfer_windows_release_pid(driver->owner_pid);
    /* Before the delete: the module's linear memory is the slot whose decommit
     * frees every frame mapped in it, firmware tables included. */
    warp_phys_map_release_pid(driver->owner_pid);
    delete module_of(driver);
    driver->wasm_module = nullptr;
    warp_heap_release(driver->owner_pid);
    warp_ctx_release_pid(driver->owner_pid);
    warp_runtime_leave(prev);
    driver->active = 0;
    driver->started = 0;
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (driver->r3_user_root) {
        /* The root's publication state goes before the root: its frame is reused
         * by a later address space, which must not inherit the state. */
        warp_mem_ring3_release_root(driver->r3_user_root);
        warp_r3_teardown(driver->r3_user_root, driver->r3_stack_phys);
        driver->r3_user_root = 0;
        driver->r3_stack_phys = 0;
        driver->r3_linmem_base = 0;
    }
#endif
}

int wasm_driver_import_known(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                             uint32_t name_len) {
#if BUILTIN_FUNCTIONS
    /* WARP links its "builtin" module itself, before consulting any symbol table
     * (Frontend::parseImportSection in libs/warp/src/core/compiler/frontend/
     * Frontend.cpp, builtinFunctionNames): these names, in that list's order.
     * WARP also matches each builtin's signature; a mismatched one stays
     * unlinked and traps when called, which this name check does not catch. */
    static const char* const k_builtins[] = {"trap",
                                             "getLengthOfLinkedMemory",
                                             "getU8FromLinkedMemory",
                                             "getI8FromLinkedMemory",
                                             "getU16FromLinkedMemory",
                                             "getI16FromLinkedMemory",
                                             "getU32FromLinkedMemory",
                                             "getI32FromLinkedMemory",
                                             "getU64FromLinkedMemory",
                                             "getI64FromLinkedMemory",
                                             "getF32FromLinkedMemory",
                                             "getF64FromLinkedMemory",
                                             "copyFromLinkedMemory",
                                             "isFunctionLinked",
                                             "tracePoint"};
    if (str_eq_bytes(module, module_len, "builtin")) {
        for (const char* builtin : k_builtins) {
            if (str_eq_bytes(name, name_len, builtin)) {
                return 1;
            }
        }
        return 0;
    }
#endif
    /* WARP's default import symbols (the MemoryDump extension) exist only with
     * ENABLE_EXTENSIONS, which this build leaves off. */
    vb::Span<vb::NativeSymbol const> syms = warp_wasmos_symbols_ring3();
    for (uint32_t i = 0; i < syms.size(); ++i) {
        if (str_eq_bytes(module, module_len, syms[i].moduleName) &&
            str_eq_bytes(name, name_len, syms[i].symbol)) {
            return 1;
        }
    }
    return 0;
}

int wasm_driver_endpoint(const wasm_driver_t* driver, uint32_t* out) {
    if (!driver || !out)
        return -1;
    *out = driver->endpoint;
    return 0;
}

int wasm_driver_call_entry(wasm_driver_t* driver) {
    if (!driver || !driver->active || !driver->wasm_module)
        return -1;
#ifdef WASMOS_WASM_RUNTIME_WARP
    /* Use the noirq variant (no preempt_disable) so that:
     *  - the timer can still fire and advance process_tick during the
     *    ring-0 ensure_started / mod->start() phase, and
     *  - preempt_disable_count stays 0, which lets the watchdog
     *    recognise the ring-0 startup as a transient non-stall condition.
     * Matches the runtime_lock precedent (see spinlock.c). */
    ksync_spinlock_lock_noirq(&driver->lock);
    uint64_t r3_root = driver->r3_user_root;
    uint64_t r3_stack = driver->r3_stack_phys;
#else
    ksync_spinlock_lock(&driver->lock);
    uint64_t r3_root = 0;
    uint64_t r3_stack = 0;
#endif
    uint32_t prev = warp_runtime_enter(driver->owner_pid);
    if (warp_driver_ensure_started(driver, r3_root, r3_stack) != 0) {
        warp_runtime_leave(prev);
#ifdef WASMOS_WASM_RUNTIME_WARP
        ksync_spinlock_unlock_noirq(&driver->lock);
#else
        ksync_spinlock_unlock(&driver->lock);
#endif
        return -1;
    }
#ifdef WASMOS_WASM_RUNTIME_WARP
    warp_driver_ring3_call_policy_t policy = warp_driver_ring3_call_policy_resolve(r3_root);
    if (policy.release_before_call) {
        /* Release lock and runtime binding before entering ring 3.  Clear any
         * need_resched that accumulated during ring-0 ensure_started so the
         * ring-3 process starts with a fresh scheduling window. */
        warp_runtime_leave(prev);
        ksync_spinlock_unlock_noirq(&driver->lock);
        if (policy.clear_resched_before_call) {
            process_clear_resched();
        }
        return call_export_mod(module_of(driver),
                               driver->manifest.entry_export,
                               driver->manifest.entry_argc,
                               driver->manifest.entry_argv,
                               r3_root,
                               r3_stack);
    }
    int rc = call_export_mod(module_of(driver),
                             driver->manifest.entry_export,
                             driver->manifest.entry_argc,
                             driver->manifest.entry_argv,
                             r3_root,
                             r3_stack);
    warp_runtime_leave(prev);
    ksync_spinlock_unlock_noirq(&driver->lock);
    return rc;
#else
    int rc = call_export_mod(module_of(driver),
                             driver->manifest.entry_export,
                             driver->manifest.entry_argc,
                             driver->manifest.entry_argv,
                             r3_root,
                             r3_stack);
    warp_runtime_leave(prev);
    ksync_spinlock_unlock(&driver->lock);
    return rc;
#endif
}

int wasm_driver_call(wasm_driver_t* driver, const char* name, uint32_t argc, uint32_t* argv) {
    if (!driver || !driver->active || !driver->wasm_module)
        return -1;
#ifdef WASMOS_WASM_RUNTIME_WARP
    ksync_spinlock_lock_noirq(&driver->lock);
    uint64_t r3_root = driver->r3_user_root;
    uint64_t r3_stack = driver->r3_stack_phys;
#else
    ksync_spinlock_lock(&driver->lock);
    uint64_t r3_root = 0;
    uint64_t r3_stack = 0;
#endif
    uint32_t prev = warp_runtime_enter(driver->owner_pid);
    if (warp_driver_ensure_started(driver, r3_root, r3_stack) != 0) {
        warp_runtime_leave(prev);
#ifdef WASMOS_WASM_RUNTIME_WARP
        ksync_spinlock_unlock_noirq(&driver->lock);
#else
        ksync_spinlock_unlock(&driver->lock);
#endif
        return -1;
    }
#ifdef WASMOS_WASM_RUNTIME_WARP
    warp_driver_ring3_call_policy_t policy = warp_driver_ring3_call_policy_resolve(r3_root);
    if (policy.release_before_call) {
        warp_runtime_leave(prev);
        ksync_spinlock_unlock_noirq(&driver->lock);
        if (policy.clear_resched_before_call) {
            process_clear_resched();
        }
        return call_export_mod(module_of(driver), name, argc, argv, r3_root, r3_stack);
    }
    int rc = call_export_mod(module_of(driver), name, argc, argv, r3_root, r3_stack);
    warp_runtime_leave(prev);
    ksync_spinlock_unlock_noirq(&driver->lock);
    return rc;
#else
    int rc = call_export_mod(module_of(driver), name, argc, argv, r3_root, r3_stack);
    warp_runtime_leave(prev);
    ksync_spinlock_unlock(&driver->lock);
    return rc;
#endif
}

int wasm_driver_call_unlocked(wasm_driver_t* driver, const char* name, uint32_t argc,
                              uint32_t* argv, int32_t* out_result) {
    if (!driver || !driver->active || !driver->wasm_module)
        return -1;
    uint32_t prev = warp_runtime_enter(driver->owner_pid);
#ifdef WASMOS_WASM_RUNTIME_WARP
    uint64_t r3_root = driver->r3_user_root;
    uint64_t r3_stack = driver->r3_stack_phys;
    if (r3_root) {
        /* pm_app_entry holds preempt_disable() (PREEMPT_GUARD) for ring-0
         * re-entrancy protection, but ring-3 WARP execution must be
         * timer-preemptible.  Drain the guard so:
         *  - ensure_started / mod->start() do not trigger watchdog stalls,
         *  - the ring-3 entry runs with preempt_disable_count=0, and
         *  - the timer can preempt ring-3 code normally.
         * pm_app_entry's paired preempt_enable() is a safe no-op at zero. */
        while (preempt_disable_depth() > 0)
            preempt_enable();
        process_clear_resched();
    }
#else
    uint64_t r3_root = 0;
    uint64_t r3_stack = 0;
#endif
    if (warp_driver_ensure_started(driver, r3_root, r3_stack) != 0) {
        warp_runtime_leave(prev);
        return -1;
    }
    int rc = call_export_mod(module_of(driver), name, argc, argv, r3_root, r3_stack, out_result);
    warp_runtime_leave(prev);
    return rc;
}

} // extern "C"

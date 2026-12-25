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
#include "dylink.h"
#include "hostcall_dl.h"
#include "memory.h"
#include "native_lib_map.h"
#include "physmap.h"
#include "physmem.h"
#include "wasmos_status.h"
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
#include "src/core/common/BinaryModule.hpp"
#include "src/core/common/GlobalSymbol.hpp"
#include "src/core/common/NativeSymbol.hpp"
#include "warp/shim.h"
#include "warp/link.h"

#ifdef WASMOS_WASM_RUNTIME_WARP
extern "C" {
/* from mem_utils_kernel.cpp */
int warp_mem_ring3_map_jit(uint64_t user_root, uint8_t const* jit_ptr, size_t jit_size);
int warp_mem_ring3_map_jit_at(uint64_t user_root, uint8_t const* jit_ptr, size_t jit_size,
                              uint64_t user_base);
int warp_mem_ring3_map_linmem(uint64_t user_root, uint8_t const* linmem_ptr);
int warp_mem_ring3_map_linmem_at(uint64_t user_root, uint8_t const* linmem_ptr,
                                 uint64_t user_linmem_base);
void warp_mem_ring3_release_root(uint64_t user_root);
uint64_t warp_mem_linmem_basedata_length(uint8_t const* linmem_ptr);
}
/* basedataoffsets.hpp supplies BD::FromEnd::jobMemoryDataPtrPtr at compile time
 * without modifying any WARP source. */
#include "src/core/common/basedataoffsets.hpp"
namespace BD = Basedata;

/* Where one instance's code and linear memory are in its ring-3 address space,
 * and where its linear-memory proxy and stack fence are (warp_r3_patch_basedata).
 * A single module, and a link set's main module, use WARP_R3_JIT_BASE, the
 * linear-memory window at WARP_R3_LINMEM_BASE and the proxy at
 * WARP_R3_STACK_BASE; a link-set library uses its member window (warp_ring3.h). */
struct WarpR3Placement {
    uint64_t jit_user_base;
    uint64_t linmem_user_base; /* the instance's linMem as ring 3 sees it */
    uint64_t proxy_user_va;
    uint64_t stack_fence_offset; /* from WARP_R3_STACK_BASE */
};

/* Forward declarations for static ring-3 helpers defined later in this file. */
static void warp_r3_patch_basedata(uint8_t* linmem_kernel_ptr, uint64_t basedataLength,
                                   uint64_t stack_phys, const WarpR3Placement& at,
                                   uint64_t jit_kernel_base, uint64_t jit_size, uint64_t custom_ctx,
                                   uint64_t runtime_ptr);
static int warp_r3_call_export(vb::WasmModule* mod, const char* name, uint32_t argc,
                               const uint32_t* argv, uint64_t user_root, uint64_t stack_phys,
                               uint64_t r3_linmem_base, int32_t* out_result,
                               uint64_t jit_user_base = WARP_R3_JIT_BASE);
static bool warp_r3_take_start(vb::WasmModule* mod, uint64_t jit_user_base, uint64_t* out_va);
static int warp_r3_call_wrapper(const char* what, uint64_t r3_fn_va, uint32_t argc,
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

/* Runs `mod`'s wasm start function in ring 0 under an exception checkpoint, with
 * `user_root` loaded for the call when it is non-zero: the start function's import
 * calls go through DYNAMIC_LINK pointers, which are user VAs of that root. The root
 * that was loaded before is loaded again on every exit, the exception landing
 * included. Returns 0, or WASMOS_ERR_DL_INSTANTIATE when WARP threw (logged).
 *
 * Only warp_link_dl_load runs a start function here: it runs inside the dl_load host
 * call, and a ring-3 call cannot nest in a host call (docs/architecture/
 * 41-dynamic-libraries.md, "dlopen"). Every other start function runs in ring 3
 * (warp_r3_take_start).
 * TODO(#841): a dlopened library's start function is guest code running in ring 0
 * with the stack check disabled (k_stack_fence), so unbounded recursion in it
 * overruns the kernel stack and a CPU exception in it is a kernel fault. */
static int warp_driver_start_module(vb::WasmModule* mod, uint64_t user_root) {
    const uint64_t old_root = paging_get_current_root_table();
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf) != 0) {
        ckpt->active = 0;
        if (user_root) {
            paging_switch_root(old_root);
        }
        klog_write("[warp-driver] exception during start\n");
        return WASMOS_ERR_DL_INSTANTIATE;
    }
    if (user_root) {
        paging_switch_root(user_root);
    }
    mod->start(k_stack_fence);
    if (user_root) {
        paging_switch_root(old_root);
    }
    ckpt->active = 0;
    return 0;
}

/* Readies the driver's single module for ring-3 calls and runs its wasm start
 * function, once per driver: the first WASM page is probed so a ring-3 wrapper does
 * not immediately fault on WARP's own bookkeeping offsets, the linear-memory
 * allocation is published into `user_root`, the basedata is patched for user-space
 * execution, and then the start function runs in ring 3 like an export
 * (warp_r3_take_start, warp_r3_call_wrapper). A trap in it therefore ends as a trap
 * code, or as a CPU exception the process's user-exception handler ends the process
 * for; the kernel stack and page-table root are never the guest's. Runs on the
 * process's thread with no spinlock held, as any ring-3 call does: the start function
 * can block in a host call. Returns 0 when the driver is started,
 * WASMOS_ERR_APP_ENTRY_NOT_STARTED for an inactive driver or one without a ring-3
 * root, and WASMOS_ERR_APP_ENTRY_START_FUNCTION when the linear memory could not be
 * mapped or the start function trapped. */
static int warp_driver_ensure_started(wasm_driver_t* driver, uint64_t user_root,
                                      uint64_t stack_phys) {
    if (!driver || !driver->active || !driver->wasm_module || !user_root) {
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }
    if (driver->started) {
        return 0;
    }
    /* The ring-0 part runs bound to the owner's WARP heap (warp_runtime_enter), as
     * every ring-0 WARP call does; the ring-3 call does not hold the binding. */
    uint32_t prev = warp_runtime_enter(driver->owner_pid);
    vb::WasmModule* mod = module_of(driver);
    vb::Span<uint8_t const> compiled = mod->getCompiledBinary();
    /* Prime the first WASM page so ring-3 wrappers do not immediately trap
     * on the initial 0x1000/0x1004 stacktrace bookkeeping probes. */
    (void)mod->getLinearMemoryRegion(0xFFFFu, 1u);
    uint8_t* linmem = mod->getLinearMemoryRegion(0, 0);
    driver->r3_linmem_base = WARP_R3_LINMEM_BASE + (reinterpret_cast<uint64_t>(linmem) & 0xFFFULL);
    if (warp_mem_ring3_map_linmem(user_root, linmem) != 0) {
        warp_runtime_leave(prev);
        return WASMOS_ERR_APP_ENTRY_START_FUNCTION;
    }
    uint64_t bd_len = warp_mem_linmem_basedata_length(linmem);
    WarpR3Placement at = {WARP_R3_JIT_BASE, driver->r3_linmem_base, WARP_R3_STACK_BASE, 64u};
    warp_r3_patch_basedata(linmem,
                           bd_len,
                           stack_phys,
                           at,
                           reinterpret_cast<uint64_t>(compiled.data()),
                           static_cast<uint64_t>(compiled.size()),
                           reinterpret_cast<uint64_t>(mod->getContext()),
                           reinterpret_cast<uint64_t>(&mod->runtime_));
    uint64_t start_va = 0;
    bool taken = warp_r3_take_start(mod, WARP_R3_JIT_BASE, &start_va);
    warp_runtime_leave(prev);
    if (!taken) {
        klog_write("[warp-driver] start function outside the compiled binary\n");
        return WASMOS_ERR_APP_ENTRY_START_FUNCTION;
    }
    driver->started = 1;
    if (start_va != 0 && warp_r3_call_wrapper("start function",
                                              start_va,
                                              0,
                                              nullptr,
                                              user_root,
                                              stack_phys,
                                              driver->r3_linmem_base,
                                              nullptr) != 0) {
        return WASMOS_ERR_APP_ENTRY_START_FUNCTION;
    }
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
 * call completed, else warp_r3_call_export's code; a ring-0 call that WARP threw out of
 * returns WASMOS_ERR_APP_ENTRY_TRAPPED, which there also covers a name the module
 * exports no function for. On completion `out_result` (optional) receives the export's
 * i32 result. The ring-0 call is typed for one result, so an export without one is
 * refused there (TRAPPED); the ring-3 frame's zeroed results slot reads 0 for it. */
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
        return WASMOS_ERR_APP_ENTRY_TRAPPED;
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

/* Patch the basedata so ring-3 JIT code can reload linMem correctly after
 * any hostcall (LINEAR_MEMORY_BOUNDS_CHECKS=1 caches/restores linMem base
 * around every import call via a double-indirect pointer).
 *
 * A "proxy" pointer is placed in the ring-3 stack at at.proxy_user_va:
 *   proxy = at.linmem_user_base - basedataLength  (user VA of alloc start)
 * Then patch basedata[jobMemoryDataPtrPtr] = at.proxy_user_va (user VA).
 *
 * In ring-3, the JIT wrapper does:
 *   mov r, [RSI - BD::FromEnd::jobMemoryDataPtrPtr]  → loads the proxy's VA
 *   mov r, [r]                                        → loads alloc-start user VA
 *   add r, basedataLength                             → gets the linMem user VA
 *
 * The stack fence is at.stack_fence_offset above WARP_R3_STACK_BASE, above the
 * call frame and every proxy, and the native stack fence one page above it. */
static void warp_r3_patch_basedata(uint8_t* linmem_kernel_ptr, uint64_t basedataLength,
                                   uint64_t stack_phys, const WarpR3Placement& at,
                                   uint64_t jit_kernel_base, uint64_t jit_size, uint64_t custom_ctx,
                                   uint64_t runtime_ptr) {
    if (!linmem_kernel_ptr || basedataLength == 0)
        return;

    uint64_t jit_user_base = at.jit_user_base;
    auto patch_jit_va = [jit_kernel_base, jit_size, jit_user_base](uint64_t* slot) {
        if (!slot || !*slot)
            return;
        uint64_t v = *slot;
        if (v < jit_kernel_base || v >= jit_kernel_base + jit_size)
            return;
        *slot = jit_user_base + (v - jit_kernel_base);
    };

    /* Write alloc-start user VA into the proxy slot (in the ring-3 stack's
     * first page, through the kernel alias). */
    uint64_t* proxy_kernel = reinterpret_cast<uint64_t*>(
        static_cast<uint8_t*>(phys_to_virt(stack_phys)) + (at.proxy_user_va - WARP_R3_STACK_BASE));
    *proxy_kernel = at.linmem_user_base - basedataLength;

    /* Patch the basedata jobMemoryDataPtrPtr field to point to the proxy. */
    uint64_t* bd_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::jobMemoryDataPtrPtr));
    *bd_field = at.proxy_user_va;

    /* Patch the memory helper pointer to a ring-3 syscall trampoline.
     * The kernel currently handles only in-bounds requests here; growth that
     * would require remapping remains a deferred ring-3 gap. */
    uint64_t* mh_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::memoryHelperPtr));
    *mh_field = static_cast<uint64_t>(WARP_R3_MEMHELPER_TRAMPOLINE);

    /* ACTIVE_STACK_OVERFLOW_CHECK compares RSP against basedata.stackFence and
     * traps when RSP falls below it: the fence lies inside the ring-3 stack, so
     * a ring-3 call that recurses without bound, the start function's included,
     * ends in a trap code rather than below the stack. */
    uint64_t* sf_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::stackFence));
    *sf_field = static_cast<uint64_t>(WARP_R3_STACK_BASE + at.stack_fence_offset);

    uint64_t* nsf_field = reinterpret_cast<uint64_t*>(
        linmem_kernel_ptr - static_cast<ptrdiff_t>(BD::FromEnd::nativeStackFence));
    *nsf_field = static_cast<uint64_t>(WARP_R3_STACK_BASE + at.stack_fence_offset + 4096ULL);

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
 * user JIT window at `jit_user_base` by its offset within the compiled binary.  Returns 0
 * when the lookup threw or the resolved address lies outside the compiled binary — which
 * is the check that keeps a bad export from being turned into an arbitrary user VA. */
static uint64_t warp_r3_resolve_export(vb::WasmModule* mod, const char* name,
                                       uint64_t jit_user_base) {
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
    return jit_user_base + offset;
}

/* Ring-3 user VA of the JIT wrapper of `mod`'s wasm start function, rebased into the
 * user JIT window at `jit_user_base` as warp_r3_resolve_export rebases an export's.
 * WARP compiles the start function with an export wrapper of its own
 * (Frontend::serializeStartFunctionSection) and records it at
 * Runtime::queuedStartFncOffset_; WasmModule::start would call it in ring 0, so the
 * kernel never calls that and runs the wrapper in ring 3 instead (warp_r3_call_wrapper).
 * Marks the runtime started either way: WARP resolves an export only once its start
 * function has run or been taken (Runtime::checkIsReady), and the export lookups that
 * prepare the ring-3 call come before the call itself. Writes 0 for a module without a
 * start function, or whose start function was already taken, and returns true; returns
 * false when the wrapper lies outside the compiled binary. */
static bool warp_r3_take_start(vb::WasmModule* mod, uint64_t jit_user_base, uint64_t* out_va) {
    constexpr uint32_t k_no_start = 0xFFFFFFFFu;  /* Runtime.hpp, queuedStartFncOffset_ */
    constexpr uint32_t k_start_ran = 0xFFFFFFFEu; /* the same field, after start() */
    uint32_t offset = mod->runtime_.queuedStartFncOffset_;
    mod->runtime_.queuedStartFncOffset_ = k_start_ran;
    *out_va = 0;
    if (offset == k_no_start || offset == k_start_ran) {
        return true;
    }
    vb::FunctionInfo info(mod->runtime_.getBinaryModulePtr(), offset);
    uint8_t const* kernel_fn = info.fncPtr();
    vb::Span<uint8_t const> compiled = mod->getCompiledBinary();
    if (kernel_fn < compiled.data() || kernel_fn >= compiled.data() + compiled.size()) {
        return false;
    }
    *out_va = jit_user_base + static_cast<uint64_t>(kernel_fn - compiled.data());
    return true;
}

/* Invoke WASM export 'name' in ring 3 (warp_r3_call_wrapper).  Returns 0 when the call
 * completed, WASMOS_ERR_APP_ENTRY_NO_EXPORT when the module exports no function `name`,
 * and WASMOS_ERR_APP_ENTRY_TRAPPED when the guest trapped (logged). */
static int warp_r3_call_export(vb::WasmModule* mod, const char* name, uint32_t argc,
                               const uint32_t* argv, uint64_t user_root, uint64_t stack_phys,
                               uint64_t r3_linmem_base, int32_t* out_result,
                               uint64_t jit_user_base) {
    uint64_t r3_fn_va = warp_r3_resolve_export(mod, name, jit_user_base);
    if (r3_fn_va == 0) {
        klog_write("[warp-r3] failed to resolve export\n");
        return WASMOS_ERR_APP_ENTRY_NO_EXPORT;
    }
    return warp_r3_call_wrapper(
        name, r3_fn_va, argc, argv, user_root, stack_phys, r3_linmem_base, out_result);
}

/* Call the JIT wrapper at user VA `r3_fn_va` (an export's or the start function's;
 * `what` names it in the trap log) in ring 3, blocking the kernel thread until the
 * WARP_RETURN syscall fires.  Returns 0 when the call completed and
 * WASMOS_ERR_APP_ENTRY_TRAPPED when the guest trapped (logged).  A CPU exception in
 * the guest ends the process in the architecture's user-exception handler and does not
 * return here.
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
static int warp_r3_call_wrapper(const char* what, uint64_t r3_fn_va, uint32_t argc,
                                const uint32_t* argv, uint64_t user_root, uint64_t stack_phys,
                                uint64_t r3_linmem_base, int32_t* out_result) {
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
    uint8_t* kstack = static_cast<uint8_t*>(phys_to_virt(stack_phys));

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
    process_note_user_mode(t->owner_pid);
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
            "[warp] trap in %s: %s (code %u)\n", what, trap.what(), static_cast<unsigned>(tc));
        return WASMOS_ERR_APP_ENTRY_TRAPPED;
    }

    /* Ring-3 exceptions enter below this frame, on every CPU the call runs on
     * (thread_t.warp_r3_entry_sp): the entry installs it on the CPU that
     * enters ring 3, with interrupts masked (arch_user_enter_regs), and the
     * dispatch sets it on any CPU the thread resumes on. */
    t->warp_r3_entry_sp = arch_read_sp();
    call.kernel_entry_sp = static_cast<uint64_t>(t->warp_r3_entry_sp - 16u);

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
 * root and the instance's proxy slot is rewritten, because that slot is what the JIT's
 * bounds-check reload dereferences.  The instance is the one whose linear-memory window
 * holds `original_linmem_user_va`: the single module, or a link set's main module, at
 * WARP_R3_LINMEM_BASE with its proxy at WARP_R3_STACK_BASE; link-set library k in its
 * member window with its proxy among WARP_R3_FRAME_MEMBER_PROXIES (warp_ring3.h).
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

    uint64_t window = WARP_R3_LINMEM_BASE;
    uint64_t proxy = WARP_R3_STACK_BASE;
    if (original_linmem_user_va >= WARP_R3_MEMBER_BASE) {
        uint64_t k = (original_linmem_user_va - WARP_R3_MEMBER_BASE) / WARP_R3_MEMBER_STRIDE + 1u;
        if (k > WARP_R3_MEMBER_MAX) {
            return 0;
        }
        window = WARP_R3_MEMBER_LINMEM_BASE(k);
        proxy = WARP_R3_STACK_BASE + WARP_R3_FRAME_MEMBER_PROXIES + 8u * (k - 1u);
    }
    uint8_t* new_linmem_kernel = new_memory_base + basedata_len;
    uint64_t user_root = paging_get_current_root_table();
    if (warp_mem_ring3_map_linmem_at(user_root, new_linmem_kernel, window) != 0) {
        return 0;
    }

    uint64_t new_linmem_user_va =
        window + (reinterpret_cast<uint64_t>(new_linmem_kernel) & 0xFFFULL);
    uint64_t new_memory_base_user_va = new_linmem_user_va - static_cast<uint64_t>(basedata_len);
    *reinterpret_cast<uint64_t*>(proxy) = new_memory_base_user_va;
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
 * physmap block for the app's lifetime. */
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

#ifdef WASMOS_WASM_RUNTIME_WARP
// ---------------------------------------------------------------------------
// dylink.0 link sets (docs/architecture/41-dynamic-libraries.md)
// ---------------------------------------------------------------------------

namespace {

/* The shadow stack of a library that imports __stack_pointer (doc 41, "Library
 * Packages": the default a library's manifest does not override). */
constexpr uint32_t kLibraryStackBytes = 64u * 1024u;

static_assert(__builtin_strcmp(DYLINK_NATIVE_MODULE, WASMOS_NLIB_IMPORT_MODULE) == 0,
              "dylink.h and wasmos_native_lib.h name one native import module");
static_assert(WASMOS_NLIB_MAX_FIBERS * (WASMOS_NLIB_MAX_FIBER_STACK + 4096ull) <=
                  WARP_R3_FIBER_STRIDE,
              "a library's fiber stacks fit its part of the fiber region");
static_assert(WARP_R3_FIBER_MEMBER_BASE(WARP_R3_MEMBER_MAX + 1u) <= WARP_R3_STUBS_BASE &&
                  WARP_R3_FIBER_BASE >= WARP_R3_STACK_TOP,
              "the fiber region lies between the ring-3 stack and the call stubs");
static_assert(WARP_R3_MEMBER_NATIVE_OFFSET + WASMOS_NLIB_MAX_IMAGE <= WARP_R3_MEMBER_LINMEM_OFFSET,
              "a native payload ends below its member's linear-memory window");

/* One module of a link set: its instance, where ring 3 sees it, and the symbols
 * its imports were compiled against. `names` holds the NUL-terminated import
 * names and signatures the symbols point at. */
struct WarpLinkMember {
    const uint8_t* bytes;
    uint32_t size;
    dylink_module_t module;
    vb::WasmModule* mod;
    WarpR3Placement at;
    /* The user VA of the wrapper of the module's start function, which
     * warp_link_set_start runs in ring 3 (warp_r3_take_start); 0 for none. */
    uint64_t start_va;
    vb::NativeSymbol* functions; /* the cross-instance bindings, then the host calls */
    uint32_t function_count;
    vb::GlobalSymbol* globals; /* raw storage, global_count constructed */
    uint32_t global_count;
    char* names;
    uint32_t names_used;
    uint32_t names_cap;
    /* Whether the member's AOT binary cannot serve this link set (warp_aot
     * compiled every import the host-call table names as that host call, and
     * every other function import as a late-bound import bound at load): an
     * import the host-call table names binds to another member, or a weak
     * function import stays unresolved. */
    bool aot_unusable;
    /* The link set's canonical signature id of each of the module's types
     * (warp_link_canonical_sig), type_count of them. */
    uint32_t* sig_ids;
    /* A library loaded by dl_load: the package pages it was copied into, which
     * `bytes` points into and the link set owns, and the soname it was loaded
     * as, which plan[k].soname points at. Empty for a member loaded at spawn,
     * whose package the process manager owns. */
    uint64_t package_phys;
    uint64_t package_pages;
    char soname[65];
    /* A native-backed library (wasmos_native_lib.h): its native payload's
     * image, loaded for WARP_R3_MEMBER_NATIVE_BASE(k), the facade's view of
     * it, and the frames of its fiber stacks, one run of fiber_pages pages.
     * native.phys is 0 for every other member. */
    native_lib_mapping_t native;
    native_lib_bridge_t bridge;
    uint64_t fiber_phys;
    uint64_t fiber_pages;
};

/* Pages the kernel maps into a link set's ring-3 root one after the other from
 * a fixed virtual address (the call stubs, the funcref table), each allocated
 * on its own so the run grows in place: page i is phys[i]. */
struct WarpLinkPages {
    uint64_t* phys;
    uint32_t count;
    uint32_t cap;
};

/* One call stub, at WARP_R3_STUBS_BASE + index * WARP_R3_CALL_STUB_BYTES. With
 * native_fn 0, a cross-instance stub (arch_warp_r3_write_call_stub): the
 * export `name` of member `target`. Otherwise a native stub
 * (arch_warp_r3_write_native_stub): the function at user address native_fn of
 * member `target`'s native payload, which that member's own facade calls. */
struct WarpLinkStub {
    uint32_t target;
    const char* name;
    uint64_t native_fn;
};

/* A GOT.func entry's table slot: export `name` (function `index`) of member
 * `member`, in table slot `slot` (doc 41, "Table Layout"). One slot per
 * function, however many modules or dl_sym lookups take its address. `owned`
 * is the copy of the name a dl_sym lookup made, which the link set frees, or
 * nullptr for a name in a member's name storage. */
struct WarpLinkGot {
    uint32_t member;
    uint32_t index;
    const char* name;
    uint32_t slot;
    char* owned;
};

/* A loaded link set, owned by its wasm_driver_t (link_set). members[0] is the
 * main module, whose instance is also the driver's wasm_module; the others are
 * the libraries in load order, member k in member window k. `ready` counts the
 * members whose instance is initialised, in load order, which is what
 * warp_link_set_pages may read. `members` and `plan` have room for every
 * member window (WARP_R3_MEMBER_MAX libraries), so dl_load appends without
 * moving them; the link set changes only on its process's own thread, at spawn
 * and in that process's dl_load and dl_sym host calls.
 *
 * The call stubs and the funcref table grow with dl_load and dl_sym: `stubs`
 * and `got` have room for stub_cap and got_cap entries, `stub_pages` and
 * `table_pages` are mapped from WARP_R3_STUBS_BASE and WARP_R3_TABLE_BASE.
 * table_size is the table's entry count, the LinkSetTable::entryCount every
 * call_indirect bounds its index by. `sigs` holds the link set's canonical
 * signatures, sig_count of them (warp_link_canonical_sig). heap_base and
 * heap_end are the values bound to GOT.mem.__heap_base and __heap_end. */
struct WarpLinkSet {
    uint32_t count;
    WarpLinkMember* members;
    dylink_member_t* plan;
    uint32_t* order;
    uint32_t ready;
    WarpLinkStub* stubs;
    uint32_t stub_count;
    uint32_t stub_cap;
    WarpLinkPages stub_pages;
    WarpLinkGot* got;
    uint32_t got_count;
    uint32_t got_cap;
    uint32_t table_size;
    WarpLinkPages table_pages;
    dylink_str_t* sigs;
    uint32_t sig_count;
    uint32_t sig_cap;
    uint32_t heap_base;
    uint32_t heap_end;
};

/* Grows `pages` to `want` pages, each zeroed and mapped with `flags` at
 * va_base + i * 4096 in `user_root`. Returns 0, or -1 with the pages it did
 * map kept (internal helper; callers report WASMOS_ERR_DL_LAYOUT). */
int warp_link_pages_grow(WarpLinkPages& pages, uint32_t want, uint64_t user_root, uint64_t va_base,
                         uint32_t flags) {
    if (want <= pages.count) {
        return 0;
    }
    if (want > pages.cap) {
        uint32_t cap = pages.cap ? pages.cap : 4u;
        while (cap < want) {
            cap *= 2u;
        }
        auto* phys = new uint64_t[cap]();
        for (uint32_t i = 0; i < pages.count; ++i) {
            phys[i] = pages.phys[i];
        }
        delete[] pages.phys;
        pages.phys = phys;
        pages.cap = cap;
    }
    while (pages.count < want) {
        uint64_t p = pfa_alloc_pages_above(1u, WARP_JIT_PHYS_MIN);
        if (p == 0u) {
            return -1;
        }
        __builtin_memset(phys_to_virt(p), 0, 4096u);
        if (paging_map_4k_in_root(
                user_root, va_base + static_cast<uint64_t>(pages.count) * 4096u, p, flags) != 0) {
            pfa_free_pages(p, 1u);
            return -1;
        }
        pages.phys[pages.count++] = p;
    }
    return 0;
}

/* The kernel address of byte `offset` of the run; the page must exist. */
uint8_t* warp_link_pages_at(const WarpLinkPages& pages, uint64_t offset) {
    return static_cast<uint8_t*>(phys_to_virt(pages.phys[offset / 4096u])) + offset % 4096u;
}

void warp_link_pages_free(WarpLinkPages& pages) {
    for (uint32_t i = 0; i < pages.count; ++i) {
        pfa_free_pages(pages.phys[i], 1u);
    }
    delete[] pages.phys;
    pages = {};
}

/* Room for `want` entries in the array `items` holding `count` of `cap`. */
template <typename T>
void warp_link_reserve(T*& items, uint32_t count, uint32_t& cap, uint32_t want) {
    if (want <= cap) {
        return;
    }
    uint32_t grown = cap ? cap * 2u : 8u;
    grown = grown < want ? want : grown;
    T* next = new T[grown]();
    for (uint32_t i = 0; i < count; ++i) {
        next[i] = items[i];
    }
    delete[] items;
    items = next;
    cap = grown;
}

/* The link set's memory size in pages: the largest of its instances' own sizes
 * (WasmModule::setSharedLinearMemory), so every instance is bounded by the one
 * memory they share. The main module's own size is the one memory.size and
 * memory.grow use (warp_link_memory_bind); before the binding, and for a
 * library afterwards, an own size is the module's initial size. */
uint32_t warp_link_set_pages(void* ctx) {
    auto* ls = static_cast<WarpLinkSet*>(ctx);
    uint32_t pages = 0;
    for (uint32_t i = 0; i < ls->ready; ++i) {
        uint32_t own = ls->members[i].mod->getLinearMemorySizeInPages();
        pages = own > pages ? own : pages;
    }
    return pages;
}

/* A copy of `len` bytes at `src` in the member's name storage, NUL-terminated;
 * nullptr when the storage is full (warp_link_bind sizes it beforehand). */
const char* warp_link_keep(WarpLinkMember& m, const uint8_t* src, uint32_t len) {
    if (m.names_used + len + 1u > m.names_cap) {
        return nullptr;
    }
    char* out = m.names + m.names_used;
    __builtin_memcpy(out, src, len);
    out[len] = '\0';
    m.names_used += len + 1u;
    return out;
}

/* WARP's signature string ("(ii)i", vb::SignatureType) for the function type
 * encoding `type` (dylink_type_signature), into the member's name storage;
 * nullptr for a value type WARP has no letter for, a vector of 128 or more
 * entries, or full storage. */
const char* warp_link_signature(WarpLinkMember& m, dylink_str_t type) {
    uint8_t sig[260];
    uint32_t n = 0;
    uint32_t i = 0;
    sig[n++] = '(';
    for (int vec = 0; vec < 2; ++vec) {
        if (i >= type.len || type.bytes[i] >= 0x80u || type.bytes[i] + i + 1u > type.len) {
            return nullptr;
        }
        uint32_t count = type.bytes[i++];
        for (uint32_t k = 0; k < count; ++k) {
            switch (type.bytes[i++]) {
            case 0x7F:
                sig[n++] = 'i';
                break;
            case 0x7E:
                sig[n++] = 'I';
                break;
            case 0x7D:
                sig[n++] = 'f';
                break;
            case 0x7C:
                sig[n++] = 'F';
                break;
            default:
                return nullptr;
            }
        }
        if (vec == 0) {
            sig[n++] = ')';
        }
    }
    return warp_link_keep(m, sig, n);
}

/* The member's name for the log, into `who`: the main module's package name
 * for member 0, else its soname; "?" when it does not fit. */
void warp_link_member_name(const wasm_driver_manifest_t* manifest, uint32_t member, char* who,
                           uint32_t who_size) {
    const uint8_t* name = member == 0u ? reinterpret_cast<const uint8_t*>(manifest->name)
                                       : manifest->libraries[member - 1u].soname;
    uint32_t len = member == 0u ? (manifest->name ? __builtin_strlen(manifest->name) : 0u)
                                : manifest->libraries[member - 1u].soname_len;
    if (!name || str_copy_bytes(who, who_size, name, len) != 0) {
        str_copy(who, who_size, "?");
    }
}

/* Logs a link-set load failure: the member, what failed, and the packed code. */
void warp_link_log(const wasm_driver_manifest_t* manifest, uint32_t member, const char* what,
                   int32_t code) {
    char who[64];
    warp_link_member_name(manifest, member, who, sizeof(who));
    klog_printf("[warp-driver] link set %s: %s: %s\n",
                who,
                what,
                wasmos_strerror(static_cast<wasmos_error_code_t>(code)));
}

/* Binds every import of member `index` (doc 41, "Symbol Resolution" and "The
 * Link-Set Profile"): the memory and the table by the link set's sizes
 * (`memory_pages`, `table_size`), the link-set globals and GOT entries by
 * value, a function of another member through a call stub, a host call
 * through the ring-3 host-call table. A GOT.func entry for a function no
 * earlier entry names takes table slot *next_slot, which advances. An
 * unresolved weak function is left unlinked, so calling it traps. The member
 * is the last of ls->count; ls->stubs and ls->got have room for its function
 * and GOT.func imports. Returns 0 or a WASMOS_ERR_DL_* code. */
int32_t warp_link_bind(WarpLinkSet* ls, uint32_t index, uint32_t memory_pages, uint32_t table_size,
                       uint32_t* next_slot) {
    WarpLinkMember& m = ls->members[index];
    vb::Span<vb::NativeSymbol const> host = warp_wasmos_symbols_ring3();
    dylink_iter_t it;
    dylink_import_t imp;

    /* Sizes: every import's two names and, for a function, its signature
     * (at most its type encoding plus the two parentheses). */
    uint32_t names = 0;
    uint32_t imports = 0;
    __builtin_memset(&it, 0, sizeof(it));
    while (dylink_import_next(&m.module, &it, &imp)) {
        dylink_str_t type = {nullptr, 0};
        names += imp.module.len + imp.name.len + 2u;
        if (imp.kind == DYLINK_KIND_FUNC &&
            dylink_type_signature(&m.module, imp.type_index, &type)) {
            names += type.len + 3u;
        }
        ++imports;
    }
    m.names = new char[names + 1u];
    m.names_cap = names + 1u;
    m.functions = new vb::NativeSymbol[imports + host.size()];
    m.globals =
        static_cast<vb::GlobalSymbol*>(::operator new(sizeof(vb::GlobalSymbol) * (imports + 1u)));

    __builtin_memset(&it, 0, sizeof(it));
    while (dylink_import_next(&m.module, &it, &imp)) {
        dylink_binding_t b;
        int32_t rc = dylink_resolve(ls->plan,
                                    ls->count,
                                    index,
                                    &imp,
                                    ls->heap_base,
                                    ls->heap_end,
                                    wasm_driver_import_known,
                                    &b);
        if (rc != 0) {
            return rc;
        }
        if (b.kind == DYLINK_BIND_HOST) {
            continue;
        }
        if (b.kind == DYLINK_BIND_NATIVE) {
            /* A function of the member's own native payload: bound, like a
             * cross-instance call, as a V2 import to a stub, which an AOT
             * binary leaves late-bound as it does any import the host-call
             * table does not name (warp_aot --link-set-member). */
            dylink_str_t type;
            const char* module = warp_link_keep(m, imp.module.bytes, imp.module.len);
            const char* name = warp_link_keep(m, imp.name.bytes, imp.name.len);
            const char* sig = dylink_type_signature(&m.module, imp.type_index, &type)
                                  ? warp_link_signature(m, type)
                                  : nullptr;
            uint64_t stub_va = WARP_R3_STUBS_BASE +
                               static_cast<uint64_t>(ls->stub_count) * WARP_R3_CALL_STUB_BYTES;
            uint64_t fn = 0;
            if (m.native.phys == 0u) {
                return WASMOS_ERR_DL_NATIVE_ABSENT;
            }
            if (!module || !name || !sig) {
                return WASMOS_ERR_DL_SIGNATURE;
            }
            if (stub_va + WARP_R3_CALL_STUB_BYTES > WARP_R3_STUBS_LIMIT) {
                return WASMOS_ERR_DL_LAYOUT;
            }
            rc = native_lib_find_export(&m.bridge,
                                        native_lib_bytes(&m.native),
                                        m.native.base,
                                        name,
                                        imp.name.len,
                                        sig,
                                        static_cast<uint32_t>(__builtin_strlen(sig)),
                                        &fn);
            if (rc != 0) {
                return rc;
            }
            ls->stubs[ls->stub_count] = {index, name, fn};
            ls->stub_count++;
            vb::NativeSymbol& sym = m.functions[m.function_count++];
            sym.linkage = vb::NativeSymbol::Linkage::DYNAMIC;
            sym.moduleName = module;
            sym.symbol = name;
            sym.signature = sig;
            sym.ptr = reinterpret_cast<void const*>(stub_va);
            sym.importVersion = vb::NativeSymbol::ImportFnVersion::V2;
            continue;
        }
        if (b.kind == DYLINK_BIND_VALUE && imp.kind == DYLINK_KIND_FUNC) {
            m.aot_unusable = true; /* an unresolved weak function: unlinked, so calling it traps */
            continue;
        }
        if (b.kind == DYLINK_BIND_FUNC &&
            wasm_driver_import_known(
                imp.module.bytes, imp.module.len, imp.name.bytes, imp.name.len)) {
            m.aot_unusable = true; /* a host-call name another member defines */
        }
        const char* module = warp_link_keep(m, imp.module.bytes, imp.module.len);
        const char* name = warp_link_keep(m, imp.name.bytes, imp.name.len);
        if (!module || !name) {
            return WASMOS_ERR_DL_BAD_FORMAT;
        }
        if (b.got_func) {
            /* The function's table slot, filled by warp_link_table_build. */
            uint32_t g = 0;
            while (g < ls->got_count &&
                   (ls->got[g].member != b.member || ls->got[g].index != b.index)) {
                ++g;
            }
            if (g == ls->got_count) {
                ls->got[g] = {b.member, b.index, name, (*next_slot)++, nullptr};
                ++ls->got_count;
            }
            b.value = static_cast<int32_t>(ls->got[g].slot);
        }
        switch (b.kind) {
        case DYLINK_BIND_LINK_MEMORY:
            new (&m.globals[m.global_count++])
                vb::GlobalSymbol(vb::GlobalSymbol::fromUInt32(module, name, memory_pages));
            break;
        case DYLINK_BIND_LINK_TABLE:
            new (&m.globals[m.global_count++])
                vb::GlobalSymbol(vb::GlobalSymbol::fromUInt32(module, name, table_size));
            break;
        case DYLINK_BIND_VALUE:
            new (&m.globals[m.global_count++])
                vb::GlobalSymbol(vb::GlobalSymbol::fromInt32(module, name, b.value));
            break;
        case DYLINK_BIND_FUNC: {
            dylink_str_t type;
            const char* sig = dylink_type_signature(&m.module, imp.type_index, &type)
                                  ? warp_link_signature(m, type)
                                  : nullptr;
            uint64_t stub_va = WARP_R3_STUBS_BASE +
                               static_cast<uint64_t>(ls->stub_count) * WARP_R3_CALL_STUB_BYTES;
            if (!sig) {
                return WASMOS_ERR_DL_SIGNATURE;
            }
            if (stub_va + WARP_R3_CALL_STUB_BYTES > WARP_R3_STUBS_LIMIT) {
                return WASMOS_ERR_DL_LAYOUT;
            }
            ls->stubs[ls->stub_count] = {b.member, name, 0u};
            ls->stub_count++;
            vb::NativeSymbol& sym = m.functions[m.function_count++];
            sym.linkage = vb::NativeSymbol::Linkage::DYNAMIC;
            sym.moduleName = module;
            sym.symbol = name;
            sym.signature = sig;
            sym.ptr = reinterpret_cast<void const*>(stub_va);
            sym.importVersion = vb::NativeSymbol::ImportFnVersion::V2;
            break;
        }
        default:
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
    }
    /* The host calls after the bindings: a symbol the link set defines takes
     * precedence over the host call of the same name (doc 41, "Symbol
     * Resolution"). */
    for (uint32_t i = 0; i < host.size(); ++i) {
        m.functions[m.function_count++] = host[i];
    }
    return 0;
}

/* Frees the frames of member `m`'s native payload and fiber stacks. The
 * link set's root no longer runs: it is being destroyed, or the member never
 * was mapped. */
void warp_link_native_release(WarpLinkMember& m) {
    native_lib_release(&m.native);
    if (m.fiber_phys != 0u) {
        pfa_free_pages(m.fiber_phys, m.fiber_pages);
    }
    m.fiber_phys = 0;
    m.fiber_pages = 0;
}

/* Loads the native payload `bytes` (`size` bytes; nullptr for a library that
 * has none this kernel runs) of library member `k` for its place in the
 * member window, WARP_R3_MEMBER_NATIVE_BASE(k), and reads its descriptor
 * (wasmos_native_lib.h). Nothing is mapped. Returns 0 or a WASMOS_ERR_DL_*
 * code with nothing kept. */
int32_t warp_link_native_place(WarpLinkMember& m, uint32_t k, const uint8_t* bytes, uint32_t size) {
    if (!bytes || size == 0u) {
        return 0;
    }
    int32_t rc =
        native_lib_place(bytes, size, ARCH_ELF_MACHINE, WARP_R3_MEMBER_NATIVE_BASE(k), &m.native);
    if (rc == 0) {
        rc = native_lib_bridge(
            &m.native.image, native_lib_bytes(&m.native), m.native.base, &m.bridge);
    }
    if (rc == 0 && native_lib_fiber_region(&m.bridge) > WARP_R3_FIBER_STRIDE) {
        rc = WASMOS_ERR_DL_LAYOUT;
    }
    if (rc != 0) {
        native_lib_release(&m.native);
    }
    return rc;
}

/* Maps member `k`'s native payload and its fiber stacks into `user_root`:
 * the image with its segments' permissions at WARP_R3_MEMBER_NATIVE_BASE(k),
 * and bridge.fiber_count stacks, zeroed, RW-, from
 * WARP_R3_FIBER_MEMBER_BASE(k), each above a page left unmapped; the
 * descriptor learns where (wasmos_nlib_descriptor_t.fiber_base). A member
 * without a payload maps nothing. `jit_size` is the member's compiled code,
 * which lies below the payload in the member window. Returns 0 or
 * WASMOS_ERR_DL_LAYOUT. */
int32_t warp_link_native_map(WarpLinkMember& m, uint32_t k, uint64_t user_root, uint64_t jit_size) {
    if (m.native.phys == 0u) {
        return 0;
    }
    if (jit_size > WARP_R3_MEMBER_NATIVE_OFFSET) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    const uint64_t stack_pages = m.bridge.fiber_stack_bytes / 4096u;
    m.fiber_pages = stack_pages * m.bridge.fiber_count;
    m.fiber_phys = pfa_alloc_pages_above(m.fiber_pages, WARP_JIT_PHYS_MIN);
    if (m.fiber_phys == 0u) {
        m.fiber_pages = 0;
        return WASMOS_ERR_DL_LAYOUT;
    }
    __builtin_memset(phys_to_virt(m.fiber_phys), 0, m.fiber_pages * 4096u);
    const uint64_t base = WARP_R3_FIBER_MEMBER_BASE(k);
    for (uint64_t f = 0; f < m.bridge.fiber_count; ++f) {
        for (uint64_t p = 0; p < stack_pages; ++p) {
            uint64_t va = base + f * (m.bridge.fiber_stack_bytes + 4096u) + 4096u + p * 4096u;
            uint64_t phys = m.fiber_phys + (f * stack_pages + p) * 4096u;
            if (paging_map_4k_in_root(user_root,
                                      va,
                                      phys,
                                      MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                          MEM_REGION_FLAG_USER) != 0) {
                return WASMOS_ERR_DL_LAYOUT;
            }
        }
    }
    native_lib_set_fiber_base(&m.bridge, native_lib_bytes(&m.native), base);
    return native_lib_map(&m.native, user_root);
}

/* Releases a link set: the library instances in reverse load order (each frees
 * its member slot), then the stubs and the bookkeeping. The main module's
 * instance is the driver's and is deleted by wasm_driver_stop after this. Runs
 * with the owner's runtime entered. */
void warp_link_set_free(WarpLinkSet* ls) {
    if (!ls) {
        return;
    }
    for (uint32_t i = ls->count; i-- > 1u;) {
        WarpLinkMember& m = ls->members[i];
        warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
        ckpt->active = 1;
        if (warp_setjmp(ckpt->jbuf) == 0) {
            delete m.mod;
        }
        ckpt->active = 0;
        m.mod = nullptr;
    }
    for (uint32_t i = 0; i < ls->count; ++i) {
        WarpLinkMember& m = ls->members[i];
        ::operator delete(m.globals);
        delete[] m.functions;
        delete[] m.names;
        delete[] m.sig_ids;
        if (m.package_phys != 0u) {
            pfa_free_pages(m.package_phys, m.package_pages);
        }
        warp_link_native_release(m);
    }
    for (uint32_t g = 0; g < ls->got_count; ++g) {
        delete[] ls->got[g].owned;
    }
    warp_link_pages_free(ls->stub_pages);
    warp_link_pages_free(ls->table_pages);
    delete[] ls->sigs;
    delete[] ls->got;
    delete[] ls->stubs;
    delete[] ls->order;
    delete[] ls->plan;
    delete[] ls->members;
    delete ls;
}

/* Why a package's AOT binary is not handed to the runtime
 * (wasmos_app_aot_select's WASMOS_APP_AOT_* status), nullptr when it is or
 * the package carries none. */
const char* warp_aot_skip_reason(uint32_t status) {
    switch (status) {
    case WASMOS_APP_AOT_OTHER_ARCH:
        return "no AOT binary for this architecture";
    case WASMOS_APP_AOT_UNTRUSTED:
        return "AOT binary of a package not signed by a trusted key";
    case WASMOS_APP_AOT_STALE_ABI:
        return "AOT binary compiled against another host-call table";
    default:
        return nullptr;
    }
}

/* The basedata length of member AOT binary `bytes` (package storage, any
 * alignment; BinaryModule reads it in place only when aligned, so through an
 * aligned copy), or 0 when the binary cannot serve a link set: another WARP
 * binary layout (BinaryModule::init refuses it) or a binary not compiled as a
 * link-set member (warp_aot --link-set-member). Runs with the owner's runtime
 * entered and no WARP checkpoint armed. */
uint32_t warp_link_aot_basedata(const uint8_t* bytes, uint32_t size) {
    auto* raw = new uint8_t[size + 16u];
    auto* copy =
        reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(raw) + 15u) & ~uintptr_t{15u});
    __builtin_memcpy(copy, bytes, size);
    uint32_t basedata = 0;
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf) == 0) {
        vb::BinaryModule binary;
        binary.init(vb::Span<uint8_t const>(copy, size));
        if (binary.isLinkSetMember()) {
            basedata =
                Basedata::length(binary.getLinkDataLength(), binary.getStacktraceEntryCount());
        }
    }
    ckpt->active = 0;
    delete[] raw;
    return basedata;
}

/* Instantiates member `i` of the link set over a linear-memory window onto
 * its one memory (doc 41, "WARP: One Instance per Module"): from its AOT
 * binary `aot` (`aot_size` bytes, chosen with status `aot_status` for its own
 * package's trust and this kernel's architecture and host-call table,
 * wasmos_app_aot_select) when that binary serves this link set, else compiled
 * here. The main module's block is the memory (warp_linmem_link_set_hint,
 * member 0); a library's block is a member slot whose linear-memory pages are
 * the main block's frames. The block move the hints arm happens at the
 * instance's first growth -- inside initialisation for a module with data,
 * which a library's member slot needs before its data is written -- and at
 * the probe after it otherwise. `who` names the member in the log. Returns 0
 * with m.mod set, or WASMOS_ERR_DL_INSTANTIATE (logged) with nothing of the
 * instance left. Runs with the owner's runtime entered; a WARP exception is
 * caught here. */
int32_t warp_link_instantiate(WarpLinkSet* ls, uint32_t i, const uint8_t* aot, uint32_t aot_size,
                              uint32_t aot_status, const char* who, uint32_t pid,
                              uint32_t heap_size, void* warp_ctx) {
    WarpLinkMember& m = ls->members[i];
    const char* why = WASMOS_WARP_RUNTIME_LOAD_AOT ? warp_aot_skip_reason(aot_status) : nullptr;
    if (why) {
        klog_printf("[warp-driver] link set: %s, compiling %s at load\n", why, who);
    }
    uint32_t aot_basedata = 0;
    if (aot && aot_size > 0u) {
        aot_basedata = m.aot_unusable ? 0u : warp_link_aot_basedata(aot, aot_size);
        klog_printf(aot_basedata ? "[warp-driver] link set: using AOT binary for %s\n"
                                 : "[warp-driver] link set: %s compiled at load, its AOT "
                                   "binary does not serve this link set\n",
                    who);
    }
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf)) {
        ckpt->active = 0;
        /* The WARP exception's cause is not kept across the checkpoint: an
         * invalid module or exhausted memory. */
        klog_printf("[warp-driver] link set %s: instantiation: %s\n",
                    who,
                    wasmos_strerror(static_cast<wasmos_error_code_t>(WASMOS_ERR_DL_INSTANTIATE)));
        if (m.mod) {
            ckpt->active = 1;
            if (warp_setjmp(ckpt->jbuf) == 0) {
                delete m.mod;
            }
            ckpt->active = 0;
            m.mod = nullptr;
        }
        return WASMOS_ERR_DL_INSTANTIATE;
    }
    m.mod = new vb::WasmModule(UINT64_MAX, g_logger, false, warp_ctx, 10U);
    m.mod->setLinkSetMember(true);
    /* The link-set values (memory size, __memory_base, __table_base, GOT
     * entries, shadow stack) are bound at instantiation, never compiled in, so
     * the code is the same whether compiled here or ahead of time. */
    vb::WasmModule::CompileResult res;
    vb::Span<uint8_t const> code(aot, aot_size);
    vb::Span<uint8_t const> debug;
    uint32_t bd_len = aot_basedata;
    if (bd_len == 0u) {
        vb::Span<uint8_t const> bc(m.bytes, m.size);
        res = m.mod->compile(bc,
                             vb::Span<vb::NativeSymbol const>(m.functions, m.function_count),
                             vb::Span<vb::GlobalSymbol const>(),
                             false);
        vb::BinaryModule binary;
        binary.init(res.getModule().span());
        bd_len = Basedata::length(binary.getLinkDataLength(), binary.getStacktraceEntryCount());
        code = res.getModule().span();
        debug = res.getDebugSymbol().span();
    }
    m.mod->setSharedLinearMemory(warp_link_set_pages, ls);
    m.mod->setLinkSetValues(vb::Span<vb::GlobalSymbol const>(m.globals, m.global_count));
    warp_linmem_reserve_hint_for(pid, heap_size);
    warp_linmem_link_set_hint(pid, bd_len, i == 0 ? 0 : 1);
    m.mod->initFromCompiledBinary(
        code, vb::Span<vb::NativeSymbol const>(m.functions, m.function_count), debug);
    (void)m.mod->getLinearMemoryRegion(0xFFFFu, 1u);
    ckpt->active = 0;
    return 0;
}

/* Compiles and instantiates every member of a link set in load order, each over
 * a linear-memory window onto the link set's one memory (doc 41, "WARP: One
 * Instance per Module"): the main module's block is the memory
 * (warp_linmem_link_set_hint, member 0); each library's block is a member slot
 * whose linear-memory pages are the main block's frames. Returns the link set
 * with every instance initialised and moved into its slot, or nullptr (logged)
 * with the packed code in *out_rc.
 * Runs with the owner's runtime entered, on the thread wasm_driver_start runs
 * on; a WARP exception is caught here. */
WarpLinkSet* warp_link_set_load(const wasm_driver_manifest_t* manifest, uint32_t pid,
                                void* warp_ctx, int32_t* out_rc) {
    uint32_t count = manifest->library_count + 1u;
    if (manifest->library_count > WARP_R3_MEMBER_MAX) {
        warp_link_log(manifest, 0, "too many libraries", WASMOS_ERR_DL_LAYOUT);
        *out_rc = WASMOS_ERR_DL_LAYOUT;
        return nullptr;
    }
    auto* ls = new WarpLinkSet();
    ls->count = count;
    ls->members = new WarpLinkMember[WARP_R3_MEMBER_MAX + 1u]();
    ls->plan = new dylink_member_t[WARP_R3_MEMBER_MAX + 1u]();
    ls->order = new uint32_t[count]();

    uint32_t stubs = 0;
    int32_t rc = 0;
    for (uint32_t i = 0; i < count && rc == 0; ++i) {
        WarpLinkMember& m = ls->members[i];
        m.bytes = i == 0 ? manifest->module_bytes : manifest->libraries[i - 1u].module_bytes;
        m.size = i == 0 ? manifest->module_size : manifest->libraries[i - 1u].module_size;
        rc = dylink_module_parse(m.bytes, m.size, &m.module);
        if (rc != 0) {
            warp_link_log(manifest, i, "parse", rc);
            break;
        }
        ls->plan[i].module = &m.module;
        if (i > 0) {
            ls->plan[i].soname.bytes = manifest->libraries[i - 1u].soname;
            ls->plan[i].soname.len = manifest->libraries[i - 1u].soname_len;
            rc = warp_link_native_place(m,
                                        i,
                                        manifest->libraries[i - 1u].native_bytes,
                                        manifest->libraries[i - 1u].native_size);
            if (rc != 0) {
                warp_link_log(manifest, i, "native payload", rc);
                break;
            }
        }
        dylink_iter_t it;
        dylink_import_t imp;
        __builtin_memset(&it, 0, sizeof(it));
        while (dylink_import_next(&m.module, &it, &imp)) {
            if (imp.kind == DYLINK_KIND_FUNC) {
                ++stubs;
            } else if (imp.kind == DYLINK_KIND_GLOBAL &&
                       dylink_str_eq(imp.name, "__stack_pointer")) {
                /* A position-independent main module's shadow stack is its
                 * package's stack size ([resources] stack_pages, wasm_driver.h). */
                ls->plan[i].stack_size = i > 0 ? kLibraryStackBytes : manifest->stack_size;
            }
        }
    }
    if (rc == 0 && (rc = dylink_check_roles(ls->plan, count)) != 0) {
        warp_link_log(manifest, 0, "roles", rc);
    }

    /* The layout: a fixed-layout main module keeps its own and takes the
     * libraries inside its library region, which ends at __global_base and
     * starts at 1024, or above the shadow stack of a main module linked
     * stack-first; a position-independent one is laid out with them below the main module's
     * maximum memory, and the link set starts with at least the pages the
     * layout covers.
     *
     * The heap the libraries' GOT.mem.__heap_base and __heap_end name (libc's
     * allocator, doc 41 "Memory Layout"): after the last module of a
     * position-independent link set, and for a fixed-layout main module its
     * own, from the __heap_base it exports to the end of its initial memory.
     * A fixed-layout main module that exports no __heap_base gives the
     * libraries an empty heap at the end of its initial memory: their
     * allocator takes only pages it grows the memory by, never the main
     * module's data, and fails when the memory cannot grow. */
    uint32_t memory_pages = 0;
    uint32_t heap_base = 0;
    bool fixed_heap = false;
    dylink_layout_in_t in = {1024u, 0u, 1u, dylink_count_got_func(ls->plan, count)};
    dylink_layout_out_t layout;
    __builtin_memset(&layout, 0, sizeof(layout));
    if (rc == 0) {
        const dylink_module_t& main = ls->members[0].module;
        if (dylink_main_is_fixed(ls->plan)) {
            dylink_export_t exp;
            uint8_t valtype = 0;
            int has_const = 0;
            int32_t global_base = 0;
            static const char k_global_base[] = "__global_base";
            dylink_str_t want = {reinterpret_cast<const uint8_t*>(k_global_base),
                                 static_cast<uint32_t>(sizeof(k_global_base) - 1u)};
            if (!dylink_find_export(&main, want, DYLINK_KIND_GLOBAL, &exp) ||
                !dylink_global_info(&main, exp.index, &valtype, &has_const, &global_base) ||
                !has_const || global_base <= 1024) {
                rc = WASMOS_ERR_DL_LAYOUT;
                warp_link_log(manifest, 0, "no library region (__global_base)", rc);
            }
            memory_pages = main.memory_min_pages;
            in.memory_limit = static_cast<uint32_t>(global_base);
            in.table_start = main.table_min;
            /* A main module linked stack-first (the Zig and Rust drivers)
             * keeps its shadow stack in [0, __stack_pointer) and exports the
             * stack pointer: its library region starts above the stack. */
            static const char k_stack_pointer[] = "__stack_pointer";
            dylink_str_t sp = {reinterpret_cast<const uint8_t*>(k_stack_pointer),
                               static_cast<uint32_t>(sizeof(k_stack_pointer) - 1u)};
            int32_t stack_high = 0;
            if (dylink_find_export(&main, sp, DYLINK_KIND_GLOBAL, &exp) &&
                dylink_global_info(&main, exp.index, &valtype, &has_const, &stack_high) &&
                has_const && stack_high > 1024 && stack_high <= global_base) {
                in.memory_start = static_cast<uint32_t>(stack_high);
            }
            static const char k_heap_base[] = "__heap_base";
            dylink_str_t heap = {reinterpret_cast<const uint8_t*>(k_heap_base),
                                 static_cast<uint32_t>(sizeof(k_heap_base) - 1u)};
            int32_t main_heap = 0;
            fixed_heap = true;
            heap_base = memory_pages * 65536u;
            if (dylink_find_export(&main, heap, DYLINK_KIND_GLOBAL, &exp) &&
                dylink_global_info(&main, exp.index, &valtype, &has_const, &main_heap) &&
                has_const && main_heap >= global_base &&
                static_cast<uint32_t>(main_heap) <= memory_pages * 65536u) {
                heap_base = static_cast<uint32_t>(main_heap);
            }
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t pages = ls->members[i].module.memory_min_pages;
                memory_pages = pages > memory_pages ? pages : memory_pages;
            }
            memory_pages = memory_pages ? memory_pages : 1u;
            uint32_t max_pages = main.memory_has_max ? main.memory_max_pages : 65536u;
            in.memory_limit = max_pages >= 65536u ? 0xFFFFFFFFu : max_pages * 65536u;
        }
    }
    if (rc == 0 && (rc = dylink_plan_layout(ls->plan, count, &in, &layout)) != 0) {
        warp_link_log(manifest, 0, "layout", rc);
    }
    if (rc == 0 && !dylink_main_is_fixed(ls->plan)) {
        uint32_t covered =
            static_cast<uint32_t>((static_cast<uint64_t>(layout.memory_end) + 65535u) / 65536u);
        memory_pages = covered > memory_pages ? covered : memory_pages;
    }
    if (rc == 0 && (rc = dylink_plan_init_order(ls->plan, count, ls->order)) != 0) {
        warp_link_log(manifest, 0, "initialisation order", rc);
    }
    warp_link_reserve(ls->stubs, 0u, ls->stub_cap, stubs + 1u);
    warp_link_reserve(ls->got, 0u, ls->got_cap, in.got_func_slots + 1u);
    ls->table_size = layout.table_size;
    ls->heap_base = fixed_heap ? heap_base : layout.memory_end;
    ls->heap_end = memory_pages * 65536u;
    uint32_t next_slot = layout.got_func_base;
    for (uint32_t i = 0; i < count && rc == 0; ++i) {
        rc = warp_link_bind(ls, i, memory_pages, layout.table_size, &next_slot);
        if (rc != 0) {
            warp_link_log(manifest, i, "imports", rc);
        }
    }
    if (rc != 0) {
        warp_link_set_free(ls);
        *out_rc = rc;
        return nullptr;
    }

    /* Instances, in load order: the main module's memory exists before any
     * library's window is laid onto it. */
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* aot = nullptr;
        uint32_t aot_size = 0;
        if (WASMOS_WARP_RUNTIME_LOAD_AOT) {
            aot = i == 0 ? manifest->compiled_bytes : manifest->libraries[i - 1u].compiled_bytes;
            aot_size = i == 0 ? manifest->compiled_size : manifest->libraries[i - 1u].compiled_size;
        }
        uint32_t aot_status =
            i == 0 ? manifest->compiled_status : manifest->libraries[i - 1u].compiled_status;
        char who[64];
        warp_link_member_name(manifest, i, who, sizeof(who));
        if (warp_link_instantiate(
                ls, i, aot, aot_size, aot_status, who, pid, manifest->heap_size, warp_ctx) != 0) {
            if (ls->ready > 0) {
                /* members[0] is the driver's to delete, which it has not got. */
                vb::WasmModule* main = ls->members[0].mod;
                warp_link_set_free(ls);
                delete main;
            } else {
                warp_link_set_free(ls);
            }
            *out_rc = WASMOS_ERR_DL_INSTANTIATE;
            return nullptr;
        }
        ls->ready = i + 1u;
    }
    return ls;
}

/* The link set's id of function type `type_index` of `module`: the position
 * plus one of its encoding among ls->sigs, which it is appended to when new, so
 * equal signatures have one id in every module (WARP's canonical signature
 * map); 0 for a type that does not parse. The encodings point into the
 * modules, which live as long as the link set. */
uint32_t warp_link_canonical_sig(WarpLinkSet* ls, const dylink_module_t& module,
                                 uint32_t type_index) {
    dylink_str_t type;
    if (!dylink_type_signature(&module, type_index, &type)) {
        return 0;
    }
    for (uint32_t i = 0; i < ls->sig_count; ++i) {
        if (ls->sigs[i].len == type.len &&
            __builtin_memcmp(ls->sigs[i].bytes, type.bytes, type.len) == 0) {
            return i + 1u;
        }
    }
    warp_link_reserve(ls->sigs, ls->sig_count, ls->sig_cap, ls->sig_count + 1u);
    ls->sigs[ls->sig_count] = type;
    return ++ls->sig_count;
}

/* Sets member `i`'s canonical signature ids (WarpLinkMember::sig_ids). */
void warp_link_member_sigs(WarpLinkSet* ls, uint32_t i) {
    WarpLinkMember& m = ls->members[i];
    m.sig_ids = new uint32_t[m.module.type_count + 1u]();
    for (uint32_t t = 0; t < m.module.type_count; ++t) {
        m.sig_ids[t] = warp_link_canonical_sig(ls, m.module, t);
    }
}

/* Writes table entry `slot`: member `m`'s function at JIT body offset
 * `body_offset` with canonical signature `sig`, naming the instance its code
 * runs in by ring-3 addresses. The slot's page must exist. */
void warp_link_table_put(WarpLinkSet* ls, uint32_t slot, const WarpLinkMember& m,
                         uint32_t body_offset, uint32_t sig) {
    uint8_t* e = warp_link_pages_at(ls->table_pages,
                                    (WARP_R3_TABLE_ENTRIES - WARP_R3_TABLE_BASE) +
                                        static_cast<uint64_t>(slot) * WARP_R3_TABLE_ENTRY_BYTES);
    uint8_t* linmem = m.mod->getLinearMemoryRegion(0, 0);
    uint64_t code = m.at.jit_user_base + body_offset;
    uint64_t job = m.at.linmem_user_base - warp_mem_linmem_basedata_length(linmem);
    __builtin_memcpy(e + LinkSetTable::code, &code, 8);
    __builtin_memcpy(e + LinkSetTable::linMem, &m.at.linmem_user_base, 8);
    __builtin_memcpy(e + LinkSetTable::jobMem, &job, 8);
    __builtin_memcpy(e + LinkSetTable::sigId, &sig, 4);
}

/* Whether table entry `slot` is filled. The slot's page must exist. */
bool warp_link_table_taken(WarpLinkSet* ls, uint32_t slot) {
    uint64_t code = 0;
    __builtin_memcpy(
        &code,
        warp_link_pages_at(ls->table_pages,
                           (WARP_R3_TABLE_ENTRIES - WARP_R3_TABLE_BASE) +
                               static_cast<uint64_t>(slot) * WARP_R3_TABLE_ENTRY_BYTES) +
            LinkSetTable::code,
        8);
    return code != 0u;
}

/* Grows the table's pages to hold `entries` entries, mapped R-- from
 * WARP_R3_TABLE_BASE in `user_root`. The entry count call_indirect reads is
 * warp_link_table_publish's to raise. Returns 0 or WASMOS_ERR_DL_LAYOUT. */
int32_t warp_link_table_reserve(WarpLinkSet* ls, uint32_t entries, uint64_t user_root) {
    uint64_t bytes = (WARP_R3_TABLE_ENTRIES - WARP_R3_TABLE_BASE) +
                     static_cast<uint64_t>(entries) * WARP_R3_TABLE_ENTRY_BYTES;
    if (WARP_R3_TABLE_BASE + bytes > WARP_R3_TABLE_LIMIT) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    uint32_t pages = static_cast<uint32_t>((bytes + 4095u) / 4096u);
    if (warp_link_pages_grow(ls->table_pages,
                             pages,
                             user_root,
                             WARP_R3_TABLE_BASE,
                             MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER) != 0) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    return 0;
}

/* Raises the entry count call_indirect bounds its index by
 * (LinkSetTable::entryCount) to ls->table_size, after the entries below it are
 * written: a release store, so a call that reads the new count reads them. */
void warp_link_table_publish(WarpLinkSet* ls) {
    auto* count = reinterpret_cast<uint32_t*>(
        warp_link_pages_at(ls->table_pages, WARP_R3_TABLE_ENTRIES - WARP_R3_TABLE_BASE) +
        LinkSetTable::entryCount);
    __atomic_store_n(count, ls->table_size, __ATOMIC_RELEASE);
}

/* Puts member `i`'s own elements in the table at the slots its __table_base
 * put them (a fixed-layout main module's at the slots it was linked with,
 * below table_start; every other member's from its bound __table_base,
 * WasmModule::getTableElementBase), and binds its instance, when it imports or
 * defines a table, to the table and the link set's canonical signature map.
 * The pages for its slots exist. Returns 0 or a WASMOS_ERR_DL_* code. */
int32_t warp_link_table_member(WarpLinkSet* ls, uint32_t i) {
    WarpLinkMember& m = ls->members[i];
    uint32_t base = m.mod->getTableElementBase();
    for (uint32_t element = 0; element < m.mod->getTableSize(); ++element) {
        uint32_t body = 0;
        uint32_t sig = 0;
        if (!m.mod->getTableElement(element, body, sig)) {
            continue;
        }
        uint32_t slot = base + element;
        if (slot < element || slot >= ls->table_size || warp_link_table_taken(ls, slot) ||
            sig >= m.module.type_count) {
            return WASMOS_ERR_DL_LAYOUT;
        }
        warp_link_table_put(ls, slot, m, body, m.sig_ids[sig]);
    }
    if (!m.module.imports_table && !m.module.defines_table) {
        return 0;
    }
    int32_t rc = 0;
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf) == 0) {
        m.mod->bindLinkSetTable(static_cast<uintptr_t>(WARP_R3_TABLE_ENTRIES),
                                vb::Span<uint32_t const>(m.sig_ids, m.module.type_count));
    } else {
        rc = WASMOS_ERR_DL_INSTANTIATE;
    }
    ckpt->active = 0;
    return rc;
}

/* Fills GOT.func entries [from, ls->got_count): each slot with its function.
 * The pages for the slots exist. Returns 0 or WASMOS_ERR_DL_UNRESOLVED. */
int32_t warp_link_table_got(WarpLinkSet* ls, uint32_t from) {
    for (uint32_t g = from; g < ls->got_count; ++g) {
        const WarpLinkGot& got = ls->got[g];
        WarpLinkMember& m = ls->members[got.member];
        uint32_t type_index = 0;
        uint32_t body = UINT32_MAX;
        warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
        ckpt->active = 1;
        if (warp_setjmp(ckpt->jbuf) == 0) {
            body = m.mod->findExportedFunctionBodyOffset(got.name);
        }
        ckpt->active = 0;
        if (got.slot >= ls->table_size || body == UINT32_MAX ||
            !dylink_func_type_index(&m.module, got.index, &type_index) ||
            type_index >= m.module.type_count) {
            return WASMOS_ERR_DL_UNRESOLVED;
        }
        warp_link_table_put(ls, got.slot, m, body, m.sig_ids[type_index]);
    }
    return 0;
}

/* Builds the link set's funcref table (doc 41, "Table Layout"; LinkSetTable)
 * in pages mapped R-- from WARP_R3_TABLE_BASE in `user_root`: every member's
 * own elements, each GOT.func slot with its function, every entry naming the
 * instance its code runs in by ring-3 addresses; binds each instance with a
 * table to it. Every instance is mapped (m.at) and started.
 * Returns 0 or a WASMOS_ERR_DL_* code. */
int32_t warp_link_table_build(WarpLinkSet* ls, uint64_t user_root) {
    int32_t rc = warp_link_table_reserve(ls, ls->table_size, user_root);
    for (uint32_t i = 0; i < ls->count; ++i) {
        warp_link_member_sigs(ls, i);
    }
    for (uint32_t i = 0; i < ls->count && rc == 0; ++i) {
        rc = warp_link_table_member(ls, i);
    }
    if (rc == 0) {
        rc = warp_link_table_got(ls, 0u);
    }
    if (rc == 0) {
        warp_link_table_publish(ls);
    }
    return rc;
}

/* Binds member `i`'s memory.size and memory.grow to one size, the main
 * module's own (Basedata::FromEnd::linMemWasmSize below its ring-3 linMem),
 * which the kernel's overlay mapper and warp_link_set_pages read as well, with
 * the main module's maximum as the link set's (doc 41, "WARP: One Instance per
 * Module"). The cell is a ring-3 address: code that reaches it runs in ring 3,
 * as a spawned member's start function does after the binding; a dlopened
 * library's start function runs in ring 0 before it (warp_driver_start_module).
 * Returns 0 or a packed error. */
int32_t warp_link_memory_bind_member(WarpLinkSet* ls, uint32_t i) {
    const dylink_module_t& main = ls->members[0].module;
    WarpLinkMember& m = ls->members[i];
    if (!m.module.imports_memory && !m.module.defines_memory) {
        return 0;
    }
    uint64_t cell = ls->members[0].at.linmem_user_base -
                    static_cast<uint64_t>(Basedata::FromEnd::linMemWasmSize);
    uint32_t max_pages = main.memory_has_max ? main.memory_max_pages : 65536u;
    int32_t rc = 0;
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf) == 0) {
        m.mod->bindLinkSetMemory(static_cast<uintptr_t>(cell), max_pages);
    } else {
        rc = WASMOS_ERR_DL_INSTANTIATE;
    }
    ckpt->active = 0;
    return rc;
}

/* warp_link_memory_bind_member for every member of the link set. */
int32_t warp_link_memory_bind(WarpLinkSet* ls) {
    int32_t rc = 0;
    for (uint32_t i = 0; i < ls->count && rc == 0; ++i) {
        rc = warp_link_memory_bind_member(ls, i);
    }
    return rc;
}

/* Writes call stubs [from, ls->stub_count) (arch_warp_r3_write_call_stub): stub
 * s, at WARP_R3_STUBS_BASE + s * WARP_R3_CALL_STUB_BYTES, calls its target
 * member's export through that instance's ring-3 wrapper. Grows the stub pages,
 * mapped R-X from WARP_R3_STUBS_BASE in `user_root`, to hold them. Every target
 * is mapped (m.at) and started, which resolving an export needs. Returns 0,
 * WASMOS_ERR_DL_LAYOUT, or WASMOS_ERR_DL_UNRESOLVED. */
int32_t warp_link_stubs_write(WarpLinkSet* ls, uint32_t from, uint64_t user_root) {
    uint64_t bytes = static_cast<uint64_t>(ls->stub_count) * WARP_R3_CALL_STUB_BYTES;
    if (bytes == 0u) {
        return 0;
    }
    if (warp_link_pages_grow(ls->stub_pages,
                             static_cast<uint32_t>((bytes + 4095u) / 4096u),
                             user_root,
                             WARP_R3_STUBS_BASE,
                             MEM_REGION_FLAG_READ | MEM_REGION_FLAG_EXEC | MEM_REGION_FLAG_USER) !=
        0) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    for (uint32_t s = from; s < ls->stub_count; ++s) {
        WarpLinkMember& target = ls->members[ls->stubs[s].target];
        uint8_t* code =
            warp_link_pages_at(ls->stub_pages, static_cast<uint64_t>(s) * WARP_R3_CALL_STUB_BYTES);
        if (ls->stubs[s].native_fn != 0u) {
            arch_warp_r3_write_native_stub(
                code, ls->stubs[s].native_fn, target.at.linmem_user_base);
            paging_sync_instruction_cache(code, WARP_R3_CALL_STUB_BYTES);
            continue;
        }
        uint64_t wrapper =
            warp_r3_resolve_export(target.mod, ls->stubs[s].name, target.at.jit_user_base);
        if (wrapper == 0) {
            return WASMOS_ERR_DL_UNRESOLVED;
        }
        arch_warp_r3_write_call_stub(code,
                                     wrapper,
                                     target.at.linmem_user_base,
                                     WARP_R3_STACK_BASE + WARP_R3_FRAME_TRAP_CODE,
                                     WARP_R3_RET_TRAMPOLINE);
        paging_sync_instruction_cache(code, WARP_R3_CALL_STUB_BYTES);
    }
    return 0;
}

/* Publishes a loaded link set in the ring-3 root `user_root` and initialises
 * it (doc 41, "Initialisation"): every instance's code; every instance's
 * linear-memory window; the call stubs; the table; the memory size; each
 * instance's basedata; then in ring 3, in initialisation order, every module's
 * start function, and after them, in initialisation order, every module's
 * __wasm_apply_data_relocs and every library's __wasm_call_ctors. The main
 * module's constructors are its own entry's to run. Returns 0 or a packed
 * code (logged); the caller tears the root down on failure. */
int warp_link_set_start(WarpLinkSet* ls, uint64_t user_root, uint64_t stack_phys,
                        const wasm_driver_manifest_t* manifest) {
    for (uint32_t i = 0; i < ls->count; ++i) {
        WarpLinkMember& m = ls->members[i];
        vb::Span<uint8_t const> jit = m.mod->getCompiledBinary();
        m.at.jit_user_base = i == 0 ? WARP_R3_JIT_BASE : WARP_R3_MEMBER_JIT_BASE(i);
        m.at.proxy_user_va =
            i == 0 ? WARP_R3_STACK_BASE
                   : WARP_R3_STACK_BASE + WARP_R3_FRAME_MEMBER_PROXIES + 8u * (i - 1u);
        m.at.stack_fence_offset = WARP_R3_LINK_SET_FENCE;
        if (warp_mem_ring3_map_jit_at(user_root, jit.data(), jit.size(), m.at.jit_user_base) != 0) {
            warp_link_log(manifest, i, "ring-3 mapping", WASMOS_ERR_DL_LAYOUT);
            return WASMOS_ERR_DL_LAYOUT;
        }
        int32_t native_rc = warp_link_native_map(m, i, user_root, jit.size());
        if (native_rc != 0) {
            warp_link_log(manifest, i, "native payload mapping", native_rc);
            return native_rc;
        }
        /* WARP resolves an export only once its instance is started, which the
         * stubs below need; the start function itself runs in ring 3 once the
         * link set is in place. */
        if (!warp_r3_take_start(m.mod, m.at.jit_user_base, &m.start_va)) {
            warp_link_log(manifest, i, "start function", WASMOS_ERR_DL_INSTANTIATE);
            return WASMOS_ERR_DL_INSTANTIATE;
        }
    }

    /* Every window maps the frames its slot maps; a library's slot aliases the
     * main slot's, and follows it when a frame under it changes
     * (warp_linmem_members_follow). */
    for (uint32_t i = 0; i < ls->count; ++i) {
        WarpLinkMember& m = ls->members[i];
        uint8_t* linmem = m.mod->getLinearMemoryRegion(0, 0);
        uint64_t window = i == 0 ? WARP_R3_LINMEM_BASE : WARP_R3_MEMBER_LINMEM_BASE(i);
        m.at.linmem_user_base = window + (reinterpret_cast<uint64_t>(linmem) & 0xFFFULL);
        if (warp_mem_ring3_map_linmem_at(user_root, linmem, window) != 0) {
            warp_link_log(manifest, i, "ring-3 mapping", WASMOS_ERR_DL_LAYOUT);
            return WASMOS_ERR_DL_LAYOUT;
        }
    }

    int32_t stubs_rc = warp_link_stubs_write(ls, 0u, user_root);
    if (stubs_rc != 0) {
        warp_link_log(manifest, 0, "call stubs", stubs_rc);
        return stubs_rc;
    }

    int32_t table_rc = warp_link_table_build(ls, user_root);
    if (table_rc != 0) {
        warp_link_log(manifest, 0, "funcref table", table_rc);
        return table_rc;
    }
    int32_t memory_rc = warp_link_memory_bind(ls);
    if (memory_rc != 0) {
        warp_link_log(manifest, 0, "memory size", memory_rc);
        return memory_rc;
    }

    for (uint32_t i = 0; i < ls->count; ++i) {
        WarpLinkMember& m = ls->members[i];
        vb::Span<uint8_t const> compiled = m.mod->getCompiledBinary();
        uint8_t* linmem = m.mod->getLinearMemoryRegion(0, 0);
        warp_r3_patch_basedata(linmem,
                               warp_mem_linmem_basedata_length(linmem),
                               stack_phys,
                               m.at,
                               reinterpret_cast<uint64_t>(compiled.data()),
                               static_cast<uint64_t>(compiled.size()),
                               reinterpret_cast<uint64_t>(m.mod->getContext()),
                               reinterpret_cast<uint64_t>(&m.mod->runtime_));
    }
    /* Every module's data is in place before any module's relocations and
     * constructors run, which the per-module order of doc 41 also guarantees
     * for the modules a constructor depends on. A start function's import
     * calls reach other members through the stubs and the table, which are
     * written by now. */
    for (uint32_t i = 0; i < ls->count; ++i) {
        uint32_t k = ls->order[i];
        WarpLinkMember& m = ls->members[k];
        if (m.start_va != 0 && warp_r3_call_wrapper("start function",
                                                    m.start_va,
                                                    0,
                                                    nullptr,
                                                    user_root,
                                                    stack_phys,
                                                    m.at.linmem_user_base,
                                                    nullptr) != 0) {
            warp_link_log(manifest, k, "start function", WASMOS_ERR_DL_INSTANTIATE);
            return WASMOS_ERR_DL_INSTANTIATE;
        }
    }
    for (uint32_t i = 0; i < ls->count; ++i) {
        uint32_t k = ls->order[i];
        WarpLinkMember& m = ls->members[k];
        /* A position-independent main module exports its
         * __wasm_apply_data_relocs (wasmos-clang -pie links with
         * --export-dynamic), so wasm-ld leaves the call to the loader; its
         * constructors are its entry's (crt1) to run. */
        static const char* const k_init[] = {"__wasm_apply_data_relocs", "__wasm_call_ctors"};
        const uint32_t steps = k == 0 ? 1u : 2u;
        for (uint32_t step = 0; step < steps; ++step) {
            const char* fn = k_init[step];
            dylink_export_t exp;
            dylink_str_t want = {reinterpret_cast<const uint8_t*>(fn),
                                 static_cast<uint32_t>(__builtin_strlen(fn))};
            if (!dylink_find_export(&m.module, want, DYLINK_KIND_FUNC, &exp)) {
                continue;
            }
            if (warp_r3_call_export(m.mod,
                                    fn,
                                    0,
                                    nullptr,
                                    user_root,
                                    stack_phys,
                                    m.at.linmem_user_base,
                                    nullptr,
                                    m.at.jit_user_base) != 0) {
                warp_link_log(manifest, k, fn, WASMOS_ERR_DL_INSTANTIATE);
                return WASMOS_ERR_DL_INSTANTIATE;
            }
        }
    }
    return 0;
}

} // namespace
#endif /* WASMOS_WASM_RUNTIME_WARP */

#ifdef WASMOS_WASM_RUNTIME_WARP
/* wasm_driver_start for a link set's main module, one that carries dylink.0,
 * with its manifest->library_count libraries (none for a link set of one):
 * loads the link set, builds the ring-3 address space for all of its
 * instances, and initialises it, leaving the driver started; the main module's
 * instance is the driver's wasm_module. Takes over from wasm_driver_start after
 * it entered the owner's runtime (`prev`) and leaves it on every path. Returns
 * 0, or a packed code with nothing of the link set left. */
static int wasm_driver_start_link_set(wasm_driver_t* driver, const wasm_driver_manifest_t* manifest,
                                      uint32_t owner_context_id, void* warp_ctx, uint32_t prev) {
    int32_t rc = 0;
    WarpLinkSet* ls = warp_link_set_load(manifest, driver->owner_pid, warp_ctx, &rc);
    if (!ls) {
        warp_runtime_leave(prev);
        return rc;
    }
    vb::WasmModule* mod = ls->members[0].mod;
    warp_bind_module(mod, driver->owner_pid);

    uint64_t user_root = 0;
    uint64_t stack_phys = 0;
    if (warp_r3_setup(&user_root, &stack_phys) != 0) {
        klog_write("[warp-r3] setup failed\n");
        warp_link_set_free(ls);
        delete mod;
        warp_runtime_leave(prev);
        return WASMOS_ERR_DL_INSTANTIATE;
    }
    rc = warp_link_set_start(ls, user_root, stack_phys, manifest);
    if (rc == 0 && ipc_endpoint_create(owner_context_id, &driver->endpoint) != IPC_OK) {
        rc = WASMOS_FULL;
    }
    if (rc != 0) {
        warp_mem_ring3_release_root(user_root);
        warp_r3_teardown(user_root, stack_phys);
        warp_link_set_free(ls);
        delete mod;
        warp_runtime_leave(prev);
        return rc;
    }
    driver->r3_user_root = user_root;
    driver->r3_stack_phys = stack_phys;
    driver->r3_linmem_base = ls->members[0].at.linmem_user_base;
    driver->link_set = ls;
    driver->wasm_module = mod;
    driver->started = 1;
    driver->active = 1;
    warp_bind_driver(driver->owner_pid, driver);
    warp_runtime_leave(prev);
    return 0;
}
#endif

#ifdef WASMOS_WASM_RUNTIME_WARP
// ---------------------------------------------------------------------------
// dlopen: a library loaded into a running link set (doc 41, "dlopen")
// ---------------------------------------------------------------------------

namespace {

/* A module with nothing in it: what a library whose dl_load failed after its
 * instance existed leaves in the plan, so no later resolution or lookup binds
 * to it. Its instance stays the link set's until teardown. */
const dylink_module_t k_no_module = {};

/* The table slot of member `member`'s function `index`, export `name` (`len`
 * bytes): the slot an earlier GOT.func entry or lookup gave it, else a new one
 * appended to the table, written and published. Returns 0 with *out_slot set,
 * WASMOS_ERR_DL_LAYOUT when the table cannot grow, or
 * WASMOS_ERR_DL_UNRESOLVED. */
int32_t warp_link_func_slot(WarpLinkSet* ls, uint32_t member, uint32_t index, const uint8_t* name,
                            uint32_t len, uint64_t user_root, uint32_t* out_slot) {
    for (uint32_t g = 0; g < ls->got_count; ++g) {
        if (ls->got[g].member == member && ls->got[g].index == index) {
            *out_slot = ls->got[g].slot;
            return 0;
        }
    }
    if (ls->table_size == UINT32_MAX ||
        warp_link_table_reserve(ls, ls->table_size + 1u, user_root) != 0) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    char* owned = new char[len + 1u];
    __builtin_memcpy(owned, name, len);
    owned[len] = '\0';
    warp_link_reserve(ls->got, ls->got_count, ls->got_cap, ls->got_count + 1u);
    uint32_t g = ls->got_count;
    ls->got[g] = {member, index, owned, ls->table_size, owned};
    ++ls->got_count;
    ++ls->table_size;
    int32_t rc = warp_link_table_got(ls, g);
    if (rc != 0) {
        /* The entry and its slot, never written, are taken back: no later
         * lookup answers the unfilled slot. */
        delete[] ls->got[g].owned;
        --ls->got_count;
        --ls->table_size;
        return rc;
    }
    warp_link_table_publish(ls);
    *out_slot = ls->got[g].slot;
    return 0;
}

/* The slot of member `k`'s own export `fn`, 0 when it exports none. */
int32_t warp_link_own_export_slot(WarpLinkSet* ls, uint32_t k, const char* fn, uint64_t user_root,
                                  uint32_t* out_slot) {
    dylink_export_t exp;
    dylink_str_t want = {reinterpret_cast<const uint8_t*>(fn),
                         static_cast<uint32_t>(__builtin_strlen(fn))};
    *out_slot = 0;
    if (!dylink_find_export(&ls->members[k].module, want, DYLINK_KIND_FUNC, &exp)) {
        return 0;
    }
    return warp_link_func_slot(ls, k, exp.index, want.bytes, want.len, user_root, out_slot);
}

/* Frees what binding member `k` allocated and clears it and its plan entry,
 * for a dl_load that fails before the member's instance exists. */
void warp_link_drop_member(WarpLinkSet* ls, uint32_t k) {
    WarpLinkMember& m = ls->members[k];
    ::operator delete(m.globals);
    delete[] m.functions;
    delete[] m.names;
    delete[] m.sig_ids;
    warp_link_native_release(m);
    m = WarpLinkMember();
    ls->plan[k] = dylink_member_t();
}

/* Takes back what a dl_load that failed after member `k`'s instance existed
 * gave it: table entries [table_from, ...) are cleared to the null entry over
 * every reserved page and the table shrinks to `table_from`; GOT.func entries
 * from `got_from` and call stubs from `stub_from` are dropped. Nothing calls
 * into the instance afterwards -- its elements are gone and its plan entry is
 * k_no_module -- so a later dl_load reuses the slots, entries and stubs; the
 * instance and its package pages stay the link set's until teardown. */
void warp_link_retire_member(WarpLinkSet* ls, uint32_t k, uint32_t table_from, uint32_t got_from,
                             uint32_t stub_from) {
    const uint64_t header = WARP_R3_TABLE_ENTRIES - WARP_R3_TABLE_BASE;
    const uint64_t bytes = static_cast<uint64_t>(ls->table_pages.count) * 4096u;
    for (uint64_t at = header + static_cast<uint64_t>(table_from) * WARP_R3_TABLE_ENTRY_BYTES;
         at + WARP_R3_TABLE_ENTRY_BYTES <= bytes;
         at += WARP_R3_TABLE_ENTRY_BYTES) {
        __builtin_memset(warp_link_pages_at(ls->table_pages, at), 0, WARP_R3_TABLE_ENTRY_BYTES);
    }
    for (uint32_t g = got_from; g < ls->got_count; ++g) {
        delete[] ls->got[g].owned;
    }
    ls->got_count = got_from;
    ls->stub_count = stub_from;
    ls->table_size = table_from;
    if (ls->table_pages.count != 0u) {
        warp_link_table_publish(ls);
    }
    ls->plan[k].module = &k_no_module;
}

/* Whether member `k`'s module imports the shadow-stack pointer. */
bool warp_link_imports_stack(const dylink_module_t& module) {
    dylink_iter_t it;
    dylink_import_t imp;
    __builtin_memset(&it, 0, sizeof(it));
    while (dylink_import_next(&module, &it, &imp)) {
        if (imp.kind == DYLINK_KIND_GLOBAL && dylink_str_eq(imp.name, "__stack_pointer")) {
            return true;
        }
    }
    return false;
}

/* Links library package `package` (`size` bytes) into the link set as member
 * k = ls->count, following the steps warp_link_set_load and
 * warp_link_set_start take for one library: admission and the profile, then
 * NEEDED and the data block (answered to the caller when missing), binding,
 * instantiation, the start function, the ring-3 windows, the call stubs, the
 * table. Runs on the process's thread in its dl_load host call, with its
 * runtime entered and its root loaded. */
int32_t warp_link_dl_load(wasm_driver_t* driver, WarpLinkSet* ls, uint64_t package_phys,
                          uint64_t package_pages, uint32_t size, hostcall_dl_load_t* req,
                          bool* out_kept) {
    const uint8_t* package = static_cast<const uint8_t*>(phys_to_virt(package_phys));
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(package, size, &desc) != 0) {
        return WASMOS_ERR_DL_BAD_FORMAT;
    }
    if ((desc.flags & WASMOS_APP_FLAG_LIBRARY) == 0u) {
        return WASMOS_ERR_DL_NOT_LIBRARY;
    }
    uint32_t trust = WASMOS_APP_TRUST_INVALID;
    if (wasmos_app_admit(&desc, &trust) != 0) {
        return WASMOS_ERR_PROC_SPAWN_UNTRUSTED;
    }
    dylink_module_t module;
    int32_t rc = dylink_module_parse(desc.wasm_bytes, desc.wasm_size, &module);
    if (rc != 0) {
        return rc;
    }
    /* The libraries it needs are loaded first, by the caller. */
    dylink_iter_t it;
    dylink_str_t name;
    __builtin_memset(&it, 0, sizeof(it));
    while (dylink_needed_next(&module, &it, &name)) {
        if (dylink_find_member(ls->plan, ls->count, name) >= 0) {
            continue;
        }
        if (name.len == 0u || name.len > sizeof(req->needed)) {
            return WASMOS_ERR_DL_NOT_FOUND;
        }
        __builtin_memcpy(req->needed, name.bytes, name.len);
        req->needed_len = name.len;
        req->status = HOSTCALL_DL_NEED_LIBRARY;
        return 0;
    }
    if (ls->count > WARP_R3_MEMBER_MAX) {
        return WASMOS_ERR_DL_LAYOUT;
    }

    const uint32_t k = ls->count;
    WarpLinkMember& m = ls->members[k];
    m.bytes = desc.wasm_bytes;
    m.size = desc.wasm_size;
    m.module = module;
    __builtin_memcpy(m.soname, req->soname, req->soname_len);
    m.soname[req->soname_len] = '\0';
    dylink_member_t& plan = ls->plan[k];
    plan.module = &m.module;
    plan.stack_size = warp_link_imports_stack(m.module) ? kLibraryStackBytes : 0u;
    const uint8_t* native = nullptr;
    uint32_t native_size = 0;
    (void)wasmos_app_native_select(&desc, trust, ARCH_ELF_MACHINE, &native, &native_size);
    rc = warp_link_native_place(m, k, native, native_size);
    if (rc != 0) {
        warp_link_drop_member(ls, k);
        return rc;
    }
    /* The library's own role; the members already loaded passed theirs. */
    dylink_member_t pair[2] = {ls->plan[0], plan};
    rc = dylink_check_roles(pair, 2u);
    uint32_t need = 0;
    uint32_t align = 0;
    if (rc == 0) {
        rc = dylink_block_need(&plan, &need, &align);
    }
    if (rc != 0) {
        warp_link_drop_member(ls, k);
        return rc;
    }
    if (req->memory_base == 0u || req->memory_size < need) {
        req->memory_size = need;
        req->memory_align = align;
        req->status = HOSTCALL_DL_NEED_MEMORY;
        warp_link_drop_member(ls, k);
        return 0;
    }
    uint64_t memory_bytes = static_cast<uint64_t>(warp_link_set_pages(ls)) * 65536u;
    uint32_t table_end = 0;
    rc = static_cast<uint64_t>(req->memory_base) + need > memory_bytes
             ? WASMOS_ERR_DL_BAD_REQUEST
             : dylink_plan_append(
                   &plan, req->memory_base, req->memory_size, ls->table_size, &table_end);
    if (rc != 0) {
        warp_link_drop_member(ls, k);
        return rc;
    }

    /* Binding: its imports resolve over every member, itself included. */
    uint32_t functions = 0;
    __builtin_memset(&it, 0, sizeof(it));
    dylink_import_t imp;
    while (dylink_import_next(&m.module, &it, &imp)) {
        functions += imp.kind == DYLINK_KIND_FUNC ? 1u : 0u;
    }
    uint32_t got_imports = dylink_count_got_func(&plan, 1u);
    const uint32_t stub_from = ls->stub_count;
    const uint32_t got_from = ls->got_count;
    const uint32_t table_from = ls->table_size;
    warp_link_reserve(ls->stubs, ls->stub_count, ls->stub_cap, ls->stub_count + functions + 1u);
    warp_link_reserve(ls->got, ls->got_count, ls->got_cap, ls->got_count + got_imports + 1u);
    uint32_t next_slot = table_end;
    ls->count = k + 1u;
    rc = warp_link_bind(ls, k, warp_link_set_pages(ls), table_end + got_imports, &next_slot);
    if (rc == 0) {
        const uint8_t* aot = nullptr;
        uint32_t aot_size = 0;
        uint32_t aot_status =
            wasmos_app_aot_select(&desc, trust, ARCH_ELF_MACHINE, &aot, &aot_size);
        if (!WASMOS_WARP_RUNTIME_LOAD_AOT) {
            aot = nullptr;
            aot_size = 0;
        }
        rc = warp_link_instantiate(ls,
                                   k,
                                   aot,
                                   aot_size,
                                   aot_status,
                                   m.soname,
                                   driver->owner_pid,
                                   driver->manifest.heap_size,
                                   warp_context_for_pid(driver->owner_pid));
    }
    if (rc != 0) {
        ls->count = k;
        ls->stub_count = stub_from;
        ls->got_count = got_from;
        warp_link_drop_member(ls, k);
        return rc;
    }
    ls->ready = k + 1u;
    /* The instance, the module view and the canonical signatures it adds
     * point into the package: the pages are the member's from here. */
    m.package_phys = package_phys;
    m.package_pages = package_pages;
    *out_kept = true;

    /* From here a failure retires the member (warp_link_retire_member). */
    const uint64_t user_root = driver->r3_user_root;
    m.at.jit_user_base = WARP_R3_MEMBER_JIT_BASE(k);
    m.at.proxy_user_va =
        WARP_R3_STACK_BASE + WARP_R3_FRAME_MEMBER_PROXIES + 8ull * static_cast<uint64_t>(k - 1u);
    m.at.stack_fence_offset = WARP_R3_LINK_SET_FENCE;
    vb::Span<uint8_t const> jit = m.mod->getCompiledBinary();
    rc = warp_mem_ring3_map_jit_at(user_root, jit.data(), jit.size(), m.at.jit_user_base) != 0
             ? WASMOS_ERR_DL_LAYOUT
             : 0;
    if (rc == 0) {
        rc = warp_link_native_map(m, k, user_root, jit.size());
    }
    if (rc == 0) {
        rc = warp_driver_start_module(m.mod, user_root);
    }
    if (rc == 0) {
        uint8_t* linmem = m.mod->getLinearMemoryRegion(0, 0);
        uint64_t window = WARP_R3_MEMBER_LINMEM_BASE(k);
        m.at.linmem_user_base = window + (reinterpret_cast<uint64_t>(linmem) & 0xFFFULL);
        rc =
            warp_mem_ring3_map_linmem_at(user_root, linmem, window) != 0 ? WASMOS_ERR_DL_LAYOUT : 0;
    }
    if (rc == 0) {
        rc = warp_link_stubs_write(ls, stub_from, user_root);
    }
    if (rc == 0) {
        ls->table_size = next_slot;
        rc = warp_link_table_reserve(ls, ls->table_size, user_root);
    }
    if (rc == 0) {
        warp_link_member_sigs(ls, k);
        rc = warp_link_table_member(ls, k);
    }
    if (rc == 0) {
        rc = warp_link_table_got(ls, got_from);
    }
    if (rc == 0) {
        rc = warp_link_memory_bind_member(ls, k);
    }
    if (rc == 0) {
        vb::Span<uint8_t const> compiled = m.mod->getCompiledBinary();
        uint8_t* linmem = m.mod->getLinearMemoryRegion(0, 0);
        warp_r3_patch_basedata(linmem,
                               warp_mem_linmem_basedata_length(linmem),
                               driver->r3_stack_phys,
                               m.at,
                               reinterpret_cast<uint64_t>(compiled.data()),
                               static_cast<uint64_t>(compiled.size()),
                               reinterpret_cast<uint64_t>(m.mod->getContext()),
                               reinterpret_cast<uint64_t>(&m.mod->runtime_));
        warp_link_table_publish(ls);
        rc = warp_link_own_export_slot(ls, k, "__wasm_apply_data_relocs", user_root, &req->relocs);
    }
    if (rc == 0) {
        rc = warp_link_own_export_slot(ls, k, "__wasm_call_ctors", user_root, &req->ctors);
    }
    if (rc != 0) {
        warp_link_retire_member(ls, k, table_from, got_from, stub_from);
        return rc;
    }
    plan.soname.bytes = reinterpret_cast<const uint8_t*>(m.soname);
    plan.soname.len = req->soname_len;
    req->status = HOSTCALL_DL_LOADED;
    req->handle = k + 1u;
    return 0;
}

} // namespace

extern "C" int32_t wasm_driver_dl_lookup(wasm_driver_t* driver, const hostcall_dl_load_t* req,
                                         uint32_t* out_handle) {
    auto* ls = driver ? static_cast<WarpLinkSet*>(driver->link_set) : nullptr;
    if (!ls) {
        return WASMOS_ERR_DL_NOT_LINK_SET;
    }
    if (req->version != HOSTCALL_DL_LOAD_VERSION || req->soname_len == 0u ||
        req->soname_len > sizeof(req->soname)) {
        return WASMOS_ERR_DL_BAD_REQUEST;
    }
    for (uint32_t i = 0; i < req->soname_len; ++i) {
        if (req->soname[i] == '/' || req->soname[i] == '\0') {
            return WASMOS_ERR_DL_BAD_REQUEST;
        }
    }
    dylink_str_t name = {reinterpret_cast<const uint8_t*>(req->soname), req->soname_len};
    int32_t found = dylink_find_member(ls->plan, ls->count, name);
    *out_handle = found > 0 ? static_cast<uint32_t>(found) + 1u : 0u;
    return 0;
}

extern "C" int32_t wasm_driver_dl_load(wasm_driver_t* driver, uint64_t package_phys,
                                       uint64_t package_pages, uint32_t size,
                                       hostcall_dl_load_t* req) {
    auto* ls = driver ? static_cast<WarpLinkSet*>(driver->link_set) : nullptr;
    if (!ls) {
        pfa_free_pages(package_phys, package_pages);
        return WASMOS_ERR_DL_NOT_LINK_SET;
    }
    bool kept = false;
    uint32_t prev = warp_runtime_enter(driver->owner_pid);
    int32_t rc = warp_link_dl_load(driver, ls, package_phys, package_pages, size, req, &kept);
    warp_runtime_leave(prev);
    if (!kept) {
        pfa_free_pages(package_phys, package_pages);
    }
    if (rc != 0) {
        /* klog_printf has no precision: the soname is not NUL-terminated. */
        char who[sizeof(req->soname) + 1u];
        __builtin_memcpy(who, req->soname, req->soname_len);
        who[req->soname_len] = '\0';
        klog_printf("[warp-driver] dl_load %s: %s\n",
                    who,
                    wasmos_strerror(static_cast<wasmos_error_code_t>(rc)));
        return rc;
    }
    return 0;
}

extern "C" int32_t wasm_driver_dl_sym(wasm_driver_t* driver, uint32_t handle, const uint8_t* name,
                                      uint32_t len, uint32_t* out_value) {
    auto* ls = driver ? static_cast<WarpLinkSet*>(driver->link_set) : nullptr;
    if (!ls) {
        return WASMOS_ERR_DL_NOT_LINK_SET;
    }
    if (handle == 0u || handle > ls->count ||
        (handle > HOSTCALL_DL_MAIN && ls->plan[handle - 1u].soname.len == 0u)) {
        return WASMOS_ERR_DL_BAD_HANDLE;
    }
    auto* scope = new uint32_t[ls->count];
    uint32_t n = dylink_scope(ls->plan, ls->count, handle - 1u, scope);
    dylink_symbol_t sym;
    dylink_str_t want = {name, len};
    int found = dylink_find_symbol(ls->plan, scope, n, want, &sym);
    delete[] scope;
    if (!found) {
        return WASMOS_ERR_DL_UNRESOLVED;
    }
    if (!sym.is_func) {
        *out_value = sym.address;
        return 0;
    }
    uint32_t prev = warp_runtime_enter(driver->owner_pid);
    int32_t rc =
        warp_link_func_slot(ls, sym.member, sym.index, name, len, driver->r3_user_root, out_value);
    warp_runtime_leave(prev);
    return rc;
}
#endif /* WASMOS_WASM_RUNTIME_WARP */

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
        return WASMOS_INVAL;
    }

    driver->manifest = *manifest;
    driver->wasm_module = nullptr;
    driver->owner_context_id = owner_context_id;
    driver->active = 0;
    driver->started = 0;
    driver->link_set = nullptr;
    /* The library array is borrowed for this call only (wasm_driver_manifest_t). */
    driver->manifest.libraries = nullptr;
    driver->manifest.library_count = 0;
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
        return WASMOS_NOMEM;
    }
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();

#ifdef WASMOS_WASM_RUNTIME_WARP
    /* A module that carries dylink.0 is a link set's main module, with or
     * without libraries (doc 41, "Loading at Spawn"): its imports bind over
     * the link set, not to the host calls alone. */
    dylink_module_t main_module;
    if (manifest->library_count != 0 ||
        (dylink_module_parse(manifest->module_bytes, manifest->module_size, &main_module) == 0 &&
         main_module.has_dylink)) {
        return wasm_driver_start_link_set(driver, manifest, owner_context_id, warp_ctx, prev);
    }
#endif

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
        const char* why = warp_aot_skip_reason(manifest->compiled_status);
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
            return WASMOS_ERR_APP_START_COMPILE;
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
            return WASMOS_ERR_APP_START_ADDRESS_SPACE;
        }
        vb::Span<uint8_t const> jit = mod->getCompiledBinary();
        uint8_t* linmem = mod->getLinearMemoryRegion(0, 0);
        int jit_rc = warp_mem_ring3_map_jit(user_root, jit.data(), jit.size());
        int lm_rc = warp_mem_ring3_map_linmem(user_root, linmem);
        if (jit_rc != 0 || lm_rc != 0) {
            klog_write("[warp-r3] dual-map failed\n");
            warp_mem_ring3_release_root(user_root);
            warp_r3_teardown(user_root, stack_phys);
            delete mod;
            warp_runtime_leave(prev);
            return WASMOS_ERR_APP_START_ADDRESS_SPACE;
        }
        driver->r3_user_root = user_root;
        driver->r3_stack_phys = stack_phys;
        driver->r3_linmem_base =
            WARP_R3_LINMEM_BASE + (reinterpret_cast<uint64_t>(linmem) & 0xFFFULL);
    }
#endif

    if (ipc_endpoint_create(owner_context_id, &driver->endpoint) != IPC_OK) {
        klog_write("[warp-driver] endpoint alloc failed\n");
#ifdef WASMOS_WASM_RUNTIME_WARP
        warp_mem_ring3_release_root(driver->r3_user_root);
        warp_r3_teardown(driver->r3_user_root, driver->r3_stack_phys);
        driver->r3_user_root = 0;
        driver->r3_stack_phys = 0;
        driver->r3_linmem_base = 0;
#endif
        delete mod;
        warp_runtime_leave(prev);
        return WASMOS_FULL;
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
#ifdef WASMOS_WASM_RUNTIME_WARP
    /* The libraries before the main module: their windows map its frames. */
    warp_bind_driver(driver->owner_pid, nullptr);
    warp_link_set_free(static_cast<WarpLinkSet*>(driver->link_set));
    driver->link_set = nullptr;
#endif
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

int wasm_driver_call(wasm_driver_t* driver, const char* name, uint32_t argc, uint32_t* argv) {
    if (!driver || !driver->active || !driver->wasm_module)
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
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
#ifdef WASMOS_WASM_RUNTIME_WARP
    /* The start function is a ring-3 call like the export (warp_driver_ensure_started),
     * so it runs after the release as well. */
    warp_driver_ring3_call_policy_t policy = warp_driver_ring3_call_policy_resolve(r3_root);
    if (policy.release_before_call) {
        warp_runtime_leave(prev);
        ksync_spinlock_unlock_noirq(&driver->lock);
        if (policy.clear_resched_before_call) {
            process_clear_resched();
        }
        int start_rc = warp_driver_ensure_started(driver, r3_root, r3_stack);
        if (start_rc != 0) {
            return start_rc;
        }
        return call_export_mod(module_of(driver), name, argc, argv, r3_root, r3_stack);
    }
#endif
    int start_rc = warp_driver_ensure_started(driver, r3_root, r3_stack);
    if (start_rc != 0) {
        warp_runtime_leave(prev);
#ifdef WASMOS_WASM_RUNTIME_WARP
        ksync_spinlock_unlock_noirq(&driver->lock);
#else
        ksync_spinlock_unlock(&driver->lock);
#endif
        return start_rc;
    }
#ifdef WASMOS_WASM_RUNTIME_WARP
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
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    uint32_t prev = warp_runtime_enter(driver->owner_pid);
#ifdef WASMOS_WASM_RUNTIME_WARP
    uint64_t r3_root = driver->r3_user_root;
    uint64_t r3_stack = driver->r3_stack_phys;
    if (r3_root) {
        /* pm_app_entry holds preempt_disable() (PREEMPT_GUARD) for ring-0
         * re-entrancy protection, but ring-3 WARP execution must be
         * timer-preemptible.  Drain the guard so:
         *  - the ring-0 part of ensure_started does not trigger watchdog stalls,
         *  - the ring-3 entries (the start function, then the export) run with
         *    preempt_disable_count=0, and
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
    int start_rc = warp_driver_ensure_started(driver, r3_root, r3_stack);
    if (start_rc != 0) {
        warp_runtime_leave(prev);
        return start_rc;
    }
    int rc = call_export_mod(module_of(driver), name, argc, argv, r3_root, r3_stack, out_result);
    warp_runtime_leave(prev);
    return rc;
}

} // extern "C"

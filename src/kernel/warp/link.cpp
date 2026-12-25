/* warp/link.cpp - WARP host-call registration (wasmos imports → vb::NativeSymbol).
 *
 * Host functions follow the WARP V1 import convention:
 *   ReturnType fn(TypedArgs..., void *ctx)
 * where ctx → WarpCallContext (module pointer + pid + boot_info).
 *
 * Memory pointer args: unlike wasm3's automatic `*` translation, WARP passes
 * raw i32 offsets.  Wrappers call ctx->module->getLinearMemoryRegion(off, n)
 * to bounds-check and get the host-side pointer.
 *
 * The per-pid IPC/FS side tables are owned here and are a separate copy from the
 * equivalent tables in wasm3/link.c; only one runtime is compiled into a kernel.
 *
 * The symbol table is generated from abi/hostcalls.yaml, so it carries every
 * host call whose `runtimes` list includes warp.  `env.strlen` is wasm3-only and
 * has no counterpart here; `wasi_snapshot_preview1.{proc_exit,random_get}` are
 * WARP-only and have no counterpart in wasm3/link.c.
 */

/* The WASMOS_SYMBOLS macro references static host functions by taking their
 * address.  Clang may not track this as an ODR-use and spuriously reports
 * them as unused when the reference is inside a nested macro expansion. */
#pragma clang diagnostic ignored "-Wunused-function"

#include <cstdint>
#include <cstring>
#include <array>

#include "../include/xfer_buffer.h"
#include "link_dma.h"
#include "link_ipc.h"
#include "link_rtc.h"

extern "C" {
#include "boot.h"
#include "cpu.h"
#include "warp/shim.h"
#include "block_buffer.h"
#include "hostcall_value.h"
#include "hostcall_ipc_info.h"
#include "hostcall_dl.h"
#include "ipc_guest_message.h"
#include "kenv.h"
#include "kpanic.h"
#include "hostcall_buffer.h"
#include "ipc.h"
#include "process.h"
#include "process_manager.h"
#include "list.h"
#include "hashmap.h"
#include "sync/spinlock.h"
#include "memory.h"
#include "physmap.h"
#include "physmem.h"
#include "thread.h"
#include "sched_event.h"
#include "warp_exception.h"
#include "futex.h"
#include "klog.h"
#include "arch/arch_io.h"
#include "irq.h"
#include "msi.h"
#include "pci_config.h"
#include "mmio.h"
#include "serial.h"
#include "capability.h"
#include "efi_rtc.h"
#include "wasmos_app.h"
#include "kernel_boot_runtime.h"
#include "io_region.h"
#include "timer.h"
#include "policy.h"
#include "linmem_slots.h"
#include "linmem_window_arena.h"
#include "paging.h"
#include "arch/warp_ring3_arch.h"
#include "hostcall_dma.h"
#include "phys_map.h"
#include "framebuffer.h"
#include "system_control.h"
#include "wasm_driver.h"
#include "wasmos_driver_abi.h"
#include "wasmos_status.h"
#include "cpu_local.h"
}

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/basedataoffsets.hpp"
#include "src/core/common/NativeSymbol.hpp"
#include "src/core/common/Span.hpp"
#include "src/core/common/function_traits.hpp"
#include "link.h"
#ifdef WASMOS_WASM_RUNTIME_WARP
#include "warp_ring3.h"
#include "syscall.h"
extern "C" int warp_mem_ring3_map_linmem(uint64_t user_root, uint8_t const* linmem_kernel_ptr);
extern "C" uint64_t warp_mem_alias_phys(uint64_t virt);
#endif

// ---------------------------------------------------------------------------
// Call context
// ---------------------------------------------------------------------------

struct WarpCallContext {
    vb::WasmModule* module;
    uint32_t pid;
    const boot_info_t* boot_info;
    /* The started driver of the pid's link set (warp_bind_driver), nullptr
     * for a module without one. */
    wasm_driver_t* driver;
};

static int warp_require_system_control_capability(uint32_t context_id);
#ifdef WASMOS_WASM_RUNTIME_WARP
static int warp_ring3_sync_user_range(WarpCallContext* ctx, uint32_t wasm_off, uint32_t size);
static int warp_ring3_sync_linmem_user_window(uint8_t* linmem_base);
#endif

// Per-process WARP call contexts, keyed by pid.  Backed by a growable hashmap
// (no fixed process-count bound): an entry is created when a process's module
// is bound and removed when the process exits (warp_ctx_release_pid), so the
// set tracks live processes 1:1.  Hashmap value addresses are stable for a
// key's lifetime (chaining + rehash relinks, never moves nodes), so the
// pointer handed to WasmModule::setContext() stays valid.  Pre-sized so the
// spawn hot path (which runs under the preempt-guard drain) does not rehash.
static hashmap_t g_ctx_map;

/* Guards the bucket arrays of every per-pid map in this file (g_ctx_map,
 * g_ipc_last_map, g_fs_peer_map, g_block_map). hashmap.h carries no lock, and
 * processes on different CPUs look up, insert and remove their own keys
 * concurrently: an insert that rehashes frees the bucket array a concurrent
 * lookup is walking. The lock covers the map operation only. A returned value
 * pointer stays valid without it for the pid's OWN use, because nodes never move
 * and a pid's entry is removed only by that pid's own reap (warp_release_pid). A
 * lookup that may race that reap (warp_block_pin_own, from another thread of the
 * process) must finish its use under the lock or pin what it needs. Taken before the kmem allocator
 * (hashmap_put) and the frame allocator (pin/free), neither of which calls back. */
static ksync_spinlock_t g_pid_maps_lock;

static void* pid_map_get(hashmap_t* map, uint32_t pid) {
    ksync_spinlock_lock(&g_pid_maps_lock);
    void* value = hashmap_get(map, pid);
    ksync_spinlock_unlock(&g_pid_maps_lock);
    return value;
}

static void* pid_map_put(hashmap_t* map, uint32_t pid) {
    ksync_spinlock_lock(&g_pid_maps_lock);
    void* value = hashmap_put(map, pid);
    ksync_spinlock_unlock(&g_pid_maps_lock);
    return value;
}

static void pid_map_remove(hashmap_t* map, uint32_t pid) {
    ksync_spinlock_lock(&g_pid_maps_lock);
    (void)hashmap_remove(map, pid);
    ksync_spinlock_unlock(&g_pid_maps_lock);
}

/* Look up the WARP call context for `pid` without creating one.  Returns nullptr for
 * pid 0 and for a pid whose module has not been bound (or was already released). */
static WarpCallContext* ctx_find(uint32_t pid) {
    if (pid == 0) {
        return nullptr;
    }
    return static_cast<WarpCallContext*>(pid_map_get(&g_ctx_map, pid));
}

/* ctx->module->getLinearMemoryRegion(offset, size) for a non-zero size, with
 * WARP's refusal as nullptr. WARP refuses a range it cannot commit (past the
 * module's maximum memory, past 4 GiB) by THROWING, and a host call reached
 * from a ring-3 guest runs with no exception checkpoint armed, where a throw
 * panics the kernel (warp/cxx_abi.cpp). So the probe runs under a checkpoint
 * armed for this one call, starting with no guards and an empty SJLJ stack,
 * and the checkpoint the thread had before -- armed by a ring-0 WARP call, or
 * not armed -- is restored afterwards either way. The refusal happens after
 * WARP's memory manager has returned, so the jump skips no lock or
 * allocation. */
static uint8_t* warp_linmem_probe(WarpCallContext* ctx, uint32_t offset, uint32_t size) {
    warp_exception_checkpoint_t* ckpt = warp_exception_get_checkpoint();
    const warp_exception_checkpoint_t outer = *ckpt;
    /* volatile: assigned after the setjmp and read after a possible jump
     * (arch/warp_jmp.h). */
    uint8_t* volatile ptr = nullptr;
    ckpt->guard_count = 0;
    ckpt->sjlj_top = nullptr;
    ckpt->active = 1;
    if (warp_setjmp(ckpt->jbuf) == 0) {
        ptr = ctx->module->getLinearMemoryRegion(offset, size);
    }
    *ckpt = outer;
    return ptr;
}

/* Kernel-side pointer for the guest linear-memory range [offset, offset+size).
 * `offset` is a wasm32 offset, never a host address; the returned pointer is a KERNEL
 * alias of those bytes, while a ring-3 guest reaches the same bytes at
 * WARP_R3_LINMEM_BASE plus the linear-memory base's own sub-page offset plus `offset`,
 * so this pointer is never what the guest sees.  It is borrowed and only valid until
 * something can move or extend linear memory (a later probe past the current end, or
 * warp_r3_memory_helper); re-fetch the base after any such call rather than caching it.
 * Returns nullptr when the context has no module or the range leaves linear memory.
 *
 * A range past WARP's live linear memory grows it here, which commits the new pages
 * on the kernel side. The ring-3 view of linear memory is brought up to the committed
 * size before the pointer is returned: the guest's bounds check reads the grown live
 * size and would otherwise reach a page that is committed but not mapped for ring 3,
 * faulting on bytes the host call just wrote. It is brought up on EVERY successful
 * lookup, not only on one that grew, because a publish that failed part-way leaves
 * the live size grown with pages unmapped and a retry of the same range grows
 * nothing; the publish is incremental, so an up-to-date view costs a lookup. */
static inline uint8_t* warp_mem(WarpCallContext* ctx, uint32_t offset, uint32_t size) {
    /* Use the full getLinearMemoryRegion(offset, size) path with non-zero size.
     * With LINEAR_MEMORY_BOUNDS_CHECKS=1, this triggers probe() →
     * ensureLinearSize() which zero-initialises newly-committed WASM pages.
     * When warp_mem is used to obtain a WRITE destination, the zeroing happens
     * BEFORE the write — so the written data overwrites the zeros safely.
     * Future probe() calls for those offsets then short-circuit (already
     * committed) without zeroing it again. */
    if (!ctx || !ctx->module)
        return nullptr;
#ifdef WASMOS_WASM_RUNTIME_WARP
    uint8_t* ptr = size ? warp_linmem_probe(ctx, offset, size)
                        : ctx->module->getLinearMemoryRegion(offset, size);
    uint8_t* base = ptr ? ctx->module->getLinearMemoryRegion(0, 0) : nullptr;
    if (base && warp_ring3_sync_linmem_user_window(base) != 0) {
        return nullptr;
    }
    return ptr;
#else
    return size ? warp_linmem_probe(ctx, offset, size)
                : ctx->module->getLinearMemoryRegion(offset, size);
#endif
}

/* Kernel-side pointer for a range that is already committed, bounded by the module's
 * DECLARED linear-memory size (pages << 16) and derived from a zero-size base probe.
 * Unlike warp_mem this cannot trigger ensureLinearSize, so it neither commits nor
 * zero-fills — which is the point at a mapped window, where a commit would overwrite
 * the mapped pages.  Use warp_mem for a range the guest may not have touched yet.
 * Returns nullptr when the module is absent or the range leaves declared memory. */
static inline uint8_t* warp_linear_mem_window(WarpCallContext* ctx, uint32_t offset,
                                              uint32_t size) {
    if (!ctx || !ctx->module) {
        return nullptr;
    }
    uint64_t mem_size = (uint64_t)ctx->module->getLinearMemorySizeInPages() << 16;
    if ((uint64_t)offset + (uint64_t)size > mem_size) {
        return nullptr;
    }
    uint8_t* base = ctx->module->getLinearMemoryRegion(0, 0);
    if (!base) {
        return nullptr;
    }
    return base + offset;
}

/* Resolve the call context for the host call now running.  The running process's own
 * bound context wins; otherwise `ctx_` is used, either as a registered context or —
 * for the ring-3 path, where the JIT hands over the module — as a vb::WasmModule*
 * whose setContext() value is the context.  Returns nullptr when neither resolves, and
 * every caller must treat that as "no guest memory reachable". */
static inline WarpCallContext* warp_call_ctx(void* ctx_) {
    WarpCallContext* cur = ctx_find(process_current_pid());
    if (cur && cur->module) {
        return cur;
    }
    auto* ctx = static_cast<WarpCallContext*>(ctx_);
    if (!ctx) {
        return nullptr;
    }
    if (ctx == ctx_find(ctx->pid)) {
        return ctx;
    }
    auto* module = static_cast<vb::WasmModule*>(ctx_);
    return static_cast<WarpCallContext*>(module->getContext());
}

static int warp_require_io_capability(uint32_t context_id, uint16_t port, uint32_t width);

// ---------------------------------------------------------------------------
// Per-PID IPC last-message slots (mirrors wasm3/link.c state)
// ---------------------------------------------------------------------------

/* Per-pid IPC last-message slots, keyed by pid in a growable hashmap (no fixed
 * process-count bound).  Created on first use for a pid and removed on exit via
 * warp_release_pid.  Value addresses are stable for a key's lifetime. */
static hashmap_t g_ipc_last_map;

static hashmap_t g_fs_peer_map;

static void warp_block_slots_init(void);

/* Create the per-pid IPC last-message, FS-peer and block-DMA tables.  Called once from
 * warp_link_init; the tables grow on demand and entries are dropped by
 * warp_release_pid. */
static void warp_ipc_slots_init(void) {
    hashmap_init(&g_ipc_last_map, sizeof(WarpIpcLastSlot), 64);
    hashmap_init(&g_fs_peer_map, sizeof(WarpFsPeerSlot), 64);
    warp_block_slots_init();
}

WarpIpcLastSlot* warp_ipc_slot_for_pid(uint32_t pid) {
    if (!pid)
        return nullptr;
    auto* slot = static_cast<WarpIpcLastSlot*>(pid_map_put(&g_ipc_last_map, pid));
    if (slot)
        slot->pid = pid;
    return slot;
}

WarpFsPeerSlot* warp_fs_peer_slot_for_pid(uint32_t pid) {
    if (!pid) {
        return nullptr;
    }
    auto* slot = static_cast<WarpFsPeerSlot*>(pid_map_put(&g_fs_peer_map, pid));
    if (slot)
        slot->pid = pid;
    return slot;
}

/* Counterpart of wasm3/link.c's current_process_context(): 0 with *out set to
 * the calling process's context id, or -1 when there is no current process. */
int warp_current_context_id(uint32_t* out) {
    uint32_t pid = process_current_pid();
    process_t* proc = process_get(pid);
    if (!proc || !out)
        return -1;
    *out = proc->context_id;
    return 0;
}

/* NUL-terminated string equality; 0 for a null argument.  Currently unreferenced — the
 * -Wunused-function suppression at the top of this file hides that. */
static int warp_process_name_eq(const char* a, const char* b) {
    if (!a || !b) {
        return 0;
    }
    while (*a && *b) {
        if (*a != *b) {
            return 0;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

uint8_t warp_dbg_ipc_trace_process(process_t* proc) {
    (void)proc;
    return 0;
}

// ---------------------------------------------------------------------------
// Host call wrappers — console (the IPC wrappers live in warp/link_ipc.cpp)
// ---------------------------------------------------------------------------

static uint32_t warp_console_read(uint32_t buf_offset, uint32_t len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)len <= 0)
        return (uint32_t)WASMOS_INVAL;
    uint8_t* buf = warp_mem(ctx, buf_offset, 1);
    if (!buf)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint8_t ch = 0;
    int rc = serial_read_char(&ch);
    if (rc <= 0)
        return (uint32_t)rc;
    *buf = ch;
    return 1;
}

/* hostcalls.yaml `console_write`.  Relays `len` bytes of guest memory at `buf_offset`
 * to the caller's controlling text slot, or to the kernel log when it has none
 * (console_write_slot), waiting for the vt when its console ring is full; the guest buffer
 * is read-only to this call.  Returns 0 on success, 0 for len == 0 (a no-op, not a
 * failure), WASMOS_INVAL for a negative `len`, and WASMOS_ERR_KERNEL_BAD_POINTER when the
 * range leaves the caller's linear memory. */
static uint32_t warp_console_write(uint32_t buf_offset, uint32_t len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)len < 0)
        return (uint32_t)WASMOS_INVAL;
    if (len == 0)
        return 0; /* nothing to write is not a failure */
    uint8_t* buf = warp_mem(ctx, buf_offset, len);
    if (!buf)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    /* console_write_slot may park the thread until the vt drains the console
     * ring, as a blocking receive does; the guest buffer is only read. */
    console_write_slot(process_current_ctty(), reinterpret_cast<const char*>(buf), len);
    return 0;
}

// ---------------------------------------------------------------------------
// Host call wrappers — process / scheduler
// ---------------------------------------------------------------------------

static uint32_t warp_proc_exit(uint32_t code, void* ctx_) {
    (void)ctx_;
    process_t* proc = process_get(process_current_pid());
    if (proc) {
        process_set_exit_status(proc, static_cast<int32_t>(code));
        process_yield(PROCESS_RUN_EXITED);
    }
    return 0;
}

/* Terminate the caller with `code` and `reason` (one it may record itself,
 * process_exit_reason_self_ok); does not return then. Any other reason returns
 * WASMOS_ERR_PROC_PM_BAD_EXIT_REASON to the caller. */
static uint32_t warp_proc_exit_reason(uint32_t code, uint32_t reason, void* ctx_) {
    (void)ctx_;
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    }
    if (!process_exit_reason_self_ok(proc, reason)) {
        return (uint32_t)WASMOS_ERR_PROC_PM_BAD_EXIT_REASON;
    }
    process_set_exit(proc, static_cast<int32_t>(code), reason);
    process_yield(PROCESS_RUN_EXITED);
    return 0;
}

/* wasi_snapshot_preview1.proc_exit — registered under WARP only; wasm3 links no WASI
 * imports.  Same effect as warp_proc_exit with a void WASM signature. */
static void warp_wasi_proc_exit(uint32_t code, void* ctx_) {
    (void)warp_proc_exit(code, ctx_);
}

/* wasi_snapshot_preview1.random_get — registered under WARP only.  Fills `len` bytes of
 * guest memory at `buf_offset` from the CPU's random-number instruction (cpu.h,
 * cpu_random_fill).  Guest toolchains call it unasked -- Rust std's HashMap seeds, Zig
 * std.crypto.random, Go crypto/rand -- so a CPU with no such instruction fails the call
 * rather than answering predictable bytes as success.  Returns 0 on success and for
 * len == 0, WASMOS_ERR_KERNEL_BAD_POINTER for a range outside the caller's linear memory,
 * and WASMOS_UNSUPPORTED when the CPU cannot supply the bytes. */
static uint32_t warp_wasi_random_get(uint32_t buf_offset, uint32_t len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if (len == 0) {
        return 0;
    }
    uint8_t* buf = warp_mem(ctx, buf_offset, len);
    if (!buf) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (cpu_random_fill(buf, len) != 0) {
        return (uint32_t)WASMOS_UNSUPPORTED;
    }
    return 0;
}

/* hostcalls.yaml `proc_notify_ready`: mark the calling process initialised so a waiting
 * spawner is released.  Returns 0 unconditionally, including when there is no current
 * process. */
static uint32_t warp_proc_notify_ready(void* ctx_) {
    (void)ctx_;
    process_t* proc = process_get(process_current_pid());
    if (proc)
        process_notify_ready(proc);
    return 0;
}

/* hostcalls.yaml `sched_yield`: give the CPU up voluntarily.  Blocks the caller only
 * until the scheduler picks it again; returns 0. */
static uint32_t warp_sched_yield(void* ctx_) {
    (void)ctx_;
    process_yield(PROCESS_RUN_YIELDED);
    return 0;
}

/* hostcalls.yaml `sched_sleep_ms`: block for at least `ms` milliseconds
 * (sched_sleep_ms in sched_event.h). The argument is the guest's i32, so a
 * negative one arrives with its top bit set. */
static uint32_t warp_sched_sleep_ms(uint32_t ms, void* ctx_) {
    (void)ctx_;
    if ((int32_t)ms < 0) {
        return (uint32_t)WASMOS_INVAL;
    }
    sched_sleep_ms(ms);
    return 0;
}

/* hostcalls.yaml `dl_load` (docs/architecture/41-dynamic-libraries.md,
 * "dlopen"): the request at `req_off` is read once into kernel memory; a
 * library the link set has loaded is answered by handle, one asked about with
 * buffer_id 0 is answered missing, any other is copied
 * out of the caller's transfer buffer `buffer_id` (owned, or lent READ) into
 * kernel pages the link set keeps once it is linked. The answer is written
 * back only on success. */
static uint32_t warp_dl_load(uint32_t buffer_id, uint32_t size, uint32_t req_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    hostcall_dl_load_t req;
    uint8_t* req_g = ctx ? static_cast<uint8_t*>(warp_mem(ctx, req_off, sizeof(req))) : nullptr;
    if (!req_g) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    __builtin_memcpy(&req, req_g, sizeof(req));
    req.status = HOSTCALL_DL_LOADED;
    req.handle = 0;
    req.needed_len = 0;
    req.start = 0;
    req.relocs = 0;
    req.ctors = 0;
    __builtin_memset(req.needed, 0, sizeof(req.needed));
    uint32_t handle = 0;
    int32_t rc = wasm_driver_dl_lookup(ctx->driver, &req, &handle);
    if (rc == 0 && handle != 0u) {
        req.handle = handle;
    } else if (rc == 0 && buffer_id == 0u) {
        /* Only asked: the library itself is what is missing. */
        __builtin_memcpy(req.needed, req.soname, req.soname_len);
        req.needed_len = req.soname_len;
        req.status = HOSTCALL_DL_NEED_LIBRARY;
    } else if (rc == 0) {
        uint32_t context_id = 0;
        xfer_buffer_t desc = {};
        if ((int32_t)buffer_id <= 0 || size == 0u) {
            rc = WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
        } else if (warp_current_context_id(&context_id) != 0) {
            rc = WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
        } else {
            rc = xfer_buffer_describe(buffer_id, BUFFER_KIND_TRANSFER, context_id, &desc);
        }
        if (rc == 0 && !xfer_buffer_can_access(&desc, context_id, BUFFER_BORROW_READ)) {
            rc = WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
        }
        if (rc == 0 && size > desc.size_bytes) {
            rc = WASMOS_ERR_XFER_BUFFER_RANGE;
        }
        uint64_t src = rc == 0 ? xfer_buffer_object_phys(&desc) : 0u;
        if (rc == 0 && src == 0u) {
            rc = WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
        }
        uint64_t pages = ((uint64_t)size + 4095u) / 4096u;
        uint64_t phys = rc == 0 ? pfa_alloc_pages(pages) : 0u;
        if (rc == 0 && phys == 0u) {
            rc = WASMOS_NOMEM;
        }
        if (rc == 0) {
            __builtin_memcpy(phys_to_virt(phys), phys_to_virt(src), size);
            /* The pages are the driver's from here (hostcall_dl.h). */
            rc = wasm_driver_dl_load(ctx->driver, phys, pages, size, &req);
        }
    }
    if (rc != 0) {
        return (uint32_t)rc;
    }
    /* Resolved again: loading the library may have grown the memory. */
    req_g = static_cast<uint8_t*>(warp_mem(ctx, req_off, sizeof(req)));
    if (!req_g) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    __builtin_memcpy(req_g, &req, sizeof(req));
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (warp_ring3_sync_user_range(ctx, req_off, sizeof(req)) != 0) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
#endif
    return 0;
}

/* hostcalls.yaml `dl_sym`: the name, at most HOSTCALL_DL_SYMBOL_MAX bytes, is
 * copied into kernel memory before the lookup, which may grow the table; the
 * value is written only on success. */
static uint32_t warp_dl_sym(uint32_t handle, uint32_t name_off, uint32_t name_len, uint32_t out_off,
                            void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    const uint8_t* name_g = ctx && name_len != 0u
                                ? static_cast<const uint8_t*>(warp_mem(ctx, name_off, name_len))
                                : nullptr;
    if (!name_g || !warp_mem(ctx, out_off, 4u)) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (name_len > HOSTCALL_DL_SYMBOL_MAX) {
        return (uint32_t)WASMOS_ERR_DL_BAD_REQUEST;
    }
    auto* name = new uint8_t[name_len];
    if (!name) {
        return (uint32_t)WASMOS_NOMEM;
    }
    __builtin_memcpy(name, name_g, name_len);
    uint32_t value = 0;
    int32_t rc = wasm_driver_dl_sym(ctx->driver, handle, name, name_len, &value);
    delete[] name;
    if (rc != 0) {
        return (uint32_t)rc;
    }
    auto* out_g = static_cast<uint8_t*>(warp_mem(ctx, out_off, 4u));
    if (!out_g) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    __builtin_memcpy(out_g, &value, 4u);
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (warp_ring3_sync_user_range(ctx, out_off, 4u) != 0) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
#endif
    return 0;
}

static uint32_t warp_sched_current_pid(void* ctx_) {
    (void)ctx_;
    return (uint32_t)process_current_pid();
}

static uint32_t warp_thread_gettid(void* ctx_) {
    (void)ctx_;
    return (uint32_t)thread_current_tid();
}

// ---------------------------------------------------------------------------
// Host call wrappers — futex
// ---------------------------------------------------------------------------

static uint32_t warp_futex_wait(uint32_t addr_off, uint32_t val, uint32_t timeout_ms, void* ctx_) {
    /* futex_wait takes the raw WASM linear-memory offset, not a host pointer. */
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        /* Named, not a bare -1: futex_wait's own returns are packed codes, and
         * a guest cannot act on a value it cannot tell apart from a timeout. */
        return (uint32_t)IPC_ERR_INVALID;
    (void)ctx;
    return (uint32_t)futex_wait(addr_off, val, timeout_ms, context_id);
}

/* hostcalls.yaml `futex_wake`.  `addr_off` is a raw guest linear-memory offset — the
 * futex table keys on the (context, offset) pair, so no host pointer is derived and the
 * offset is not dereferenced here.  Returns the number of waiters actually woken (0 if
 * none), or WASMOS_ERR_KERNEL_NO_CALLER when the caller's context cannot be resolved. */
static uint32_t warp_futex_wake(uint32_t addr_off, uint32_t count, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    (void)ctx;
    return (uint32_t)futex_wake(addr_off, count, context_id);
}

// ---------------------------------------------------------------------------
// IPC select set operations
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// FS shared buffer
// ---------------------------------------------------------------------------

static uint32_t warp_xfer_buffer_size(void* ctx_) {
    (void)ctx_;
    return (uint32_t)xfer_buffer_size(BUFFER_KIND_TRANSFER);
}

/* hostcalls.yaml `fs_endpoint`: the endpoint of whichever service currently holds the
 * FS registration.  Returns that endpoint id, or WASMOS_NOENT before any FS service has
 * registered.  The value can change across calls, so it is not cacheable for the life
 * of the process. */
static uint32_t warp_fs_endpoint(void* ctx_) {
    (void)ctx_;
    uint32_t ep = process_manager_fs_endpoint();
    /* no FS service has registered yet */
    return (ep == IPC_ENDPOINT_NONE) ? (uint32_t)WASMOS_NOENT : ep;
}

/* hostcalls.yaml `xfer_buffer_read`: copy `len` bytes out of transfer buffer
 * `buffer_id` starting at `offset` into guest memory at `ptr_off`.  The caller must be
 * the owner or a borrower holding BUFFER_BORROW_READ.  Returns 0 on success and for
 * len == 0, otherwise a negative WASMOS_ERR_XFER_BUFFER_* code.  Under ring 3 the copy
 * lands in the kernel alias first and the destination pages are then re-published into
 * the guest's own root, so the guest sees them without a further sync. */
static uint32_t warp_xfer_buffer_read(uint32_t buffer_id, uint32_t ptr_off, uint32_t len,
                                      uint32_t offset, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    if ((int32_t)buffer_id <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    /* A zero-length transfer is a no-op success; there is nothing to move, so
     * there is nothing to fail. The checks run in wasm3's order (link.c), so a
     * bad call gets the same code from either runtime. */
    if (!len)
        return 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    /* Look up the object the caller named; describe confirms owner-or-borrower
     * access, can_access confirms the READ right for this operation. */
    xfer_buffer_t desc = {};
    int rc = xfer_buffer_describe(buffer_id, BUFFER_KIND_TRANSFER, context_id, &desc);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    if (!xfer_buffer_can_access(&desc, context_id, BUFFER_BORROW_READ))
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    /* The guest's i32 arguments arrive as raw words; reinterpreting them
     * signed is what makes offset -1 a refusal rather than 0xFFFFFFFF. */
    rc = xfer_buffer_check_copy_range((int32_t)offset, (int32_t)len, desc.size_bytes);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    uint8_t* wasm_ptr = warp_mem(ctx, ptr_off, len);
    if (!wasm_ptr)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_RANGE;
    uint64_t phys = xfer_buffer_object_phys(&desc);
    if (!phys)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    const uint8_t* src = static_cast<const uint8_t*>(phys_to_virt(phys));
    __builtin_memcpy(wasm_ptr, src + offset, len);
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (warp_ring3_sync_user_range(ctx, ptr_off, len) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_RANGE;
#endif
    return (uint32_t)WASMOS_ERR_NONE;
}

/* hostcalls.yaml `xfer_buffer_write`: the reverse direction, requiring
 * BUFFER_BORROW_WRITE.  Reads `len` bytes of guest memory at `ptr_off` into the buffer
 * at `offset`.  Returns 0 on success and for len == 0, otherwise a negative
 * WASMOS_ERR_XFER_BUFFER_* code.  No ring-3 republish is needed: the destination is the
 * buffer object, not guest memory. */
static uint32_t warp_xfer_buffer_write(uint32_t buffer_id, uint32_t ptr_off, uint32_t len,
                                       uint32_t offset, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    if ((int32_t)buffer_id <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    /* A zero-length transfer is a no-op success; there is nothing to move, so
     * there is nothing to fail. The checks run in wasm3's order (link.c), so a
     * bad call gets the same code from either runtime. */
    if (!len)
        return 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    xfer_buffer_t desc = {};
    int rc = xfer_buffer_describe(buffer_id, BUFFER_KIND_TRANSFER, context_id, &desc);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    if (!xfer_buffer_can_access(&desc, context_id, BUFFER_BORROW_WRITE))
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    /* The guest's i32 arguments arrive as raw words; reinterpreting them
     * signed is what makes offset -1 a refusal rather than 0xFFFFFFFF. */
    rc = xfer_buffer_check_copy_range((int32_t)offset, (int32_t)len, desc.size_bytes);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    uint8_t* wasm_ptr = warp_mem(ctx, ptr_off, len);
    if (!wasm_ptr)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_RANGE;
    uint64_t phys = xfer_buffer_object_phys(&desc);
    if (!phys)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    uint8_t* dst = static_cast<uint8_t*>(phys_to_virt(phys));
    __builtin_memcpy(dst + offset, wasm_ptr, len);
    return (uint32_t)WASMOS_ERR_NONE;
}

// ---------------------------------------------------------------------------
// Generic shared buffer acquire/borrow/release/unborrow (stateless id ABI,
// mirroring wasm3 link.c)
// ---------------------------------------------------------------------------

/* Whether the calling context may own/lend transfer buffers. Owning a transfer
 * buffer is like opening a file descriptor: any real process may acquire, borrow
 * and release one. DMA is gated separately at dma_map_borrow
 * (warp_require_dma_capability); mirrors wasm3's wasm_buffer_role_allowed. */
static int warp_buffer_role_allowed(uint32_t context_id, process_t* proc) {
    (void)context_id;
    return proc != nullptr;
}

/* hostcalls.yaml `buffer_acquire`.  Acquire a buffer of `kind` (only
 * BUFFER_KIND_TRANSFER is accepted) with at least `minimum_size` bytes; the caller
 * becomes its owner and must release it.  `minimum_size` is a floor, not the resulting
 * capacity: the object may be larger, and its actual extent is what xfer_buffer_describe
 * reports.  Returns the new buffer_id, or a negative WASMOS_ERR_XFER_BUFFER_* code. */
static uint32_t warp_buffer_acquire(uint32_t kind, uint32_t minimum_size, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    process_t* proc = process_get(process_current_pid());
    if (kind != (uint32_t)BUFFER_KIND_TRANSFER)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    if ((int32_t)minimum_size <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_SIZE;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    if (!warp_buffer_role_allowed(context_id, proc))
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    xfer_buffer_owner_t owner;
    int rc = xfer_buffer_acquire(kind, context_id, minimum_size, &owner);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    return owner.buffer.buffer_id;
}

/* Owner-driven grant: the caller must own buffer_id and names the grantee by an
 * endpoint it owns. Assigns the grantee `flags` rights and returns the borrow_id
 * (the grantee's handle). Mirrors wasm3's wasm_buffer_borrow_impl. */
static uint32_t warp_buffer_borrow(uint32_t kind, uint32_t grantee_ep, uint32_t buffer_id,
                                   uint32_t flags, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0, grantee_context = 0;
    process_t* proc = process_get(process_current_pid());
    if (kind != (uint32_t)BUFFER_KIND_TRANSFER)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    if ((int32_t)buffer_id <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    if (flags == 0 || (flags & ~0x3u) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    if (!warp_buffer_role_allowed(context_id, proc))
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    if (ipc_endpoint_owner(grantee_ep, &grantee_context) != IPC_OK || grantee_context == 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    xfer_buffer_t key = {kind, buffer_id, 0u};
    xfer_buffer_owner_t owner;
    int rc = xfer_buffer_get_owned(&key, context_id, &owner); /* caller must be owner */
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    xfer_buffer_borrow_t out;
    rc = xfer_buffer_borrow(&owner, grantee_context, flags, &out);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    return out.borrow_id;
}

/* reborrow: a current borrower extends a rights-narrowed sub-grant of its own
 * borrow (borrow_id) to the context that owns grantee_ep. Mirrors wasm3's
 * wasm_buffer_reborrow_impl. */
static uint32_t warp_buffer_reborrow(uint32_t kind, uint32_t grantee_ep, uint32_t borrow_id,
                                     uint32_t flags, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0, grantee_context = 0;
    if (kind != (uint32_t)BUFFER_KIND_TRANSFER)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    if ((int32_t)borrow_id <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    if (flags == 0 || (flags & ~0x3u) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    if (ipc_endpoint_owner(grantee_ep, &grantee_context) != IPC_OK || grantee_context == 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    xfer_buffer_borrow_t upstream;
    int rc =
        xfer_buffer_get_borrowed(borrow_id, context_id, &upstream, 0); /* caller must be borrower */
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    xfer_buffer_borrow_t out;
    rc = xfer_buffer_reborrow(&upstream, grantee_context, flags, &out);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    return out.borrow_id;
}

/* hostcalls.yaml `buffer_release`: the OWNER drops `buffer_id` and its backing.  A
 * borrower cannot release; it gets WASMOS_ERR_XFER_BUFFER_NO_ACCESS from the ownership
 * lookup.  Returns 0 on success, otherwise a negative WASMOS_ERR_XFER_BUFFER_* code. */
static uint32_t warp_buffer_release(uint32_t kind, uint32_t buffer_id, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    process_t* proc = process_get(process_current_pid());
    if (kind != (uint32_t)BUFFER_KIND_TRANSFER)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    if ((int32_t)buffer_id <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    if (!warp_buffer_role_allowed(context_id, proc))
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    xfer_buffer_t key = {kind, buffer_id, 0u};
    xfer_buffer_owner_t owner;
    int rc = xfer_buffer_get_owned(&key, context_id, &owner);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    return (uint32_t)xfer_buffer_release_owned(&owner);
}

/* unborrow: the GRANTOR (lender) of a (re)borrow drops it (owner-push) — resolved
 * via get_lent, not get_borrowed. Mirrors wasm3's wasm_buffer_unborrow_impl. */
static uint32_t warp_buffer_unborrow(uint32_t borrow_id, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)borrow_id <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    xfer_buffer_borrow_t borrow;
    int rc = xfer_buffer_get_lent(borrow_id, context_id, &borrow);
    if (rc != WASMOS_ERR_NONE)
        return (uint32_t)rc;
    return (uint32_t)xfer_buffer_unborrow(&borrow);
}

// ---------------------------------------------------------------------------
// Block DMA buffer
// ---------------------------------------------------------------------------

#define WARP_BLOCK_BUF_PAGES 2u /* 8 KB block buffer per process */
/* Exclusive physical limit for a block buffer: its address must pass
 * block_buffer_check_phys (bit 31 clear, so it fits the i32 the host call returns). */
#define WARP_BLOCK_BUF_PHYS_LIMIT BLOCK_BUFFER_PHYS_LIMIT

struct WarpBlockSlot {
    uint32_t pid;
    uint64_t phys;
    uint32_t map_off;
};

/* Per-pid block DMA slots, keyed by pid in a growable hashmap (no fixed
 * process-count bound).  Created on first use and removed on exit via
 * warp_release_pid. */
static hashmap_t g_block_map;

/* Create the per-pid block-DMA slot table.  Called from warp_ipc_slots_init. */
static void warp_block_slots_init(void) {
    hashmap_init(&g_block_map, sizeof(WarpBlockSlot), 64);
}

/* Find or allocate a block slot for this PID (used by block_buffer_phys). */
static WarpBlockSlot* warp_block_slot(uint32_t pid) {
    if (!pid)
        return nullptr;
    auto* s = static_cast<WarpBlockSlot*>(pid_map_put(&g_block_map, pid));
    if (s)
        s->pid = pid;
    return s;
}
/* Pins the CALLER's block buffer when `phys` is its address, and returns
 * WASMOS_OK; WASMOS_ERR_BLOCK_NOT_OWNER otherwise -- whether `phys` names
 * another process's buffer, no buffer at all, or the caller has none, since an
 * answer that told those apart would let a caller find other processes'
 * buffers by probing. A block buffer is reachable only by the process it
 * belongs to (abi/hostcalls.yaml `block_buffer_copy`); its address is not an
 * authorization (docs/architecture/12-dma-transfers.md). The pin is taken
 * under g_pid_maps_lock, which warp_release_pid holds to remove the slot. */
static wasmos_error_code_t warp_block_pin_own(uint32_t pid, uint64_t phys) {
    wasmos_error_code_t rc = WASMOS_ERR_BLOCK_NOT_OWNER;
    if (pid == 0 || phys == 0)
        return rc;
    ksync_spinlock_lock(&g_pid_maps_lock);
    auto* s = static_cast<WarpBlockSlot*>(hashmap_get(&g_block_map, pid));
    if (s && s->phys != 0 && s->phys == phys) {
        pfa_pin_pages(phys, WARP_BLOCK_BUF_PAGES);
        rc = WASMOS_OK;
    }
    ksync_spinlock_unlock(&g_pid_maps_lock);
    return rc;
}

static void warp_block_unpin(uint64_t phys) {
    pfa_free_pages(phys, WARP_BLOCK_BUF_PAGES);
}

/* hostcalls.yaml `block_buffer_phys`: physical base of this process's private 8 KiB
 * block buffer, allocated on first call and freed by warp_release_pid.  This backend
 * allocates below WARP_BLOCK_BUF_PHYS_LIMIT (512 MiB on x86_64, inside ATA's 32-bit DMA
 * range); the wasm3 backend uses BLOCK_BUFFER_PHYS_LIMIT (2 GiB), so a guest cannot
 * assume the address is in the low 512 MiB.
 * Returns the address as a u32 — it shares one signed i32 with the error codes, which
 * is why block_buffer_check_phys asserts bit 31 stays clear instead of trusting the
 * allocator's pool.  Errors are WASMOS_ERR_BLOCK_NO_SLOT / NO_BACKING / ABOVE_4G. */
static uint32_t warp_block_buffer_phys(void* ctx_) {
    (void)ctx_;
    uint32_t pid = process_current_pid();
    auto* slot = warp_block_slot(pid);
    if (!slot)
        return (uint32_t)WASMOS_ERR_BLOCK_NO_SLOT;
    if (!slot->phys) {
        slot->phys = pfa_alloc_pages_below(WARP_BLOCK_BUF_PAGES, WARP_BLOCK_BUF_PHYS_LIMIT);
        if (!slot->phys)
            return (uint32_t)WASMOS_ERR_BLOCK_NO_BACKING;
    }
    wasmos_error_code_t phys_rc = block_buffer_check_phys(slot->phys);
    if (phys_rc != WASMOS_OK)
        return (uint32_t)phys_rc;
    return (uint32_t)slot->phys;
}

/* hostcalls.yaml `block_buffer_copy`: copy `len` bytes out of the caller's own block
 * buffer, named by its physical address `phys`, from `offset`, into guest memory at
 * `ptr_off`.  Returns 0 on success, WASMOS_ERR_BLOCK_NOT_OWNER when `phys` is not the
 * caller's buffer, WASMOS_ERR_BLOCK_RANGE when [offset, offset+len) leaves the 8 KiB
 * buffer, or WASMOS_ERR_KERNEL_BAD_POINTER for a guest range outside linear memory. */
static uint32_t warp_block_buffer_copy(uint32_t phys, uint32_t ptr_off, uint32_t len,
                                       uint32_t offset, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    /* 64-bit, via the shared check: `offset + len` in 32 bits wraps, and a
     * wrapped sum passed the old bound while naming a byte outside the buffer. */
    wasmos_error_code_t range_rc =
        block_buffer_check_range(offset, len, (uint64_t)WARP_BLOCK_BUF_PAGES * 4096ULL);
    if (range_rc != WASMOS_OK)
        return (uint32_t)range_rc;
    uint8_t* wasm_ptr = warp_mem(ctx, ptr_off, len);
    if (!wasm_ptr)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    wasmos_error_code_t own_rc = warp_block_pin_own(process_current_pid(), (uint64_t)phys);
    if (own_rc != WASMOS_OK)
        return (uint32_t)own_rc;
    uint8_t* buf = static_cast<uint8_t*>(phys_to_virt((uint64_t)phys));
    __builtin_memcpy(wasm_ptr, buf + offset, len);
    warp_block_unpin((uint64_t)phys);
    return 0;
}

/* hostcalls.yaml `block_buffer_write`: the reverse direction of warp_block_buffer_copy,
 * with the same ownership and range rules and return codes. */
static uint32_t warp_block_buffer_write(uint32_t phys, uint32_t ptr_off, uint32_t len,
                                        uint32_t offset, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    /* 64-bit, via the shared check: `offset + len` in 32 bits wraps, and a
     * wrapped sum passed the old bound while naming a byte outside the buffer. */
    wasmos_error_code_t range_rc =
        block_buffer_check_range(offset, len, (uint64_t)WARP_BLOCK_BUF_PAGES * 4096ULL);
    if (range_rc != WASMOS_OK)
        return (uint32_t)range_rc;
    uint8_t* wasm_ptr = warp_mem(ctx, ptr_off, len);
    if (!wasm_ptr)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    wasmos_error_code_t own_rc = warp_block_pin_own(process_current_pid(), (uint64_t)phys);
    if (own_rc != WASMOS_OK)
        return (uint32_t)own_rc;
    uint8_t* buf = static_cast<uint8_t*>(phys_to_virt((uint64_t)phys));
    __builtin_memcpy(buf + offset, wasm_ptr, len);
    warp_block_unpin((uint64_t)phys);
    return 0;
}

// ---------------------------------------------------------------------------
// I/O port access
// ---------------------------------------------------------------------------

/* Region-addressed device register access. The driver supplies (region,
 * offset), never an absolute port or address, so it cannot express an access
 * outside the window its spawn profile granted -- the kernel owns the base.
 * `region` indexes those windows in declaration order; io_region_read/write
 * (io_region.h) resolve it and perform the port or memory-mapped access.
 * Failures propagate the specific WASMOS_ERR_IO_* reason rather than
 * collapsing to one value: "no such region" and "offset past the end" are
 * different bugs. */

/* Reads return the datum through linear memory, not as the result: a 32-bit
 * register read can legitimately be 0xFFFFFFFF and must stay distinguishable
 * from a failure code. */
static uint32_t warp_io_region_read(uint32_t region, uint32_t offset, uint32_t out_off, void* ctx_,
                                    uint32_t width) {
    auto* ctx = warp_call_ctx(ctx_);
    uint8_t* raw = warp_mem(ctx, out_off, sizeof(uint32_t));
    uint32_t context_id = 0;
    uint32_t value = 0;
    int rc = 0;
    if (!raw)
        return (uint32_t)WASMOS_ERR_IO_OUT_OF_WINDOW;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    rc = io_region_read(context_id, region, offset, width, &value);
    if (rc != 0)
        return (uint32_t)rc;
    __builtin_memcpy(raw, &value, sizeof(value));
    return 0;
}

/* Writes the low `width` bytes of `value`; excess high bits are masked off
 * rather than refused. */
static uint32_t warp_io_region_write(uint32_t region, uint32_t offset, uint32_t value,
                                     uint32_t width) {
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    return (uint32_t)io_region_write(context_id, region, offset, width, value);
}

/* hostcalls.yaml `io_region_in8/16/32`: read from the caller's granted register
 * window `region` at `offset`, storing the datum at guest offset `out_off` (1, 2
 * and 4 bytes respectively, all written through a 4-byte scratch).  Returns 0 on
 * success, otherwise a negative WASMOS_ERR_IO_* code. */
static uint32_t warp_io_region_in8(uint32_t region, uint32_t offset, uint32_t out_off, void* ctx_) {
    return warp_io_region_read(region, offset, out_off, ctx_, 1u);
}
static uint32_t warp_io_region_in16(uint32_t region, uint32_t offset, uint32_t out_off,
                                    void* ctx_) {
    return warp_io_region_read(region, offset, out_off, ctx_, 2u);
}
static uint32_t warp_io_region_in32(uint32_t region, uint32_t offset, uint32_t out_off,
                                    void* ctx_) {
    return warp_io_region_read(region, offset, out_off, ctx_, 4u);
}
/* hostcalls.yaml `io_region_out8/16/32`: write the low 8, 16 or 32 bits of `value` to
 * the caller's granted register window `region` at `offset`.  Returns 0 on success,
 * otherwise a negative WASMOS_ERR_IO_* code. */
static uint32_t warp_io_region_out8(uint32_t region, uint32_t offset, uint32_t value, void* ctx_) {
    (void)ctx_;
    return warp_io_region_write(region, offset, value, 1u);
}
static uint32_t warp_io_region_out16(uint32_t region, uint32_t offset, uint32_t value, void* ctx_) {
    (void)ctx_;
    return warp_io_region_write(region, offset, value, 2u);
}
static uint32_t warp_io_region_out32(uint32_t region, uint32_t offset, uint32_t value, void* ctx_) {
    (void)ctx_;
    return warp_io_region_write(region, offset, value, 4u);
}

/* See the wasm3 shims: the whole port-read family reports its value through
 * `out` and its outcome through the return. */
static uint32_t warp_io_in8(uint32_t port, uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    /* Split from the capability check so a guest gets the same code here
     * as from wasm3: an out-of-range port is BAD_PORT, not "not authorized". */
    if (port > 0xFFFF) {
        return (uint32_t)WASMOS_ERR_IO_BAD_PORT;
    }
    if (warp_current_context_id(&context_id) != 0 ||
        warp_require_io_capability(context_id, (uint16_t)port, 1u) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    uint8_t* out = reinterpret_cast<uint8_t*>(warp_mem(ctx, out_off, sizeof(uint8_t)));
    if (!out) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (arch_port_in8((uint16_t)port, out) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NO_PORT_SPACE;
    }
    return 0;
}
static uint32_t warp_io_in16(uint32_t port, uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    /* Split from the capability check so a guest gets the same code here
     * as from wasm3: an out-of-range port is BAD_PORT, not "not authorized". */
    if (port > 0xFFFF) {
        return (uint32_t)WASMOS_ERR_IO_BAD_PORT;
    }
    if (warp_current_context_id(&context_id) != 0 ||
        warp_require_io_capability(context_id, (uint16_t)port, 2u) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    uint16_t* out = reinterpret_cast<uint16_t*>(warp_mem(ctx, out_off, sizeof(uint16_t)));
    if (!out) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (arch_port_in16((uint16_t)port, out) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NO_PORT_SPACE;
    }
    return 0;
}
static uint32_t warp_io_in32(uint32_t port, uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    /* Split from the capability check so a guest gets the same code here
     * as from wasm3: an out-of-range port is BAD_PORT, not "not authorized". */
    if (port > 0xFFFF) {
        return (uint32_t)WASMOS_ERR_IO_BAD_PORT;
    }
    if (warp_current_context_id(&context_id) != 0 ||
        warp_require_io_capability(context_id, (uint16_t)port, 4u) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    uint32_t* out = reinterpret_cast<uint32_t*>(warp_mem(ctx, out_off, sizeof(uint32_t)));
    if (!out) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (arch_port_in32((uint16_t)port, out) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NO_PORT_SPACE;
    }
    return 0;
}

/* hostcalls.yaml `pci_config_write` and pci-bus's other config-space calls: the kernel's
 * serialised access, for a holder of pci.config.  WASMOS_INVAL for a bdf above
 * 0xFFFF or a register above 0xFC or not dword-aligned. */
static uint32_t warp_pci_config_check(uint32_t bdf, uint32_t reg) {
    uint32_t context_id = 0;
    if (bdf > 0xFFFFu || reg > 0xFCu || (reg & 3u) != 0u)
        return (uint32_t)WASMOS_INVAL;
    if (warp_current_context_id(&context_id) != 0 || !capability_has(context_id, CAP_PCI_CONFIG))
        return (uint32_t)WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    return 0;
}

/* A read is decided by pci_config_guest_read: pci.config reads any function, a
 * driver without it only the function its spawn profile made it own. */
static uint32_t warp_pci_config_read(uint32_t bdf, uint32_t reg, uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    uint32_t value = 0;
    uint32_t* out = reinterpret_cast<uint32_t*>(warp_mem(ctx, out_off, sizeof(uint32_t)));
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    int32_t rc = pci_config_guest_read(
        context_id, capability_has(context_id, CAP_PCI_CONFIG), bdf, reg, &value);
    if (rc != 0)
        return (uint32_t)rc;
    *out = value;
    return 0;
}

/* hostcalls.yaml `rtc_efi_get` / `rtc_efi_set`: the firmware clock (efi_rtc.h)
 * for a holder of rtc.efi. `buf` holds EFI_RTC_FIELDS int32 fields. */
static int32_t* warp_rtc_efi_buf(void* ctx_, uint32_t buf, uint32_t len, uint32_t* out_rc) {
    *out_rc = warp_rtc_efi_admit(len);
    if (*out_rc != 0) {
        return nullptr;
    }
    auto* p = reinterpret_cast<int32_t*>(
        warp_mem(warp_call_ctx(ctx_), buf, EFI_RTC_FIELDS * sizeof(int32_t)));
    *out_rc = p ? 0u : (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    return p;
}

static uint32_t warp_rtc_efi_get(uint32_t buf, uint32_t len, void* ctx_) {
    uint32_t rc = 0;
    int32_t* p = warp_rtc_efi_buf(ctx_, buf, len, &rc);
    return p ? (uint32_t)efi_rtc_get(p) : rc;
}

static uint32_t warp_rtc_efi_set(uint32_t buf, uint32_t len, void* ctx_) {
    uint32_t rc = 0;
    int32_t* p = warp_rtc_efi_buf(ctx_, buf, len, &rc);
    return p ? (uint32_t)efi_rtc_set(p) : rc;
}

/* The keyring_* host calls (abi/hostcalls.yaml): the guest buffer is resolved
 * here; authorization, the length check and the copy are
 * wasmos_app_keyring_as's, shared with wasm3. A length no call accepts is
 * answered by `as` itself (handed NULL), so it is checked only after
 * authorization. */
static uint32_t warp_keyring_call(uint32_t ptr, uint32_t len, void* ctx_,
                                  int (*as)(uint32_t, const uint8_t*, uint32_t)) {
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    if (!wasmos_app_keyring_authorized(context_id))
        return (uint32_t)WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    if ((int32_t)len <= 0 || len > WASMOS_APP_MAX_KEY_DER)
        return (uint32_t)as(context_id, nullptr, len);
    const uint8_t* p = warp_mem(warp_call_ctx(ctx_), ptr, len);
    if (!p)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    return (uint32_t)as(context_id, p, len);
}

static uint32_t warp_keyring_register_key(uint32_t der, uint32_t len, void* ctx_) {
    return warp_keyring_call(der, len, ctx_, wasmos_app_trust_register_as);
}

static uint32_t warp_keyring_allow_package(uint32_t hash, uint32_t len, void* ctx_) {
    return warp_keyring_call(hash, len, ctx_, wasmos_app_allow_register_as);
}

static uint32_t warp_keyring_unregister_key(uint32_t id, uint32_t len, void* ctx_) {
    return warp_keyring_call(id, len, ctx_, wasmos_app_trust_unregister_as);
}

static uint32_t warp_keyring_disallow_package(uint32_t hash, uint32_t len, void* ctx_) {
    return warp_keyring_call(hash, len, ctx_, wasmos_app_allow_unregister_as);
}

/* The context that owns `endpoint`, the driver a pci-bus request is made for;
 * WASMOS_INVAL for a negative handle, WASMOS_ERR_MSI_NOT_FUNCTION_DRIVER when
 * the endpoint has no live owner, which drives nothing. */
static uint32_t warp_pci_requester_context(uint32_t endpoint, uint32_t* out_context) {
    if ((int32_t)endpoint < 0)
        return (uint32_t)WASMOS_INVAL;
    if (ipc_endpoint_owner(endpoint, out_context) != IPC_OK || *out_context == 0)
        return (uint32_t)WASMOS_ERR_MSI_NOT_FUNCTION_DRIVER;
    return 0;
}

static uint32_t warp_pci_function_check(uint32_t endpoint, uint32_t bdf, void* ctx_) {
    (void)ctx_;
    uint32_t owner = 0;
    uint32_t rc = warp_pci_config_check(bdf, 0);
    if (rc == 0)
        rc = warp_pci_requester_context(endpoint, &owner);
    if (rc == 0)
        rc = (uint32_t)pci_function_check(owner, (uint16_t)bdf);
    return rc;
}

static uint32_t warp_pci_config_write_for(uint32_t endpoint, uint32_t bdf, uint32_t reg,
                                          uint32_t value, void* ctx_) {
    (void)ctx_;
    uint32_t owner = 0;
    uint32_t rc = warp_pci_config_check(bdf, reg);
    if (rc == 0)
        rc = warp_pci_requester_context(endpoint, &owner);
    if (rc == 0)
        rc = (uint32_t)pci_config_write_checked(owner, (uint16_t)bdf, (uint8_t)reg, value);
    return rc;
}

static uint32_t warp_pci_config_write(uint32_t bdf, uint32_t reg, uint32_t value, void* ctx_) {
    (void)ctx_;
    uint32_t rc = warp_pci_config_check(bdf, reg);
    if (rc != 0)
        return rc;
    pci_config_write32((uint16_t)bdf, (uint8_t)reg, value);
    return 0;
}

/* hostcalls.yaml `pci_config_write_width`: pci_config_write's checks on the
 * dword holding `reg`, then the width and its alignment. */
static uint32_t warp_pci_config_write_width(uint32_t bdf, uint32_t reg, uint32_t value,
                                            uint32_t width, void* ctx_) {
    (void)ctx_;
    if (reg > 0xFFu || (width != 1u && width != 2u && width != 4u) || (reg & (width - 1u)) != 0u)
        return (uint32_t)WASMOS_INVAL;
    uint32_t rc = warp_pci_config_check(bdf, reg & 0xFCu);
    if (rc != 0)
        return rc;
    (void)pci_config_write_width((uint16_t)bdf, (uint8_t)reg, width, value);
    return 0;
}

static uint32_t warp_io_out8(uint32_t port, uint32_t val, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    /* Split from the capability check so a guest gets the same code here
     * as from wasm3: an out-of-range port is BAD_PORT, not "not authorized". */
    if (port > 0xFFFF) {
        return (uint32_t)WASMOS_ERR_IO_BAD_PORT;
    }
    if (warp_current_context_id(&context_id) != 0 ||
        warp_require_io_capability(context_id, (uint16_t)port, 1u) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    if (arch_port_out8((uint16_t)port, (uint8_t)val) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NO_PORT_SPACE;
    }
    return 0;
}
static uint32_t warp_io_out16(uint32_t port, uint32_t val, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    /* Split from the capability check so a guest gets the same code here
     * as from wasm3: an out-of-range port is BAD_PORT, not "not authorized". */
    if (port > 0xFFFF) {
        return (uint32_t)WASMOS_ERR_IO_BAD_PORT;
    }
    if (warp_current_context_id(&context_id) != 0 ||
        warp_require_io_capability(context_id, (uint16_t)port, 2u) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    if (arch_port_out16((uint16_t)port, (uint16_t)val) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NO_PORT_SPACE;
    }
    return 0;
}
static uint32_t warp_io_out32(uint32_t port, uint32_t val, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    /* Split from the capability check so a guest gets the same code here
     * as from wasm3: an out-of-range port is BAD_PORT, not "not authorized". */
    if (port > 0xFFFF) {
        return (uint32_t)WASMOS_ERR_IO_BAD_PORT;
    }
    if (warp_current_context_id(&context_id) != 0 ||
        warp_require_io_capability(context_id, (uint16_t)port, 4u) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    if (arch_port_out32((uint16_t)port, (uint32_t)val) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NO_PORT_SPACE;
    }
    return 0;
}
/* hostcalls.yaml `io_wait`: a short bus delay (a dummy access to port 0x80).  Gated on
 * the io.port capability for port 0x80, so a driver that was not granted it gets
 * WASMOS_ERR_IO_NOT_AUTHORIZED; returns 0 otherwise. */
static uint32_t warp_io_wait(void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0 ||
        warp_require_io_capability(context_id, 0x80u, 1u) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    if (arch_port_out8(0x80u, 0u) != 0) {
        return (uint32_t)WASMOS_ERR_IO_NO_PORT_SPACE;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// ACPI / boot info
// ---------------------------------------------------------------------------

static const boot_info_t* g_warp_boot_info = nullptr;

/* hostcalls.yaml `acpi_rsdp_info`: copy the ACPI RSDP blob handed over at boot into
 * guest memory at `out_off` and store its byte length at `out_len_off`.  The blob is
 * copied whole or not at all — a blob longer than `max_len` is WASMOS_ERR_KERNEL_TOO_LARGE,
 * never a truncated copy.  Returns 0 on success, WASMOS_INVAL for a non-positive
 * `max_len`, WASMOS_NOENT when no RSDP was handed over, or
 * WASMOS_ERR_KERNEL_BAD_POINTER for an output range outside linear memory. */
static uint32_t warp_acpi_rsdp_info(uint32_t out_off, uint32_t out_len_off, uint32_t max_len,
                                    void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)max_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    if (!g_warp_boot_info || !g_warp_boot_info->rsdp || !g_warp_boot_info->rsdp_length)
        return (uint32_t)WASMOS_NOENT; /* no ACPI RSDP was handed over at boot */
    uint32_t len = g_warp_boot_info->rsdp_length;
    if (len > max_len)
        return (uint32_t)WASMOS_ERR_KERNEL_TOO_LARGE;
    /* warp_mem uses getLinearMemoryRegion(offset, size), which triggers probe()
     * → ensureLinearSize() BEFORE the write — so zeroing happens first. */
    uint8_t* out = warp_mem(ctx, out_off, len);
    uint32_t* out_len = reinterpret_cast<uint32_t*>(warp_mem(ctx, out_len_off, sizeof(uint32_t)));
    if (!out || !out_len)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    __builtin_memcpy(out, g_warp_boot_info->rsdp, len);
    *out_len = len;
    return 0;
}

/* hostcalls.yaml `acpi_rsdp_phys`: store the RSDP's firmware physical address
 * (kernel_boot_rsdp_phys) at `out_off`.  Returns 0, WASMOS_NOENT when no RSDP was handed
 * over, or WASMOS_ERR_KERNEL_BAD_POINTER for an output range outside linear memory. */
static uint32_t warp_acpi_rsdp_phys(uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint64_t phys = kernel_boot_rsdp_phys();
    if (phys == 0)
        return (uint32_t)WASMOS_NOENT;
    uint8_t* out = warp_mem(ctx, out_off, sizeof(uint64_t));
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    __builtin_memcpy(out, &phys, sizeof(phys));
    return 0;
}

/* hostcalls.yaml `boot_module_name`: copy the name of boot module `index` into guest
 * memory at `out_off`, NUL-terminated and truncated to `out_len - 1` bytes.  Returns the
 * module's TRUE name length, which may exceed what was written — that is how a caller
 * detects truncation — or WASMOS_INVAL, WASMOS_NOENT for no such module, or
 * WASMOS_ERR_KERNEL_BAD_POINTER. */
static uint32_t warp_boot_module_name(uint32_t index, uint32_t out_off, uint32_t out_len,
                                      void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)index < 0 || (int32_t)out_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    if (!g_warp_boot_info)
        return (uint32_t)WASMOS_NOENT;
    if (index >= g_warp_boot_info->module_count)
        return (uint32_t)WASMOS_NOENT; /* no module at that index */
    const boot_module_t* mod = static_cast<const boot_module_t*>(g_warp_boot_info->modules) + index;
    uint32_t true_len = 0;
    uint32_t copy_len = 0;
    wasmos_error_code_t clamp_rc = hostcall_name_clamp(
        mod->name, (uint32_t)__builtin_strlen(mod->name) + 1u, out_len, &true_len, &copy_len);
    if (clamp_rc != WASMOS_OK)
        return (uint32_t)clamp_rc;
    uint8_t* out = warp_mem(ctx, out_off, out_len);
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    __builtin_memcpy(out, mod->name, copy_len);
    out[copy_len] = '\0';
    /* The TRUE length, matching wasm3, so truncation stays detectable. */
    return true_len;
}

/* hostcalls.yaml `sync_user_read`: touch `len` bytes of guest memory at `ptr_off` with
 * volatile reads so the range is committed and its mapping resolved.  Nothing is
 * written and no data is returned.  Returns 0 on success and for len == 0, or
 * WASMOS_ERR_KERNEL_BAD_POINTER when the range leaves linear memory. */
static uint32_t warp_sync_user_read(uint32_t ptr_off, uint32_t len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if (!len)
        return 0;
    uint8_t* p = warp_mem(ctx, ptr_off, len);
    if (!p)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    /* In kernel context WASM linear memory IS kernel memory; a volatile read
     * ensures the compiler does not elide the access. */
    volatile uint8_t dummy = 0;
    for (uint32_t i = 0; i < len; ++i)
        dummy = p[i];
    (void)dummy;
    return 0;
}

// ---------------------------------------------------------------------------
// System
// ---------------------------------------------------------------------------

static uint32_t warp_system_halt(void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0) {
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    }
    if (warp_require_system_control_capability(context_id) != 0) {
        return (uint32_t)WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    kernel_system_shutdown(WASMOS_SHUTDOWN_REASON_HALT, context_id);
}
/* hostcalls.yaml `system_reboot`: counterpart of warp_system_halt, same capability
 * gate and the same "returns only on refusal" contract. */
static uint32_t warp_system_reboot(void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0) {
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    }
    if (warp_require_system_control_capability(context_id) != 0) {
        return (uint32_t)WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    kernel_system_shutdown(WASMOS_SHUTDOWN_REASON_REBOOT, context_id);
}

// ---------------------------------------------------------------------------
// Scheduler extras
// ---------------------------------------------------------------------------

static uint32_t warp_sched_ticks(void* ctx_) {
    (void)ctx_;
    /* See the wasm3 side: positive and wrapping at 2^31, because a negative
     * return is how this ABI spells "error". */
    return (uint32_t)hostcall_value_counter(timer_ticks());
}
/* hostcalls.yaml `proc_count`: number of processes currently alive.  A snapshot, valid
 * only at the moment of the call. */
static uint32_t warp_proc_count(void* ctx_) {
    (void)ctx_;
    return (uint32_t)process_count_active();
}

// ---------------------------------------------------------------------------
// initfs access (mirrors initfs_header_get / initfs_entry_at in wasm3/link.c)
// ---------------------------------------------------------------------------

static int warp_initfs_header_get(const wasmos_initfs_header_t** out_hdr,
                                  const uint8_t** out_base) {
    if (!g_warp_boot_info || !(g_warp_boot_info->flags & BOOT_INFO_FLAG_INITFS_PRESENT) ||
        !g_warp_boot_info->initfs || g_warp_boot_info->initfs_size < sizeof(wasmos_initfs_header_t))
        return -1;
    const uint8_t* base = static_cast<const uint8_t*>(g_warp_boot_info->initfs);
    const wasmos_initfs_header_t* hdr = reinterpret_cast<const wasmos_initfs_header_t*>(base);
    if (__builtin_memcmp(hdr->magic, WASMOS_INITFS_MAGIC, sizeof(hdr->magic)) != 0 ||
        hdr->version != WASMOS_INITFS_VERSION ||
        hdr->header_size < sizeof(wasmos_initfs_header_t) ||
        hdr->entry_size != sizeof(wasmos_initfs_entry_t))
        return -1;
    if ((uint64_t)hdr->header_size + (uint64_t)hdr->entry_count * hdr->entry_size >
        (uint64_t)g_warp_boot_info->initfs_size)
        return -1;
    *out_hdr = hdr;
    *out_base = base;
    return 0;
}

/* Copy initfs directory entry `index` into *out, re-validating that the entry's
 * [offset, offset+size) stays inside the image.  Returns 0 on success, -1 for a null
 * `out`, a malformed image, an index past the end, or an entry whose extent escapes. */
static int warp_initfs_entry_at(uint32_t index, wasmos_initfs_entry_t* out) {
    const wasmos_initfs_header_t* hdr = nullptr;
    const uint8_t* base = nullptr;
    if (!out || warp_initfs_header_get(&hdr, &base) != 0 || index >= hdr->entry_count)
        return -1;
    const wasmos_initfs_entry_t* e = reinterpret_cast<const wasmos_initfs_entry_t*>(
        base + hdr->header_size + (uint64_t)index * hdr->entry_size);
    if ((uint64_t)e->offset + e->size > (uint64_t)g_warp_boot_info->initfs_size)
        return -1;
    *out = *e;
    return 0;
}

/* hostcalls.yaml `initfs_entry_count`: number of entries in the boot initfs image.
 * Returns the count, WASMOS_ERR_FS_NO_IMAGE when no valid image was handed over, or the
 * hostcall_value_check code if the count cannot be expressed in the positive i32 range
 * this ABI reserves for values. */
static uint32_t warp_initfs_entry_count(void* ctx_) {
    (void)ctx_;
    const wasmos_initfs_header_t* hdr = nullptr;
    const uint8_t* base = nullptr;
    if (warp_initfs_header_get(&hdr, &base) != 0)
        return (uint32_t)WASMOS_ERR_FS_NO_IMAGE;
    wasmos_error_code_t rc = hostcall_value_check(hdr->entry_count);
    if (rc != WASMOS_OK)
        return (uint32_t)rc;
    return (uint32_t)hdr->entry_count;
}

/* hostcalls.yaml `initfs_entry_name`: copy entry `index`'s path into guest memory at
 * `out_off`, NUL-terminated and truncated to `out_len - 1` bytes.  Returns the TRUE
 * path length so truncation stays detectable, or WASMOS_INVAL /
 * WASMOS_ERR_FS_NOT_FOUND / WASMOS_ERR_KERNEL_BAD_POINTER. */
static uint32_t warp_initfs_entry_name(uint32_t index, uint32_t out_off, uint32_t out_len,
                                       void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)index < 0 || (int32_t)out_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    wasmos_initfs_entry_t e;
    if (warp_initfs_entry_at(index, &e) != 0)
        return (uint32_t)WASMOS_ERR_FS_NOT_FOUND;
    uint32_t true_len = 0;
    uint32_t copy_len = 0;
    wasmos_error_code_t rc =
        hostcall_name_clamp(e.path, (uint32_t)sizeof(e.path), out_len, &true_len, &copy_len);
    if (rc != WASMOS_OK)
        return (uint32_t)rc;
    uint8_t* out = warp_mem(ctx, out_off, out_len);
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    __builtin_memcpy(out, e.path, copy_len);
    out[copy_len] = '\0';
    /* The TRUE length, matching wasm3: fs_init skips an entry whose reported
     * length does not fit its buffer, and that test cannot fire if the number
     * reported is the one that was made to fit. */
    return true_len;
}

/* hostcalls.yaml `initfs_entry_size`: payload length in bytes of entry `index`.
 * Returns the size, WASMOS_ERR_FS_NOT_FOUND for a bad index or malformed image, or the
 * hostcall_value_check code when the size does not fit the positive i32 value range. */
static uint32_t warp_initfs_entry_size(uint32_t index, void* ctx_) {
    (void)ctx_;
    wasmos_initfs_entry_t e;
    if ((int32_t)index < 0 || warp_initfs_entry_at(index, &e) != 0)
        return (uint32_t)WASMOS_ERR_FS_NOT_FOUND;
    wasmos_error_code_t rc = hostcall_value_check(e.size);
    if (rc != WASMOS_OK)
        return (uint32_t)rc;
    return (uint32_t)e.size;
}

/* hostcalls.yaml `initfs_entry_copy`: copy up to `len` bytes of entry `index` starting
 * at `offset` into guest memory at `out_off`.  Returns the number of bytes actually
 * copied, which is 0 at or past the entry's end and short for a trailing chunk — a
 * request longer than the remainder is clamped, not refused.  Errors are WASMOS_INVAL,
 * WASMOS_ERR_FS_NOT_FOUND and WASMOS_ERR_KERNEL_BAD_POINTER. */
static uint32_t warp_initfs_entry_copy(uint32_t index, uint32_t out_off, uint32_t len,
                                       uint32_t offset, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)index < 0 || (int32_t)len <= 0 || (int32_t)offset < 0)
        return (uint32_t)WASMOS_INVAL;
    wasmos_initfs_entry_t e;
    if (warp_initfs_entry_at(index, &e) != 0)
        return (uint32_t)WASMOS_ERR_FS_NOT_FOUND;
    /* Match wasm3: at/after EOF returns 0, and a trailing chunk longer than the
     * remainder is clamped and the short count returned (not rejected). */
    if (offset >= e.size)
        return 0;
    uint32_t copy_len = len;
    uint32_t available = e.size - offset;
    if (copy_len > available)
        copy_len = available;
    uint8_t* out = warp_mem(ctx, out_off, copy_len);
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    const uint8_t* src = static_cast<const uint8_t*>(g_warp_boot_info->initfs) + e.offset + offset;
    __builtin_memcpy(out, src, copy_len);
    return copy_len; /* bytes copied, matches wasm3 which returns (int32_t)copy_len */
}

// ---------------------------------------------------------------------------
// Environment variables. The store itself is shared with the other runtime
// (src/kernel/kenv.c); what stays here is the guest-memory plumbing.
// ---------------------------------------------------------------------------

static uint32_t warp_env_get(uint32_t name_off, uint32_t name_len, uint32_t buf_off,
                             uint32_t buf_len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)name_len <= 0 || (int32_t)buf_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    if (name_len >= KENV_KEY_MAX)
        return (uint32_t)WASMOS_ERR_ENV_TOO_LONG;
    const uint8_t* name = warp_mem(ctx, name_off, name_len);
    uint8_t* buf = warp_mem(ctx, buf_off, buf_len);
    if (!name || !buf)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    char local_name[KENV_KEY_MAX];
    __builtin_memcpy(local_name, name, name_len);
    local_name[name_len] = '\0';

    char local_val[KENV_VAL_MAX];
    uint32_t out_size = buf_len < KENV_VAL_MAX ? buf_len : KENV_VAL_MAX;
    uint32_t write_len = 0;
    wasmos_error_code_t rc = kenv_get(local_name, local_val, out_size, &write_len);
    if (rc != WASMOS_OK)
        return (uint32_t)rc;
    __builtin_memcpy(buf, local_val, write_len + 1u); /* kenv_get placed the NUL */
    return write_len;
}

/* hostcalls.yaml `env_set`: set the kernel environment variable named by the
 * `name_len` guest bytes at `name_off` to the `val_len` bytes at `val_off`.  Neither
 * range needs a NUL — the lengths are authoritative and the copies are terminated in
 * kernel scratch.  A `val_len` of 0 sets the empty string.  Names/values at or above
 * KENV_KEY_MAX / KENV_VAL_MAX are refused with WASMOS_ERR_ENV_TOO_LONG rather than
 * truncated; other returns are 0, WASMOS_INVAL, WASMOS_ERR_KERNEL_BAD_POINTER and
 * kenv_set's own code. */
static uint32_t warp_env_set(uint32_t name_off, uint32_t name_len, uint32_t val_off,
                             uint32_t val_len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)name_len <= 0 || (int32_t)val_len < 0)
        return (uint32_t)WASMOS_INVAL;
    if (name_len >= KENV_KEY_MAX || val_len >= KENV_VAL_MAX)
        return (uint32_t)WASMOS_ERR_ENV_TOO_LONG;
    const uint8_t* name = warp_mem(ctx, name_off, name_len);
    if (!name)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    char local_name[KENV_KEY_MAX];
    __builtin_memcpy(local_name, name, name_len);
    local_name[name_len] = '\0';
    char local_val[KENV_VAL_MAX];
    local_val[0] = '\0';
    if (val_len > 0) {
        const uint8_t* val = warp_mem(ctx, val_off, val_len);
        if (!val)
            return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
        __builtin_memcpy(local_val, val, val_len);
        local_val[val_len] = '\0';
    }
    return (uint32_t)kenv_set(local_name, local_val);
}

/* hostcalls.yaml `env_unset`: remove the variable named by the `name_len` guest bytes
 * at `name_off`.  Returns kenv_unset's code, or WASMOS_INVAL /
 * WASMOS_ERR_ENV_TOO_LONG / WASMOS_ERR_KERNEL_BAD_POINTER on argument failures. */
static uint32_t warp_env_unset(uint32_t name_off, uint32_t name_len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)name_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    if (name_len >= KENV_KEY_MAX)
        return (uint32_t)WASMOS_ERR_ENV_TOO_LONG;
    const uint8_t* name = warp_mem(ctx, name_off, name_len);
    if (!name)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    char local_name[KENV_KEY_MAX];
    __builtin_memcpy(local_name, name, name_len);
    local_name[name_len] = '\0';
    return (uint32_t)kenv_unset(local_name);
}

// ---------------------------------------------------------------------------
// Capability helpers
// ---------------------------------------------------------------------------

static int warp_require_dma_capability(uint32_t context_id) {
    return policy_authorize(context_id, POLICY_ACTION_DMA_BUFFER, 0);
}
/* Capability gates.  Each returns 0 when `context_id` may perform the action and
 * non-zero when it may not; callers translate that into the NOT_AUTHORIZED code of
 * their own domain.  policy_authorize consults the context's granted capabilities;
 * policy_require additionally refuses a context that has no policy at all, which is why
 * system control uses it. */
static int warp_require_io_capability(uint32_t context_id, uint16_t port, uint32_t width) {
    return policy_authorize_io(context_id, port, width);
}
static int warp_require_mmio_capability(uint32_t context_id) {
    return policy_authorize(context_id, POLICY_ACTION_MMIO_MAP, 0);
}
static int warp_require_irq_capability(uint32_t context_id) {
    return policy_authorize(context_id, POLICY_ACTION_IRQ_CONTROL, 0);
}
static int warp_require_system_control_capability(uint32_t context_id) {
    return policy_require(context_id, POLICY_ACTION_SYSTEM_CONTROL, 0);
}

// ---------------------------------------------------------------------------
// Linear-memory overlay tracking — mirrors g_wasm_overlay_maps in wasm3/link.c
// ---------------------------------------------------------------------------

/* One linear-memory window. An xfer-buffer window (WARP_XFER_OWNER_TAG /
 * WARP_XFER_BORROW_TAG) also
 * records the authority it was mapped under -- (buffer_id, borrow_id,
 * context_id), borrow_id 0 for the owner -- and everything a detach needs from
 * another process: the window's kernel slot VA, its ring-3 VA and the user
 * root the guest runs against (0 for a ring-0 guest). phys_base != 0 marks a
 * window whose pages hold the frame references warp_linmem_place_phys took,
 * which only xfer windows track here. */
struct WarpOverlayMap {
    uint32_t pid;
    uint32_t overlay_id;
    uint32_t offset;
    uint32_t size;
    uint32_t context_id;
    uint32_t buffer_id;
    uint32_t borrow_id;
    uint32_t owner_epoch;
    uint32_t pages;
    uint8_t writable; /* 0: a read-only borrow window */
    uint64_t phys_base;
    uint64_t slot_va;
    uint64_t user_va;
    uint64_t user_root;
    uint8_t valid;
};

/* The windows: a chunked list (list.h, LIST_IMPL_ARRAY_CHUNK) that grows when
 * every entry is valid and never removes one -- an entry is reused through its
 * valid flag -- so an entry pointer stays valid for the life of the kernel.
 * Created by the first reservation. */
static list_t g_warp_overlay_maps;
static uint8_t g_warp_overlay_maps_ready;
#define WARP_OVERLAY_MAPS_CHUNK 64u
/* Guards g_warp_overlay_maps, which every process shares and tracks, untracks and
 * tests from any CPU. An xfer window is detached entirely under it, so a revoke
 * on one CPU and the owner's own unmap on another cannot both detach it, and a
 * stopping module forgets its windows under it before its slot and ring-3 root
 * go. Taken before the linmem slot, paging and xfer registry locks and the frame
 * allocator; none of them calls back here. */
static ksync_spinlock_t g_overlay_lock;

/* Registry of the linear-memory windows a process has had something mapped into, used
 * to keep a later placement from overlapping an earlier one and, for xfer-buffer
 * windows, to detach them.  Bit 31 of the id marks a region/block window; an
 * xfer-buffer window carries WARP_XFER_OWNER_TAG or WARP_XFER_BORROW_TAG.  The table grows on
 * demand.  A window that is not recorded is invisible to the overlap check, so a later placement
 * -- above all one reusing the window arena -- could land on it while it is live.  Every placement
 * therefore claims its entry BEFORE it places and is refused (WASMOS_ERR_LINMEM_UNTRACKED) when
 * no entry can be had (no memory to grow the table).  Every access holds g_overlay_lock.
 *
 * warp_overlay_map_reserve: claim an entry for a window `pid` is about to place; nullptr
 *   when the table cannot grow.  The entry has size 0, which the overlap check ignores, and
 *   the WARP_OVERLAY_PENDING_ID id, which no lookup matches.
 * warp_overlay_map_set: record the placed window in a reserved entry, or resize an
 *   existing (pid, id, offset) window and give the reserved entry back.
 * warp_overlay_map_cancel: give back a reserved entry whose placement failed.
 * warp_overlay_map_untrack: drop every window this pid holds under `id`.
 * warp_overlay_map_find: copy of the first window matching (pid, id); 1 if found.
 * warp_overlay_map_overlaps: whether [offset, offset+size) intersects any window of pid. */
/* The id of a reserved entry; every tracking-id namespace leaves it unused. */
#define WARP_OVERLAY_PENDING_ID 0xFFFFFFFFu

/* Walk every entry, valid or not. Caller holds g_overlay_lock. */
static WarpOverlayMap* warp_overlay_first(list_iter_t* it) {
    if (!g_warp_overlay_maps_ready)
        return nullptr;
    return static_cast<WarpOverlayMap*>(list_first(&g_warp_overlay_maps, it));
}
static WarpOverlayMap* warp_overlay_next(list_iter_t* it) {
    return static_cast<WarpOverlayMap*>(list_next(it));
}

static WarpOverlayMap* warp_overlay_map_reserve(uint32_t pid) {
    WarpOverlayMap* claimed = nullptr;
    list_iter_t it;
    ksync_spinlock_lock(&g_overlay_lock);
    if (!g_warp_overlay_maps_ready && list_init(&g_warp_overlay_maps,
                                                (uint32_t)sizeof(WarpOverlayMap),
                                                LIST_IMPL_ARRAY_CHUNK,
                                                WARP_OVERLAY_MAPS_CHUNK) == 0)
        g_warp_overlay_maps_ready = 1;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it)) {
        if (!s->valid) {
            claimed = s;
            break;
        }
    }
    if (!claimed && g_warp_overlay_maps_ready)
        claimed = static_cast<WarpOverlayMap*>(list_alloc(&g_warp_overlay_maps));
    if (claimed) {
        *claimed = WarpOverlayMap{};
        claimed->pid = pid;
        claimed->overlay_id = WARP_OVERLAY_PENDING_ID;
        claimed->valid = 1;
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return claimed;
}

static void warp_overlay_map_set(WarpOverlayMap* reserved, uint32_t id, uint32_t offset,
                                 uint32_t size) {
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it)) {
        if (s != reserved && s->valid && s->pid == reserved->pid && s->overlay_id == id &&
            s->offset == offset) {
            s->size = size;
            reserved->valid = 0;
            ksync_spinlock_unlock(&g_overlay_lock);
            return;
        }
    }
    reserved->overlay_id = id;
    reserved->offset = offset;
    reserved->size = size;
    ksync_spinlock_unlock(&g_overlay_lock);
}

static void warp_overlay_map_cancel(WarpOverlayMap* reserved) {
    ksync_spinlock_lock(&g_overlay_lock);
    reserved->valid = 0;
    ksync_spinlock_unlock(&g_overlay_lock);
}

static void warp_overlay_map_untrack(uint32_t pid, uint32_t id) {
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it))
        if (s->valid && s->pid == pid && s->overlay_id == id)
            s->valid = 0;
    ksync_spinlock_unlock(&g_overlay_lock);
}

/* Drops every window `pid` holds, whatever its id, and frees its entries for
 * reuse. Called from the reap path. Pids are never reused, so an entry this
 * missed would stay taken for the life of the kernel. */
static void warp_overlay_map_release_pid(uint32_t pid) {
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it))
        if (s->valid && s->pid == pid)
            s->valid = 0;
    ksync_spinlock_unlock(&g_overlay_lock);
}

static int warp_overlay_map_find(uint32_t pid, uint32_t id, WarpOverlayMap* out) {
    int found = 0;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* slot = warp_overlay_first(&it); slot; slot = warp_overlay_next(&it)) {
        if (slot->valid && slot->pid == pid && slot->overlay_id == id) {
            *out = *slot;
            found = 1;
            break;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return found;
}

static uint8_t warp_overlay_map_overlaps(uint32_t pid, uint32_t offset, uint32_t size) {
    uint64_t a0 = offset, a1 = (uint64_t)offset + size;
    uint8_t overlaps = 0;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it)) {
        if (!s->valid || s->pid != pid || s->size == 0)
            continue;
        uint64_t b0 = s->offset, b1 = b0 + s->size;
        if (a0 < b1 && b0 < a1) {
            overlaps = 1;
            break;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return overlaps;
}

/* Undo a window remap: put ordinary backing back under [offset, offset+size) of the
 * caller's linear memory so the guest does not keep reading the unmapped object.  For a
 * dedicated-VA slot the original frames were released when the window was mapped and
 * cannot be re-derived, so FRESH ZEROED pages are committed instead — the previous
 * contents of that range are not preserved.  For physmap linmem the frame is
 * re-derived from the VA and remapped, preserving contents.  Returns 0 on success, -1
 * for a zero size, an unresolvable or misaligned window, or a mapping failure. */
static int warp_restore_linear_window(WarpCallContext* ctx, uint32_t offset, uint32_t size) {
    if (!ctx || !ctx->module || size == 0) {
        return -1;
    }
    uint8_t* base = warp_linear_mem_window(ctx, offset, size);
    if (!base) {
        return -1;
    }
    uint64_t virt = addr_cast(uint64_t, base);
    /* A linmem VA-slot window is NOT in the physmap: its pages are scattered,
     * so no arithmetic yields the backing frame.  The slot window remap replaced
     * the slot's own mapping, so there is nothing to restore -- re-deriving a
     * phys here would remap foreign frames.  phys is routed through
     * warp_mem_alias_phys for the physmap case. */
    uint64_t pages_n = ((uint64_t)size + 0xFFFULL) / 0x1000ULL;
    if (linmem_slot_contains(virt)) {
        /* A slot-backed window's original frames are scattered and were released
         * when the window was mapped (see warp_linmem_place_phys), so they cannot
         * be re-derived from the VA.  Re-commit fresh zeroed frames over the
         * range instead: the window lives in guarded, app-unused linmem, and a
         * fresh commit is exactly what the slot hands out initially.
         * TODO(linmem-window): preserving the original contents would need the
         * displaced frames recorded per map, and a frame array per entry of a
         * table shared by every process is too costly. */
        return linmem_slot_commit(virt, 0, pages_n);
    }
    if (virt < KERNEL_SHARED_VA_MIN || (virt & 0xFFFULL) != 0) {
        return -1;
    }
    for (uint64_t i = 0; i < pages_n; ++i) {
        uint64_t page_virt = virt + i * 0x1000ULL;
        uint64_t page_phys = warp_mem_alias_phys(page_virt);
        if (!page_phys) {
            return -1;
        }
        if (paging_map_4k(page_virt, page_phys, MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE) !=
            0) {
            return -1;
        }
    }
    return 0;
}

#ifdef WASMOS_WASM_RUNTIME_WARP
/* Re-publish the whole linear-memory allocation into the user root that is active
 * right now, so a ring-3 guest sees the kernel-side layout after it changed.  A no-op
 * returning 0 when the current root is the kernel root (a ring-0 call), which is what
 * makes it safe to call unconditionally.  Returns -1 on a null base or a mapping
 * failure. */
static int warp_ring3_sync_linmem_user_window(uint8_t* linmem_base) {
    if (!linmem_base) {
        return -1;
    }
    uint64_t current_root = paging_get_current_root_table();
    if (current_root == 0 || current_root == paging_get_root_table()) {
        return 0;
    }
    return warp_mem_ring3_map_linmem(current_root, linmem_base);
}

/* Narrower counterpart of warp_ring3_sync_linmem_user_window: re-publish only the
 * pages spanned by guest range [wasm_off, wasm_off+size) into the active user root, at
 * WARP_R3_LINMEM_BASE plus the base's sub-page offset plus wasm_off.  Used after the
 * kernel writes into guest memory through its own alias, so the ring-3 view is not
 * stale.  Returns 0 (including the ring-0 no-op case) or -1. */
static int warp_ring3_sync_user_range(WarpCallContext* ctx, uint32_t wasm_off, uint32_t size) {
    if (!ctx || !ctx->module || size == 0) {
        return -1;
    }
    uint64_t current_root = paging_get_current_root_table();
    if (current_root == 0 || current_root == paging_get_root_table()) {
        return 0;
    }

    uint8_t* linmem_base = ctx->module->getLinearMemoryRegion(0, 0);
    uint8_t* range_base = warp_linear_mem_window(ctx, wasm_off, size);
    if (!linmem_base || !range_base) {
        return -1;
    }

    uint64_t user_range_base =
        WARP_R3_LINMEM_BASE + (addr_cast(uint64_t, linmem_base) & 0xFFFULL) + wasm_off;
    uint64_t user_page_base = user_range_base & ~0xFFFULL;
    uint64_t kernel_page_base = (addr_cast(uint64_t, range_base)) & ~0xFFFULL;
    uint64_t page_count = ((user_range_base & 0xFFFULL) + (uint64_t)size + 0xFFFULL) >> 12;

    for (uint64_t i = 0; i < page_count; ++i) {
        uint64_t phys_page = warp_mem_alias_phys(kernel_page_base + i * 0x1000ULL) & ~0xFFFULL;
        if (!phys_page) {
            return -1;
        }
        if (paging_map_4k_in_root(current_root,
                                  user_page_base + i * 0x1000ULL,
                                  phys_page,
                                  MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                      MEM_REGION_FLAG_USER) != 0) {
            return -1;
        }
    }
    return 0;
}

/* Take a torn-down window out of the ring-3 view: every page of guest range
 * [wasm_off, wasm_off+size) is republished into the active user root from the
 * frame its kernel alias now holds (warp_ring3_detach_pages does the same for
 * `page_count` pages at explicit addresses in an explicit root), and a page whose kernel alias has
 * no frame (a re-commit that ran out of frames) is unmapped from the user root instead. Either way
 * the user PTE stops naming the window's previous frames, and the change is invalidated on every
 * CPU before return, so the caller may then drop its reference on those frames. A page left
 * unmapped faults when the guest touches it; it never aliases a frame the window no longer owns.
 * Returns 0 when every page was backed (including the ring-0 no-op case), else
 * -1, after visiting every page. */
static int warp_ring3_detach_pages(uint64_t user_root, uint64_t user_page_base,
                                   uint64_t kernel_page_base, uint64_t page_count) {
    int rc = 0;
    for (uint64_t i = 0; i < page_count; ++i) {
        uint64_t user_page = user_page_base + i * 0x1000ULL;
        uint64_t phys_page = warp_mem_alias_phys(kernel_page_base + i * 0x1000ULL) & ~0xFFFULL;
        if (phys_page != 0 && paging_map_4k_in_root(user_root,
                                                    user_page,
                                                    phys_page,
                                                    MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE |
                                                        MEM_REGION_FLAG_USER) == 0) {
            continue;
        }
        (void)paging_unmap_4k_in_root(user_root, user_page);
        rc = -1;
    }
    return rc;
}

static int warp_ring3_detach_user_range(WarpCallContext* ctx, uint32_t wasm_off, uint32_t size) {
    if (!ctx || !ctx->module || size == 0) {
        return -1;
    }
    uint64_t current_root = paging_get_current_root_table();
    if (current_root == 0 || current_root == paging_get_root_table()) {
        return 0;
    }
    uint8_t* linmem_base = ctx->module->getLinearMemoryRegion(0, 0);
    uint8_t* range_base = warp_linear_mem_window(ctx, wasm_off, size);
    if (!linmem_base || !range_base) {
        return -1;
    }
    uint64_t user_range_base =
        WARP_R3_LINMEM_BASE + (addr_cast(uint64_t, linmem_base) & 0xFFFULL) + wasm_off;
    uint64_t page_count = ((user_range_base & 0xFFFULL) + (uint64_t)size + 0xFFFULL) >> 12;
    return warp_ring3_detach_pages(current_root,
                                   user_range_base & ~0xFFFULL,
                                   addr_cast(uint64_t, range_base) & ~0xFFFULL,
                                   page_count);
}

/* Publish `pages` frames starting at `phys_base` into the active user root at the guest
 * address corresponding to `wasm_off`, i.e. mirror a kernel-side window remap into
 * ring 3.  `linmem_base` supplies only the sub-page offset of the linear-memory base.
 * The pages are writable unless `writable` is false (a read-only borrow window).
 * Returns 0 (including the ring-0 no-op case) or -1 on a mapping failure. */
static int warp_ring3_map_user_window(uint8_t* linmem_base, uint32_t wasm_off, uint64_t phys_base,
                                      uint64_t pages, bool writable = true) {
    if (!linmem_base || pages == 0) {
        return -1;
    }
    uint64_t current_root = paging_get_current_root_table();
    if (current_root == 0 || current_root == paging_get_root_table()) {
        return 0;
    }
    uint64_t user_va =
        WARP_R3_LINMEM_BASE + (addr_cast(uint64_t, linmem_base) & 0xFFFULL) + wasm_off;
    for (uint64_t i = 0; i < pages; ++i) {
        if (paging_map_4k_in_root(current_root,
                                  user_va + i * 0x1000ULL,
                                  phys_base + i * 0x1000ULL,
                                  MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER |
                                      (writable ? MEM_REGION_FLAG_WRITE : 0u)) != 0) {
            return -1;
        }
    }
    return 0;
}
#endif

// ---------------------------------------------------------------------------
// xfer_buffer_acquire / _borrow / _release / _unborrow (transfer-kind
// convenience over the generic id ABI)
// ---------------------------------------------------------------------------

static uint32_t warp_xfer_buffer_acquire(uint32_t minimum_size, void* ctx_) {
    return warp_buffer_acquire((uint32_t)BUFFER_KIND_TRANSFER, minimum_size, ctx_);
}

/* spawn_info_buffer: return the calling process's spawn-info buffer_id (0 if
 * none). Mirrors wasm3's wasm_spawn_info_buffer_impl. */
static uint32_t warp_spawn_info_buffer(void* ctx_) {
    (void)ctx_;
    process_t* proc = process_get(process_current_pid());
    if (!proc)
        return 0u;
    return proc->spawn_info_buffer_id;
}

/* hostcalls.yaml `xfer_buffer_borrow` / `_reborrow` / `_release` / `_unborrow`: the
 * transfer-kind spellings of the generic buffer calls above, with `kind` fixed to
 * BUFFER_KIND_TRANSFER.  Arguments, rights and return codes are those of the generic
 * form; borrow grants from the owner, reborrow sub-grants from a borrower, release
 * drops ownership and unborrow is the LENDER withdrawing a grant it made. */
static uint32_t warp_xfer_buffer_borrow(uint32_t grantee_endpoint, uint32_t buffer_id,
                                        uint32_t flags, void* ctx_) {
    return warp_buffer_borrow(
        (uint32_t)BUFFER_KIND_TRANSFER, grantee_endpoint, buffer_id, flags, ctx_);
}

static uint32_t warp_xfer_buffer_reborrow(uint32_t grantee_endpoint, uint32_t borrow_id,
                                          uint32_t flags, void* ctx_) {
    return warp_buffer_reborrow(
        (uint32_t)BUFFER_KIND_TRANSFER, grantee_endpoint, borrow_id, flags, ctx_);
}

static uint32_t warp_xfer_buffer_release(uint32_t buffer_id, void* ctx_) {
    return warp_buffer_release((uint32_t)BUFFER_KIND_TRANSFER, buffer_id, ctx_);
}

static uint32_t warp_xfer_buffer_unborrow(uint32_t borrow_id, void* ctx_) {
    return warp_buffer_unborrow(borrow_id, ctx_);
}

// ---------------------------------------------------------------------------
// sched_cpu_stats
// ---------------------------------------------------------------------------

static uint32_t warp_sched_cpu_stats(uint32_t cpu_id, uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    typedef struct {
        uint32_t ready_count;
        uint32_t running_pid;
        uint32_t steal_count;
        uint32_t dispatch_count;
        uint32_t last_pid;
    } cpu_stats_t;
    if (cpu_id >= g_cpu_count)
        return (uint32_t)WASMOS_INVAL;
    uint8_t* raw = warp_mem(ctx, out_off, sizeof(cpu_stats_t));
    if (!raw)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    cpu_sched_t* cs = &g_cpus[cpu_id].sched;
    uint32_t ready = 0;
    for (int p = 0; p < SCHED_PRIO_MAX; p++)
        ready += cs->thread_count[p];
    cpu_stats_t st;
    st.ready_count = ready;
    /* Read once: that CPU may switch away meanwhile and clear it. Process slots
     * are a static table, so a stale pointer still names a readable pid. */
    process_t* running = __atomic_load_n(&g_cpus[cpu_id].current_process, __ATOMIC_ACQUIRE);
    st.running_pid = running ? running->pid : 0;
    st.steal_count = g_cpus[cpu_id].steal_count;
    st.dispatch_count = g_cpus[cpu_id].dispatch_count;
    st.last_pid = g_cpus[cpu_id].last_dispatched_pid;
    __builtin_memcpy(raw, &st, sizeof(st));
    return 0;
}

// ---------------------------------------------------------------------------
// proc_info / proc_info_ex / proc_info_stats
// ---------------------------------------------------------------------------

static uint32_t warp_proc_info(uint32_t index, uint32_t buf_off, uint32_t buf_len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)buf_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    uint8_t* buf = warp_mem(ctx, buf_off, buf_len);
    if (!buf)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint32_t pid = 0;
    const char* name = nullptr;
    if (process_info_at(index, &pid, &name) != 0)
        return (uint32_t)WASMOS_NOENT; /* no process at that index */
    uint32_t nlen = 0;
    if (name)
        while (name[nlen] && nlen + 1u < buf_len)
            nlen++;
    __builtin_memcpy(buf, name ? name : "", nlen);
    buf[nlen] = '\0';
    return pid;
}

/* hostcalls.yaml `proc_info_ex`: warp_proc_info plus the parent pid, written as a u32
 * at guest offset `parent_off`.  Same enumeration and truncation rules; returns the pid
 * at `index`, or WASMOS_INVAL / WASMOS_NOENT / WASMOS_ERR_KERNEL_BAD_POINTER. */
static uint32_t warp_proc_info_ex(uint32_t index, uint32_t buf_off, uint32_t buf_len,
                                  uint32_t parent_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)buf_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    uint8_t* buf = warp_mem(ctx, buf_off, buf_len);
    uint8_t* par = warp_mem(ctx, parent_off, sizeof(uint32_t));
    if (!buf || !par)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint32_t pid = 0, parent_pid = 0;
    const char* name = nullptr;
    if (process_info_at_ex(index, &pid, &parent_pid, &name) != 0)
        return (uint32_t)WASMOS_NOENT; /* no process at that index */
    __builtin_memcpy(par, &parent_pid, sizeof(parent_pid));
    uint32_t nlen = 0;
    if (name)
        while (name[nlen] && nlen + 1u < buf_len)
            nlen++;
    __builtin_memcpy(buf, name ? name : "", nlen);
    buf[nlen] = '\0';
    return pid;
}

/* hostcalls.yaml `proc_info_stats`: warp_proc_info_ex plus a fixed-layout statistics
 * record written at guest offset `stats_off`.  The struct declared here mirrors the
 * guest-side layout field for field; changing either side without the other silently
 * misreads the record.  Returns the pid at `index`, or WASMOS_INVAL / WASMOS_NOENT /
 * WASMOS_ERR_KERNEL_BAD_POINTER. */
static uint32_t warp_proc_info_stats(uint32_t index, uint32_t buf_off, uint32_t buf_len,
                                     uint32_t parent_off, uint32_t stats_off, void* ctx_) {
    typedef struct {
        uint32_t state;
        uint32_t block_reason;
        char runtime_tag[8];
        uint32_t thread_count;
        uint32_t live_thread_count;
        uint32_t current_tid;
        uint32_t context_id;
        uint64_t cpu_ticks;
        uint64_t linmem_bytes;
        uint64_t thread_kstack_total_bytes;
        uint64_t runtime_bytes;
        uint64_t mem_total_bytes;
        uint32_t last_cpu;
        uint32_t ring;
    } wasm_proc_stats_t;
    static_assert(sizeof(wasm_proc_stats_t) == 80, "wasmos_proc_stats_t is 80 bytes");
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)buf_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    uint8_t* buf = warp_mem(ctx, buf_off, buf_len);
    uint8_t* par = warp_mem(ctx, parent_off, sizeof(uint32_t));
    uint8_t* stp = warp_mem(ctx, stats_off, sizeof(wasm_proc_stats_t));
    if (!buf || !par || !stp)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint32_t pid = 0, parent_pid = 0;
    const char* name = nullptr;
    process_stats_t stats;
    if (process_info_at_stats(index, &pid, &parent_pid, &name, &stats) != 0)
        return (uint32_t)WASMOS_NOENT; /* no process at that index */
    __builtin_memcpy(par, &parent_pid, sizeof(parent_pid));
    auto* out = reinterpret_cast<wasm_proc_stats_t*>(stp);
    out->state = stats.state;
    out->block_reason = stats.block_reason;
    __builtin_memcpy(out->runtime_tag, stats.runtime_tag, sizeof(out->runtime_tag));
    out->thread_count = stats.thread_count;
    out->live_thread_count = stats.live_thread_count;
    out->current_tid = stats.current_tid;
    out->context_id = stats.context_id;
    out->cpu_ticks = stats.cpu_ticks;
    out->linmem_bytes = stats.linmem_bytes;
    out->thread_kstack_total_bytes = stats.thread_kstack_total_bytes;
    out->runtime_bytes = stats.runtime_bytes;
    out->mem_total_bytes = stats.mem_total_bytes;
    out->last_cpu = stats.last_cpu;
    out->ring = stats.ring;
    uint32_t nlen = 0;
    if (name)
        while (name[nlen] && nlen + 1u < buf_len)
            nlen++;
    __builtin_memcpy(buf, name ? name : "", nlen);
    buf[nlen] = '\0';
    return pid;
}

// ---------------------------------------------------------------------------
// Thread operations
// ---------------------------------------------------------------------------

static uint32_t warp_thread_yield(void* ctx_) {
    (void)ctx_;
    process_yield(PROCESS_RUN_YIELDED);
    return 0;
}

// ---------------------------------------------------------------------------
// Shared memory
// ---------------------------------------------------------------------------
/* hostcalls.yaml `klog_register_ring`: adopt the caller's OWNED transfer buffer `id` as
 * the kernel log ring, after which klog output is also published into that ringbuf.
 * `id` is a BUFFER_KIND_TRANSFER buffer_id, not a shared-memory id; ownership, physical
 * backing, page alignment and ringbuf validity are all checked inside
 * klog_register_ring, which takes no retain — the caller must keep the buffer alive for
 * as long as the kernel logs into it.  `notify_endpoint` receives the VT_IPC_KLOG_NOTIFY
 * doorbell and must belong to the caller; a non-positive value registers the ring without
 * one.  Returns klog_register_ring's result (0, or a packed code naming the failed check), or
 * WASMOS_INVAL / WASMOS_ERR_KERNEL_NO_CALLER. */
static uint32_t warp_klog_register_ring(uint32_t id, uint32_t notify_endpoint, void* ctx_) {
    (void)ctx_;
    if ((int32_t)id <= 0)
        return (uint32_t)WASMOS_INVAL;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    /* Ownership of the transfer buffer and of the doorbell endpoint is enforced
     * inside klog_register_ring, matching the wasm3 path. */
    uint32_t notify = ((int32_t)notify_endpoint > 0) ? notify_endpoint : 0u;
    return (uint32_t)klog_register_ring(context_id, id, notify);
}

/* hostcalls.yaml `serial_owner_write`: transmit `len` bytes of guest memory at
 * `buf_offset` on COM1 for the console ring's owner.  Returns 0 (also for
 * len == 0), WASMOS_INVAL for a negative `len`, WASMOS_ERR_KERNEL_BAD_POINTER when
 * the range leaves linear memory, WASMOS_ERR_KERNEL_NO_CALLER, or
 * serial_owner_write's WASMOS_ERR_KERNEL_NOT_AUTHORIZED for a caller that did not
 * register the console ring. */
static uint32_t warp_serial_owner_write(uint32_t buf_offset, uint32_t len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)len < 0)
        return (uint32_t)WASMOS_INVAL;
    if (len == 0)
        return 0;
    uint8_t* buf = warp_mem(ctx, buf_offset, len);
    if (!buf)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    return (uint32_t)serial_owner_write(context_id, reinterpret_cast<const char*>(buf), len);
}

/* hostcalls.yaml `console_ring_consumed`: wake the writers waiting for room in the
 * console ring the caller registered (console_ring_consumed). */
static uint32_t warp_console_ring_consumed(void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    return (uint32_t)console_ring_consumed(context_id);
}

/* hostcalls.yaml `console_pty_owner_set`: record or forget a pseudo slot's
 * owner for the process manager's pin check (console_pty_owner_set). */
static uint32_t warp_console_pty_owner_set(uint32_t slot, uint32_t owner_context, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    return (uint32_t)console_pty_owner_set(context_id, slot, owner_context);
}

/* hostcalls.yaml `xfer_buffer_lent_by`: whether the caller's borrow on a
 * transfer buffer came from `lender_context` with `flags`
 * (xfer_buffer_check_lent). */
static uint32_t warp_xfer_buffer_lent_by(uint32_t buffer_id, uint32_t lender_context,
                                         uint32_t flags, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    return (uint32_t)xfer_buffer_check_lent(buffer_id, context_id, lender_context, flags, NULL);
}

/* hostcalls.yaml `xfer_buffer_lent_borrow`: xfer_buffer_lent_by answering with
 * the id of the borrow it checked (xfer_buffer_check_lent). */
static uint32_t warp_xfer_buffer_lent_borrow(uint32_t buffer_id, uint32_t lender_context,
                                             uint32_t flags, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    uint32_t borrow_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    int rc = xfer_buffer_check_lent(buffer_id, context_id, lender_context, flags, &borrow_id);
    return rc != WASMOS_ERR_NONE ? (uint32_t)rc : borrow_id;
}

/* hostcalls.yaml `console_ctty_of`: a process's controlling vt slot, for the
 * vt only (console_ctty_of). */
static uint32_t warp_console_ctty_of(uint32_t context, uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    uint8_t* raw = warp_mem(ctx, out_off, sizeof(uint32_t));
    if (!raw)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint32_t ctty = 0;
    int32_t rc = console_ctty_of(context_id, context, &ctty);
    if (rc != 0)
        return (uint32_t)rc;
    __builtin_memcpy(raw, &ctty, sizeof(ctty));
    return 0;
}
/* Set the module's formal linear-memory size, in 64 KiB pages: the value
 * memory.size reports, memory.grow adds to, and WARP's bounds checks admit
 * accesses below. `base` is the linear-memory base; the field lives in the
 * basedata below it (libs/warp/src/core/common/basedataoffsets.hpp). Only the
 * overlay mapper writes it, to extend the size over a window it placed past the
 * end, or to put the old size back when that placement fails. */
static void warp_set_formal_pages(uint8_t* base, uint32_t pages) {
    *(uint32_t*)(void*)(base - Basedata::FromEnd::linMemWasmSize) = pages;
}

/* Accept callback of the window-arena lookup (linmem_window_arena.h): an
 * offset is free when no window of the process overlaps the window there. */
struct WarpArenaProbe {
    uint32_t pid;
    uint32_t size;
};
static int warp_arena_accept(void* user, uint32_t offset) {
    const auto* probe = static_cast<const WarpArenaProbe*>(user);
    return !warp_overlay_map_overlaps(probe->pid, offset, probe->size);
}

/* Place a page-aligned window of `window_size` bytes in the calling app's
 * linear memory -- in a free part of its window arena when one fits, else
 * above its formal size, extending that size and committing linmem to cover
 * it -- and remap the window's
 * host pages onto [phys_base, phys_base + map_pages*4KiB).  This is the delicate
 * scan + commit-probe + paging_map_4k core shared by the overlay mappers
 * (peer-granted shared phys) and warp_region_alloc (driver-owned pinned phys) —
 * one code path so the pinned-linmem-base invariants only live in one place.
 * Caller owns tracking/retain and the physical backing.  Returns the wasm
 * offset (>= 0) on success, or a packed WASMOS_ERR_LINMEM_* code (negative) on
 * failure, after which the formal size, the slot's mappings and the ring-3 view
 * are as they were; pages the commit probe committed stay committed. Both aliases
 * of the window are writable unless `writable` is false (a read-only borrow
 * window). */
static int64_t warp_linmem_place_phys(WarpCallContext* ctx, uint64_t phys_base, uint64_t map_pages,
                                      uint32_t window_size, bool take_ref, bool writable = true) {
    /* The window goes ABOVE the module's formal memory size (what memory.size
     * reports), never inside it. Every page below the formal size is the
     * guest's, touched or not: a window placed there shares pages with its heap
     * or statics, and the guest's own allocator hands them out
     * (docs/architecture/06-memory-management.md: pinned mappings live above
     * what the heap commits). The formal size is then raised to cover the
     * window -- before the commit probe, whose range must lie inside it -- so
     * the guest's bounds checks admit the window and its memory.grow resumes
     * above it. wasm3 places the same way (wasm_linmem_place_overlay).
     *
     * Only a block that grows in place can host a window above its formal size:
     * the ceiling is the capacity warp_linmem_reserved_bytes reports, 0 for a
     * block in the legacy contiguous layout, which refuses.
     *
     * The range a placement raised the formal size over is the process's window
     * arena (linmem_window_arena.h): memory.grow never hands it to the guest,
     * so a window unmapped there leaves room only windows use, and a placement
     * looks there first. Without it every window would land above all earlier
     * ones, and a window that is remapped as it resizes would climb the
     * reservation until a map failed (#418). */
    uint8_t* base = ctx->module->getLinearMemoryRegion(0, 0);
    if (!base) {
        return (int64_t)WASMOS_ERR_LINMEM_NO_BASE;
    }
    const uint32_t formal_pages = ctx->module->getLinearMemorySizeInPages();
    const uint64_t capacity = warp_linmem_reserved_bytes(ctx->pid);
    uint64_t base_mod = addr_cast(uint64_t, base) & 0xFFFULL;
    uint64_t scan_min = (uint64_t)formal_pages << 16;
    if (scan_min < 0x4000ULL) {
        scan_min = 0x4000ULL;
    }
    uint32_t found_off = 0;
    uint8_t found = 0;
    /* WARP's host linear-memory base is not guaranteed to be page-aligned.
     * Choose guest offsets that make the resulting host virtual address
     * page-aligned, because paging_map_4k remaps host pages, not guest
     * offsets: the arena lookup's bias is the base's offset into its page. */
    WarpArenaProbe arena_probe{ctx->pid, window_size};
    if (linmem_arena_find(ctx->pid,
                          window_size,
                          0x1000u,
                          (uint32_t)base_mod,
                          warp_arena_accept,
                          &arena_probe,
                          &found_off) == 0) {
        found = 1;
    }
    uint64_t scan_limit = capacity;
    if (!found &&
        (scan_limit < (uint64_t)window_size || scan_min + (uint64_t)window_size > scan_limit)) {
        return (int64_t)WASMOS_ERR_LINMEM_NO_WINDOW;
    }
    uint64_t start_off = ((scan_min + base_mod + 0xFFFULL) & ~0xFFFULL) - base_mod;
    if (start_off < scan_min) {
        start_off += 0x1000ULL;
    }
    for (uint64_t off = start_off; !found && off + window_size <= scan_limit; off += 0x1000ULL) {
        uint32_t off32 = (uint32_t)off;
        if (!warp_overlay_map_overlaps(ctx->pid, off32, window_size)) {
            uint8_t* p = base + off32;
            if ((addr_cast(uint64_t, p) & 0xFFFULL) == 0) {
                found_off = off32;
                found = 1;
                break;
            }
        }
    }
    if (!found) {
        return (int64_t)WASMOS_ERR_LINMEM_NO_WINDOW;
    }
    const uint64_t window_pages = ((uint64_t)found_off + window_size + 0xFFFFULL) >> 16;
    if (window_pages > (uint64_t)formal_pages) {
        warp_set_formal_pages(base, (uint32_t)window_pages);
    }
    /* Commit the target range via probe() BEFORE paging_map_4k.
     * ensureLinearSize() zero-initialises newly committed WASM pages.  If the
     * probe fires AFTER paging_map_4k, the memset writes zeros to the remapped
     * physical pages — corrupting the shared/region buffer. */
    if (!warp_linmem_probe(ctx, found_off + window_size - 1, 1)) {
        /* The range fits the reservation but not the module's maximum memory:
         * WARP will not commit it. */
        warp_set_formal_pages(base, formal_pages);
        return (int64_t)WASMOS_ERR_LINMEM_NO_WINDOW;
    }
    /* Re-fetch lmem after potential syncBasedataStart from ensureLinearSize. */
    uint8_t* linmem_base = ctx->module->getLinearMemoryRegion(0, 0);
    if (!linmem_base) {
        klog_write("[warp] linmem place: no linear-memory base after commit\n");
        return (int64_t)WASMOS_ERR_LINMEM_NO_BASE;
    }
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (warp_ring3_sync_linmem_user_window(linmem_base) != 0) {
        klog_write("[warp] linmem place: user-window sync failed\n");
        warp_set_formal_pages(linmem_base, formal_pages);
        return (int64_t)WASMOS_ERR_LINMEM_USER_WINDOW;
    }
#endif
    uint8_t* lmem = linmem_base + found_off;
    if (addr_cast(uint64_t, lmem) & 0xFFF) {
        klog_write("[warp] linmem place: placed offset is not page-aligned\n");
        warp_set_formal_pages(linmem_base, formal_pages);
        return (int64_t)WASMOS_ERR_LINMEM_MISALIGNED;
    }

    uint64_t virt = addr_cast(uint64_t, lmem);
#ifdef WASMOS_WASM_RUNTIME_WARP
    /* The ring-3 view first, while the slot still maps its own frames: the
     * only step that can fail then comes before anything is freed or pinned.
     * Nothing records the window yet, so a remap left behind by a failure
     * would never be unmapped. On failure the pages the user map reached are
     * re-mirrored from the untouched slot. Their page tables exist now, so the
     * re-mirror allocates nothing; if it still fails, ring 3 keeps frames the
     * caller is about to free, and the guest must not run on. */
    if (warp_ring3_map_user_window(linmem_base, found_off, phys_base, map_pages, writable) != 0) {
        klog_write("[warp] linmem place: user-window map failed\n");
        if (warp_ring3_sync_user_range(ctx, found_off, (uint32_t)(map_pages * 0x1000ULL)) != 0)
            kpanic("warp: ring-3 window not restored after a failed map", found_off, phys_base);
        warp_set_formal_pages(linmem_base, formal_pages);
        return (int64_t)WASMOS_ERR_LINMEM_USER_WINDOW;
    }
#endif
    for (uint64_t i = 0; i < map_pages; ++i) {
        uint64_t page_virt = virt + i * 0x1000ULL;
        /* Slot-backed linmem: the frame this VA maps belongs to the slot and is
         * replaced by the shared frame; it is released once nothing maps it any
         * more, or every map/unmap cycle leaks a page (the unmap path re-commits
         * a fresh one). In a link set the library instances' windows alias the
         * slot's frames (warp_linmem_members_follow), so they are re-pointed at
         * the shared frame first. A page whose remap failed keeps its frame.
         * Physmap linmem keeps its frame (the VA *is* the frame), so
         * nothing is released there.
         *
         * With take_ref, every frame mapped here holds one reference of its
         * own, taken as it is mapped: linmem_slot_decommit frees each frame
         * still mapped in the slot at teardown, so without it the frame's owner
         * (block slot, DMA region, xfer-buffer object) and the decommit would
         * both free it. Taken only for a page that did map. An explicit unmap
         * drops it (warp_xfer_buffer_unmap). Without take_ref (phys_map:
         * firmware frames the allocator never handed out, which cannot be
         * pinned) the caller must unmap the window before the slot is
         * decommitted. */
        const bool slot_page = linmem_slot_contains(page_virt) != 0;
        const uint64_t old_phys = slot_page ? paging_virt_to_phys(page_virt) & ~0xFFFULL : 0u;
        const uint64_t kernel_flags =
            MEM_REGION_FLAG_READ | (writable ? MEM_REGION_FLAG_WRITE : 0u);
        if (paging_map_4k(page_virt, phys_base + i * 0x1000ULL, kernel_flags) != 0) {
            continue;
        }
        if (take_ref) {
            pfa_pin_pages(phys_base + i * 0x1000ULL, 1);
        }
        if (slot_page) {
            warp_linmem_members_follow(page_virt, 1, writable ? 1 : 0);
        }
        if (old_phys) {
            pfa_free_pages(old_phys, 1);
        }
    }
    if (window_pages > (uint64_t)formal_pages && window_pages < 0x10000ULL) {
        /* A failed record only forgoes reuse of this range later; a window
         * ending at 4 GiB has no 32-bit end and is not recorded either. */
        (void)linmem_arena_add(
            ctx->pid, (uint32_t)formal_pages << 16, (uint32_t)(window_pages << 16));
    }
    return (int64_t)found_off;
}

/* Synthetic tracking id for region windows: high bit set keeps it out of the
 * low id space so region windows participate in overlap checks without
 * colliding with buffer overlays. */
#define WARP_REGION_TRACK_ID(off) ((uint32_t)(off) | 0x80000000u)

/* Driver-owned pinned DMA region: allocate a contiguous, page-aligned physical
 * run below 2 GiB, remap it into the calling driver's WASM linear memory (a real
 * page remap, so writes land in the exact physical pages the device DMAs), and
 * pin it for the driver's lifetime.  Gated by CAP_DMA_BUFFER and the driver's
 * approved DMA window.  Returns the wasm linmem offset of the mapped region and
 * writes the u64 physical base to *out_phys_off (a wasm linmem address).  See
 * docs/architecture/12-dma-transfers.md "Driver-Owned DMA Regions".
 * Scope: one-shot pinned reservation, no free/reuse (matches doc 12). */
static uint32_t warp_region_alloc(uint32_t pages, uint32_t cache_policy, uint32_t out_phys_off,
                                  void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if (pages == 0 || pages > DMA_REGION_MAX_PAGES) {
        return (uint32_t)WASMOS_ERR_DMA_INVALID;
    }
    /* TODO(region-alloc): write-combining PAT attributes for framebuffer/scanout
     * regions; only write-back (coherent DMA rings) is implemented today. */
    if (cache_policy != WASMOS_REGION_CACHE_WB) {
        return (uint32_t)WASMOS_ERR_DMA_INVALID;
    }
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0 || warp_require_dma_capability(context_id) != 0) {
        return (uint32_t)WASMOS_ERR_DMA_DENY;
    }
    uint64_t region_bytes = (uint64_t)pages * 0x1000ULL;
    /* Out pointer must hold a u64 and sit inside the caller's linmem. */
    uint8_t* out_ptr = warp_mem(ctx, out_phys_off, sizeof(uint64_t));
    if (!out_ptr) {
        return (uint32_t)WASMOS_ERR_DMA_INVALID;
    }
    WarpOverlayMap* tracked = warp_overlay_map_reserve(ctx->pid);
    if (!tracked) {
        return (uint32_t)WASMOS_ERR_LINMEM_UNTRACKED;
    }
    uint64_t phys_base = 0;
    int32_t reserve_rc = dma_region_reserve(context_id, pages, &phys_base);
    if (reserve_rc != WASMOS_ERR_NONE) {
        warp_overlay_map_cancel(tracked);
        return (uint32_t)reserve_rc;
    }
    int64_t placed = warp_linmem_place_phys(ctx, phys_base, pages, (uint32_t)region_bytes, true);
    if (placed < 0) {
        warp_overlay_map_cancel(tracked);
        dma_region_unreserve(context_id, phys_base, pages);
        return (uint32_t)WASMOS_ERR_DMA_UNAVAILABLE;
    }
    uint32_t found_off = (uint32_t)placed;
    /* warp_linmem_place_phys took the mapping's own reference on the run, so it
     * stays allocated for the driver's lifetime. */
    warp_overlay_map_set(
        tracked, WARP_REGION_TRACK_ID(found_off), found_off, (uint32_t)region_bytes);
    __builtin_memcpy(out_ptr, &phys_base, sizeof(uint64_t));
    return found_off;
}

/* Overlay the caller's own 8 KiB block buffer into its linear-memory window so
 * the owner reads/writes block data in place instead of copying through
 * block_buffer_copy/write.  Idempotent.  The pages carry two references once
 * mapped: the block slot's own, dropped by warp_release_pid on reap, and the
 * mapping's (taken by warp_linmem_place_phys), dropped when the slot's linear
 * memory is decommitted -- the window is never unmapped before then. */
static uint32_t warp_block_buffer_map(void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if (!ctx)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    auto* slot = warp_block_slot(ctx->pid);
    if (!slot)
        return (uint32_t)WASMOS_ERR_BLOCK_NO_SLOT;
    if (!slot->phys) {
        slot->phys = pfa_alloc_pages_below(WARP_BLOCK_BUF_PAGES, WARP_BLOCK_BUF_PHYS_LIMIT);
        if (!slot->phys)
            return (uint32_t)WASMOS_ERR_BLOCK_NO_BACKING;
    }
    if (slot->map_off)
        return slot->map_off;

    const uint32_t window = (uint32_t)(WARP_BLOCK_BUF_PAGES * 0x1000ULL);
    WarpOverlayMap* tracked = warp_overlay_map_reserve(ctx->pid);
    if (!tracked)
        return (uint32_t)WASMOS_ERR_LINMEM_UNTRACKED;
    int64_t placed = warp_linmem_place_phys(ctx, slot->phys, WARP_BLOCK_BUF_PAGES, window, true);
    if (placed < 0) {
        warp_overlay_map_cancel(tracked);
        return (uint32_t)WASMOS_ERR_KERNEL_NO_WINDOW;
    }
    uint32_t off = (uint32_t)placed;
    warp_overlay_map_set(tracked, WARP_REGION_TRACK_ID(off), off, window);
    slot->map_off = off;
    return off;
}

/* An xfer window's overlay_id is the tag of its kind, disjoint from the region
 * ids (bit 31) and from WARP_OVERLAY_PENDING_ID; which buffer or borrow it is
 * lives in its own buffer_id / borrow_id field. Folding the id into the tag
 * would make two windows collide once an id counter passes the tag bits. */
#define WARP_XFER_OWNER_TAG 0x40000000u
#define WARP_XFER_BORROW_TAG 0x60000000u

/* Whether `slot` is pid's window over buffer_id (borrow_id 0) or over
 * borrow_id. Caller holds g_overlay_lock. */
static bool warp_xfer_window_is(const WarpOverlayMap* slot, uint32_t pid, uint32_t buffer_id,
                                uint32_t borrow_id) {
    if (!slot->valid || slot->pid != pid)
        return false;
    if (borrow_id != 0)
        return slot->overlay_id == WARP_XFER_BORROW_TAG && slot->borrow_id == borrow_id;
    return slot->overlay_id == WARP_XFER_OWNER_TAG && slot->buffer_id == buffer_id;
}

/* Copy of pid's window over buffer_id / borrow_id into *out; false if none. */
static bool warp_xfer_window_find(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id,
                                  WarpOverlayMap* out) {
    bool found = false;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s && !found; s = warp_overlay_next(&it)) {
        if (warp_xfer_window_is(s, pid, buffer_id, borrow_id)) {
            *out = *s;
            found = true;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return found;
}

/* Take an xfer window out of its process, from any process: the window's slot
 * pages get fresh zeroed frames (warp_linmem_place_phys freed the slot's own
 * frames when it installed the buffer's, so their contents are gone), the
 * ring-3 view is republished from them in the guest's user root, a link set's
 * library windows follow the slot to them (warp_linmem_members_follow), and only
 * then -- every CPU has stopped reaching the buffer through every alias -- are
 * the frame references the placement took dropped and the entry freed. A page whose
 * re-commit fails is left unmapped and faults when the guest touches it.
 * Returns 0, or -1 when a page was left unmapped; the teardown completes either
 * way. Physmap linmem keeps its frame -- the VA IS the frame -- so
 * committing over it would replace live guest memory; it is only unmapped.
 * Caller holds g_overlay_lock. */
static int warp_xfer_window_detach_locked(WarpOverlayMap* slot) {
    int rc = 0;
    for (uint32_t i = 0; i < slot->pages; ++i) {
        uint64_t page_virt = slot->slot_va + (uint64_t)i * 0x1000ULL;
        (void)paging_unmap_4k(page_virt);
        if (linmem_slot_contains(page_virt) && linmem_slot_commit(page_virt, 0, 1) != 0) {
            rc = -1;
        }
    }
#ifdef WASMOS_WASM_RUNTIME_WARP
    if (slot->user_root != 0 &&
        warp_ring3_detach_pages(slot->user_root, slot->user_va, slot->slot_va, slot->pages) != 0) {
        rc = -1;
    }
#endif
    if (linmem_slot_contains(slot->slot_va)) {
        warp_linmem_members_follow(slot->slot_va, slot->pages, 1);
    }
    pfa_free_pages(slot->phys_base, slot->pages);
    slot->phys_base = 0;
    slot->valid = 0;
    return rc;
}

/* xfer_buffer_revoke_hook_t for WARP (installed in kmain): detach every xfer
 * window over `buffer_id` (every object for 0), in any process, whose authority
 * xfer_buffer_cpu_authorized no longer confirms. */
extern "C" void wasm_xfer_windows_revoked(uint32_t buffer_id) {
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* slot = warp_overlay_first(&it); slot; slot = warp_overlay_next(&it)) {
        if (!slot->valid || slot->phys_base == 0 ||
            (buffer_id != 0 && slot->buffer_id != buffer_id)) {
            continue;
        }
        if (xfer_buffer_cpu_authorized(
                slot->buffer_id, slot->borrow_id, slot->owner_epoch, slot->context_id)) {
            continue;
        }
        if (warp_xfer_window_detach_locked(slot) != 0) {
            klog_printf("[warp] xfer window of pid %u over buffer %u left a page unmapped\n",
                        (unsigned)slot->pid,
                        (unsigned)slot->buffer_id);
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
}

/* Forget a stopping process's xfer windows before its linear memory and ring-3
 * root go, so no revoke touches either afterwards. The frame references stay
 * with the pages still mapped in the slot: its decommit drops them. Called from
 * wasm_driver_stop and from process_reap; idempotent. */
extern "C" void wasm_xfer_windows_release_pid(uint32_t pid) {
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* slot = warp_overlay_first(&it); slot; slot = warp_overlay_next(&it)) {
        if (slot->valid && slot->pid == pid && slot->phys_base != 0) {
            slot->phys_base = 0;
            slot->valid = 0;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
}

/* xfer_buffer_map / xfer_buffer_map_borrow: place a CPU window over a transfer
 * buffer in the caller's linear memory and return its offset -- the owner's
 * (borrow_id 0, always writable) or a borrower's (read-only unless `writable`).
 * No capability is required. Idempotent per window; a borrow window asked
 * again with different access is refused (INVALID_FLAGS).
 *
 * Every page of the window holds a frame reference (taken by
 * warp_linmem_place_phys) for as long as either alias names it: linmem_slot_decommit
 * frees the phys of every page still mapped in the slot at teardown, so without it a
 * process that exits or traps before unmapping would free object-owned pages the
 * owner frees again on release. The window is detached as soon as it loses its
 * authority -- a release, an ownership transfer, an unborrow, its owner's exit -- by
 * the revoke hook (wasm_xfer_windows_revoked); xfer_buffer_cpu_pin holds the frames
 * from the authority check until the placement has its own references, and a revoke
 * that lands before the window is recorded is caught by the re-check after it.
 *
 * A read-only window is read-only in both aliases: a ring-3 store faults and kills
 * the guest, and a host call that would write it is refused before its body runs
 * (warp_guest_out_writable). Owner errors keep xfer_buffer_map's codes; borrow errors
 * are the registry's. */
static uint32_t warp_xfer_window_map(WarpCallContext* ctx, uint32_t context_id, uint32_t buffer_id,
                                     uint32_t borrow_id, bool writable) {
    WarpOverlayMap existing;
    if (warp_xfer_window_find(ctx->pid, buffer_id, borrow_id, &existing)) {
        if (borrow_id != 0 && (existing.writable != 0) != writable)
            return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
        return existing.offset; /* idempotent */
    }
    xfer_buffer_cpu_window_t win = {};
    int pin_rc = xfer_buffer_cpu_pin(buffer_id, borrow_id, context_id, &win);
    if (pin_rc != WASMOS_ERR_NONE) {
        if (borrow_id != 0 || pin_rc == WASMOS_ERR_XFER_BUFFER_NO_BACKING)
            return (uint32_t)pin_rc;
        if (pin_rc == WASMOS_ERR_XFER_BUFFER_NOT_OWNER)
            /* the overlay is the owner's private in-place view */
            return (uint32_t)WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    uint64_t pages = ((uint64_t)win.size_bytes + 0xFFFULL) >> 12;
    uint32_t window = (uint32_t)(pages << 12);
    /* A mapped page is always readable, so even a read-only window needs READ;
     * a writable one needs WRITE as well. */
    if (!(win.rights & BUFFER_BORROW_READ) || (writable && !(win.rights & BUFFER_BORROW_WRITE))) {
        pfa_free_pages(win.phys_base, pages);
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS;
    }
    WarpOverlayMap* tracked = warp_overlay_map_reserve(ctx->pid);
    if (!tracked) {
        pfa_free_pages(win.phys_base, pages);
        return (uint32_t)WASMOS_ERR_LINMEM_UNTRACKED;
    }
    int64_t placed = warp_linmem_place_phys(ctx, win.phys_base, pages, window, true, writable);
    if (placed < 0) {
        warp_overlay_map_cancel(tracked);
        pfa_free_pages(win.phys_base, pages);
        return (uint32_t)placed;
    }
    uint8_t* linmem_base = ctx->module->getLinearMemoryRegion(0, 0);
    uint64_t user_root = paging_get_current_root_table();
    if (user_root == paging_get_root_table())
        user_root = 0;
    ksync_spinlock_lock(&g_overlay_lock);
    tracked->overlay_id = borrow_id != 0 ? WARP_XFER_BORROW_TAG : WARP_XFER_OWNER_TAG;
    tracked->offset = (uint32_t)placed;
    tracked->size = window;
    tracked->context_id = context_id;
    tracked->buffer_id = buffer_id;
    tracked->borrow_id = borrow_id;
    tracked->owner_epoch = win.owner_epoch;
    tracked->writable = writable ? 1u : 0u;
    tracked->pages = (uint32_t)pages;
    tracked->phys_base = win.phys_base;
    tracked->slot_va = addr_cast(uint64_t, linmem_base) + (uint64_t)placed;
    tracked->user_va =
        WARP_R3_LINMEM_BASE + (addr_cast(uint64_t, linmem_base) & 0xFFFULL) + (uint64_t)placed;
    tracked->user_root = user_root;
    ksync_spinlock_unlock(&g_overlay_lock);
    /* The placement holds its own references now; drop the one that covered
     * the gap between the authority check and the placement. */
    pfa_free_pages(win.phys_base, pages);
    /* A revoke that ran while the window was being placed found nothing to
     * detach; it is recorded now, so the re-check below sees it. */
    wasm_xfer_windows_revoked(buffer_id);
    WarpOverlayMap still;
    if (!warp_xfer_window_find(ctx->pid, buffer_id, borrow_id, &still))
        return borrow_id != 0 ? (uint32_t)WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW
                              : (uint32_t)WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    return (uint32_t)placed;
}

/* Tear pid's window over buffer_id (borrow_id 0) or over borrow_id down
 * (warp_xfer_window_detach_locked): the
 * guest's range is ordinary zeroed linear memory again in both aliases, and the
 * window's frame references are dropped -- a mapping teardown, not the object's
 * owning free, which its owner does on release/reap. Returns 0, also when
 * nothing was mapped; WASMOS_ERR_XFER_BUFFER_INTERNAL when a page could not be
 * re-committed and was left unmapped, in which case the teardown still
 * completed and a retry finds nothing to do. */
static uint32_t warp_xfer_window_unmap(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id) {
    uint32_t status = 0;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* slot = warp_overlay_first(&it); slot; slot = warp_overlay_next(&it)) {
        if (warp_xfer_window_is(slot, pid, buffer_id, borrow_id)) {
            if (slot->phys_base != 0 && warp_xfer_window_detach_locked(slot) != 0) {
                status = (uint32_t)WASMOS_ERR_XFER_BUFFER_INTERNAL;
            }
            slot->valid = 0;
            break;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    if (status != 0)
        klog_write("[warp] xfer unmap: a window page was left unmapped\n");
    return status;
}

/* hostcalls.yaml `xfer_buffer_map`: the OWNER's window (warp_xfer_window_map). */
static uint32_t warp_xfer_buffer_map(uint32_t buffer_id, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    if (!ctx || (int32_t)buffer_id <= 0 || warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    return warp_xfer_window_map(ctx, context_id, buffer_id, 0u, true);
}

/* hostcalls.yaml `xfer_buffer_unmap`: detach the owner's window. */
static uint32_t warp_xfer_buffer_unmap(uint32_t buffer_id, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if (!ctx || (int32_t)buffer_id <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    return warp_xfer_window_unmap(ctx->pid, buffer_id, 0u);
}

/* hostcalls.yaml `xfer_buffer_map_borrow`: a BORROWER's window over the buffer
 * behind `borrow_id` (warp_xfer_window_map), read-only unless `flags` carries
 * BUFFER_BORROW_WRITE. */
static uint32_t warp_xfer_buffer_map_borrow(uint32_t borrow_id, uint32_t flags, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t context_id = 0;
    if (!ctx || warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    if ((int32_t)borrow_id <= 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    if (flags == 0 || (flags & ~(BUFFER_BORROW_READ | BUFFER_BORROW_WRITE)) != 0)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    xfer_buffer_borrow_t borrow;
    if (xfer_buffer_get_borrowed(borrow_id, context_id, &borrow, nullptr) != WASMOS_ERR_NONE)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    return warp_xfer_window_map(
        ctx, context_id, borrow.buffer.buffer_id, borrow_id, (flags & BUFFER_BORROW_WRITE) != 0);
}

/* hostcalls.yaml `xfer_buffer_unmap_borrow`: detach the caller's window over
 * `borrow_id`; the borrow itself is untouched. */
static uint32_t warp_xfer_buffer_unmap_borrow(uint32_t borrow_id, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if (!ctx)
        return (uint32_t)WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    if ((int32_t)borrow_id <= 0)
        return 0;
    return warp_xfer_window_unmap(ctx->pid, 0u, borrow_id);
}

/* Whether a host call may write `len` bytes at guest offset `off` of the calling
 * process: 0 when the range overlaps one of its read-only windows. The ring-3
 * dispatch asks before every call with an `out` range (wasmos_ring3_dispatch.inc):
 * the body writes through the kernel alias, which a read-only window leaves
 * read-only too, so the write would otherwise fault in the kernel. */
static int warp_guest_out_writable(void* ctx_, uint32_t off, uint32_t len) {
    auto* ctx = warp_call_ctx(ctx_);
    if (!ctx || len == 0)
        return 1;
    uint64_t a0 = off, a1 = (uint64_t)off + len;
    int writable = 1;
    ksync_spinlock_lock(&g_overlay_lock);
    list_iter_t it;
    for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it)) {
        if (!s->valid || s->pid != ctx->pid || s->phys_base == 0 || s->writable)
            continue;
        uint64_t b0 = s->offset, b1 = b0 + s->size;
        if (a0 < b1 && b0 < a1) {
            writable = 0;
            break;
        }
    }
    ksync_spinlock_unlock(&g_overlay_lock);
    return writable;
}

// ---------------------------------------------------------------------------
// Firmware table mapping (phys_map)
// ---------------------------------------------------------------------------

/* Unmap a phys_map window from the linear-memory slot, and from a link set's library
 * windows (warp_linmem_members_follow).  warp_linmem_place_phys freed the slot's own frames
 * when it installed the firmware's, so a page left mapped would be freed into the allocator
 * by the slot decommit at teardown.  Runs from warp_release_pid before warp_heap_release
 * decommits; the slot VA lies in the kernel half, so the current root reaches it. */
static void warp_phys_map_unmap_slot(const phys_map_window_t* window) {
    if (!window->slot_va)
        return;
    for (uint32_t i = 0; i < window->pages; ++i)
        (void)paging_unmap_4k(window->slot_va + (uint64_t)i * 0x1000ULL);
    warp_linmem_members_follow(window->slot_va, window->pages, 1);
}

/* Undo a placement the window table could not record: unmap the slot pages, commit a fresh
 * frame under each (linear memory still counts them as committed), republish the ring-3
 * view, and drop the overlap reservation. */
static void warp_phys_map_unplace(WarpCallContext* ctx, const phys_map_window_t* window) {
    warp_phys_map_unmap_slot(window);
    for (uint32_t i = 0; i < window->pages; ++i) {
        uint64_t va = window->slot_va + (uint64_t)i * 0x1000ULL;
        if (linmem_slot_commit(va, 0, 1) != 0)
            klog_write("[warp] phys_map unplace: slot page re-commit failed\n");
    }
    warp_linmem_members_follow(window->slot_va, window->pages, 1);
#ifdef WASMOS_WASM_RUNTIME_WARP
    /* Range detach, not the whole-window sync: that one is incremental and never
     * revisits pages it already published, so the ring-3 alias would keep the
     * firmware frames. */
    if (warp_ring3_detach_user_range(ctx, window->offset, window->pages * 0x1000u) != 0)
        klog_write("[warp] phys_map unplace: ring-3 window page left unmapped\n");
#endif
    warp_overlay_map_untrack(ctx->pid, WARP_REGION_TRACK_ID(window->offset));
}

/* hostcalls.yaml `phys_map`: map the firmware ACPI table memory holding [phys, phys+size)
 * into the caller's linear memory and return the wasm32 offset of the byte at `phys`.  The
 * window covers the whole pages the range touches and is placed by warp_linmem_place_phys
 * in the pinned arena; it is a page remap, not a copy.  A range inside a window this
 * process already holds resolves to it (phys_map.h).  Linear memory must be slot-backed:
 * a remap of physmap linear memory would repoint the kernel's physmap entry of a RAM
 * frame with nothing to restore it.  Requires mmio.map.  Returns the offset, else
 * WASMOS_INVAL, WASMOS_ERR_KERNEL_NO_CALLER, WASMOS_ERR_KERNEL_NOT_AUTHORIZED,
 * WASMOS_ERR_KERNEL_PHYS_NOT_FIRMWARE, WASMOS_ERR_KERNEL_NO_WINDOW,
 * WASMOS_ERR_LINMEM_UNTRACKED, or WASMOS_ERR_KERNEL_TOO_LARGE when the offset does not fit
 * the signed result. */
static uint32_t warp_phys_map(uint32_t phys_lo, uint32_t phys_hi, uint32_t size, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint64_t phys = ((uint64_t)phys_hi << 32) | (uint64_t)phys_lo;
    uint64_t page = 0;
    uint32_t pages = 0;
    if ((int32_t)size <= 0 || phys_map_span(phys, size, &page, &pages) != 0)
        return (uint32_t)WASMOS_INVAL;
    uint32_t context_id = 0;
    if (!ctx || warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    if (warp_require_mmio_capability(context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    uint64_t region_bytes = (uint64_t)pages * 0x1000ULL;
    if (!pfa_range_is_firmware_table(page, region_bytes))
        return (uint32_t)WASMOS_ERR_KERNEL_PHYS_NOT_FIRMWARE;

    uint32_t held = 0;
    if (!phys_map_window_find(ctx->pid, phys, size, &held)) {
        uint8_t* linmem_base = ctx->module->getLinearMemoryRegion(0, 0);
        if (!linmem_base || !linmem_slot_contains(addr_cast(uint64_t, linmem_base)))
            return (uint32_t)WASMOS_ERR_KERNEL_NO_WINDOW;
        WarpOverlayMap* tracked = warp_overlay_map_reserve(ctx->pid);
        if (!tracked)
            return (uint32_t)WASMOS_ERR_LINMEM_UNTRACKED;
        int64_t placed = warp_linmem_place_phys(ctx, page, pages, (uint32_t)region_bytes, false);
        if (placed < 0) {
            warp_overlay_map_cancel(tracked);
            return (uint32_t)WASMOS_ERR_KERNEL_NO_WINDOW;
        }
        uint32_t off = (uint32_t)placed;
        warp_overlay_map_set(tracked, WARP_REGION_TRACK_ID(off), off, (uint32_t)region_bytes);
        /* Re-fetch: the placement's commit probe may have moved basedata. */
        linmem_base = ctx->module->getLinearMemoryRegion(0, 0);
        phys_map_window_t window = {.pid = ctx->pid,
                                    .offset = off,
                                    .phys = page,
                                    .pages = pages,
                                    .slot_va = addr_cast(uint64_t, linmem_base) + off};
        if (phys_map_window_record(&window) != 0) {
            warp_phys_map_unplace(ctx, &window);
            return (uint32_t)WASMOS_ERR_KERNEL_NO_WINDOW;
        }
        held = off + (uint32_t)(phys - page);
    }
    if (held > 0x7FFFFFFFu)
        return (uint32_t)WASMOS_ERR_KERNEL_TOO_LARGE;
    return held;
}

// ---------------------------------------------------------------------------
// IRQ routing
// ---------------------------------------------------------------------------

/* The ABI passes the line as i32, so a negative one arrives here above
 * INT32_MAX. Rejecting it first, as wasm3 does, is what keeps a guest from
 * getting "not authorized" for what is really a malformed line -- and stops
 * 0xFFFFFFFF reaching irq_register/irq_ack as a line number. */
static bool warp_irq_line_valid(uint32_t irq_line) {
    return irq_line <= 0x7FFFFFFFu;
}

/* hostcalls.yaml `irq_route_ipc`: deliver interrupts on `irq_line` as IPC messages to
 * `endpoint`.  Requires the IRQ capability.  Returns irq_register's code, or
 * WASMOS_ERR_IRQ_BAD_LINE / BAD_ENDPOINT / NOT_AUTHORIZED.  Each delivered interrupt
 * must be acknowledged with warp_irq_ack before the line is unmasked again. */
static uint32_t warp_irq_route_ipc(uint32_t irq_line, uint32_t endpoint, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (!warp_irq_line_valid(irq_line))
        return (uint32_t)WASMOS_ERR_IRQ_BAD_LINE;
    if (endpoint > 0x7FFFFFFFu)
        return (uint32_t)WASMOS_ERR_IRQ_BAD_ENDPOINT;
    if (warp_current_context_id(&context_id) != 0 || warp_require_irq_capability(context_id) != 0)
        return (uint32_t)WASMOS_ERR_IRQ_NOT_AUTHORIZED;
    return (uint32_t)irq_register(context_id, irq_line, endpoint);
}

/* hostcalls.yaml `irq_ack`: acknowledge the interrupt the caller was notified of.  Only
 * a context registered as a sharer of `irq_line` may ack, which the IRQ layer enforces
 * (WASMOS_ERR_IRQ_NOT_A_SHARER otherwise); the IRQ capability is deliberately NOT
 * re-checked, so a driver that routed a line can keep acking it.  A line shared by
 * several drivers is only unmasked once every sharer has acked, and a duplicate or late
 * ack is a benign 0 rather than an error.  Also returns WASMOS_ERR_IRQ_BAD_LINE, or
 * WASMOS_ERR_IRQ_NOT_AUTHORIZED when the caller has no context. */
static uint32_t warp_irq_ack(uint32_t irq_line, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (!warp_irq_line_valid(irq_line))
        return (uint32_t)WASMOS_ERR_IRQ_BAD_LINE;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_IRQ_NOT_AUTHORIZED;
    return (uint32_t)irq_ack(context_id, irq_line);
}

/* Configure an IRQ line's trigger/polarity (flags: bit0=level, bit1=active-low).
 * Gated by the IRQ capability; pci-bus uses it to mark PCI INTx lines
 * level/active-low. (TODO: split a dedicated irq.configure capability from
 * irq.route for tighter privilege separation — see docs/architecture/09.) */
static uint32_t warp_irq_configure(uint32_t irq_line, uint32_t flags, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    if (warp_require_irq_capability(context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    return (uint32_t)irq_configure(irq_line, flags);
}

/* hostcalls.yaml `irq_unroute`: stop delivering `irq_line` to the caller.  Requires the
 * IRQ capability.  Returns irq_unregister's code, or WASMOS_ERR_IRQ_BAD_LINE /
 * NOT_AUTHORIZED. */
static uint32_t warp_irq_unroute(uint32_t irq_line, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (!warp_irq_line_valid(irq_line))
        return (uint32_t)WASMOS_ERR_IRQ_BAD_LINE;
    if (warp_current_context_id(&context_id) != 0 || warp_require_irq_capability(context_id) != 0)
        return (uint32_t)WASMOS_ERR_IRQ_NOT_AUTHORIZED;
    return (uint32_t)irq_unregister(context_id, irq_line);
}

/* Allocate an MSI vector bound to one of the caller's endpoints. The kernel owns
 * the vector namespace; the caller passes the returned address/data pair to the
 * bus driver that programs the device (pci-bus, PCI_IPC_MSI_BIND). */
static uint32_t warp_msi_alloc(uint32_t endpoint, uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    typedef struct {
        uint32_t address_lo;
        uint32_t address_hi;
        uint32_t data;
        uint32_t vector;
    } msi_desc_t;
    uint8_t* raw = warp_mem(ctx, out_off, sizeof(msi_desc_t));
    if (!raw)
        return (uint32_t)WASMOS_ERR_MSI_BAD_ENDPOINT;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0 || warp_require_irq_capability(context_id) != 0)
        return (uint32_t)WASMOS_ERR_MSI_NOT_AUTHORIZED;
    msi_desc_t tmp;
    int rc =
        msi_alloc(context_id, endpoint, &tmp.address_lo, &tmp.address_hi, &tmp.data, &tmp.vector);
    if (rc != 0)
        return (uint32_t)rc;
    __builtin_memcpy(raw, &tmp, sizeof(tmp));
    return 0;
}

/* hostcalls.yaml `msi_free`: return an MSI vector allocated by warp_msi_alloc.  The
 * caller must hold the IRQ capability and own the vector, which msi_free checks.
 * Returns msi_free's code or WASMOS_ERR_MSI_NOT_AUTHORIZED.  The device must already
 * have been programmed to stop using the vector; this only frees the kernel binding. */
static uint32_t warp_msi_free(uint32_t vector, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0 || warp_require_irq_capability(context_id) != 0)
        return (uint32_t)WASMOS_ERR_MSI_NOT_AUTHORIZED;
    return (uint32_t)msi_free(context_id, vector);
}

/* Poke a memory-mapped device register (pci-bus placing an MSI-X table entry).
 * mmio_write32_phys refuses anything overlapping system RAM, so the mmio.map
 * capability buys MMIO access, not arbitrary physical memory access. */
static uint32_t warp_mmio_write32(uint32_t phys_lo, uint32_t phys_hi, uint32_t value, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0 || warp_require_mmio_capability(context_id) != 0)
        return (uint32_t)WASMOS_ERR_MSI_NOT_AUTHORIZED;
    uint64_t phys = ((uint64_t)phys_hi << 32) | (uint64_t)phys_lo;
    return (uint32_t)mmio_write32_phys(phys, value);
}

// ---------------------------------------------------------------------------
// Serial / input
// ---------------------------------------------------------------------------

static uint32_t warp_serial_register(uint32_t endpoint, void* ctx_) {
    (void)ctx_;
    return (uint32_t)serial_register_remote_driver(endpoint);
}

/* hostcalls.yaml `input_push`: append the low byte of `ch` to the kernel's serial input
 * queue, as a keyboard driver injecting a decoded character.  Higher bits are discarded.
 * Returns 0; a full queue is not reported. */
static uint32_t warp_input_push(uint32_t ch, void* ctx_) {
    (void)ctx_;
    serial_input_push((uint8_t)(ch & 0xFF));
    return 0;
}

/* hostcalls.yaml `input_read`: take one byte from the kernel's serial input queue.
 * Does not block.  Returns the byte (0..255), or WASMOS_AGAIN when nothing is queued —
 * an empty queue is a retry condition, not a failure. */
static uint32_t warp_input_read(void* ctx_) {
    (void)ctx_;
    uint8_t ch = 0;
    /* nothing queued is not a failure */
    return serial_input_read(&ch) ? (uint32_t)ch : (uint32_t)WASMOS_AGAIN;
}

// ---------------------------------------------------------------------------
// Framebuffer
// ---------------------------------------------------------------------------

static uint32_t warp_framebuffer_pixel(uint32_t x, uint32_t y, uint32_t color, void* ctx_) {
    (void)ctx_;
    return (uint32_t)framebuffer_put_pixel(x, y, color);
}

/* hostcalls.yaml `framebuffer_info`: write the framebuffer geometry record to guest
 * offset `out_off`.  `len` is the caller's buffer size and must be at least
 * sizeof(framebuffer_info_t), otherwise WASMOS_ERR_FRAMEBUFFER_TOO_SMALL; exactly
 * sizeof(framebuffer_info_t) bytes are written regardless of a larger `len`.  Returns 0
 * on success, or WASMOS_INVAL / framebuffer_get_info's code /
 * WASMOS_ERR_KERNEL_BAD_POINTER. */
static uint32_t warp_framebuffer_info(uint32_t out_off, uint32_t len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)len <= 0)
        return (uint32_t)WASMOS_INVAL;
    if ((int32_t)len < (int32_t)sizeof(framebuffer_info_t))
        return (uint32_t)WASMOS_ERR_FRAMEBUFFER_TOO_SMALL;
    framebuffer_info_t info;
    __builtin_memset(&info, 0, sizeof(info));
    wasmos_error_code_t info_rc = framebuffer_get_info(&info);
    if (info_rc != WASMOS_OK)
        return (uint32_t)info_rc;
    uint8_t* out = warp_mem(ctx, out_off, sizeof(framebuffer_info_t));
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    __builtin_memcpy(out, &info, sizeof(info));
    return 0;
}

/* hostcalls.yaml `framebuffer_map`: remap the guest window at `wasm_off` onto the
 * framebuffer's physical pages, so stores into linear memory go straight to the display.
 * `size` must be page-aligned and cover the whole framebuffer, and the window's host
 * address must land on a page boundary — the caller picks `wasm_off`, so a misfit is
 * WASMOS_ERR_KERNEL_UNALIGNED rather than a relocation.  Requires the MMIO-map
 * capability.  Returns 0 on success, otherwise a negative code.  The remap replaces the
 * previous backing of that window; nothing restores it.
 * FIXME(framebuffer-map-reap): the framebuffer's frames stay mapped in the linear-memory
 * slot and are not recorded, so the slot decommit at reap frees them into the allocator,
 * and the slot frames replaced here leak (#169). */
static uint32_t warp_framebuffer_map(uint32_t wasm_off, uint32_t size, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)size <= 0)
        return (uint32_t)WASMOS_INVAL;
    if (size & 0xFFF)
        return (uint32_t)WASMOS_ERR_KERNEL_UNALIGNED;
    framebuffer_info_t info;
    __builtin_memset(&info, 0, sizeof(info));
    wasmos_error_code_t info_rc = framebuffer_get_info(&info);
    if (info_rc != WASMOS_OK)
        return (uint32_t)info_rc;
    if (size < info.framebuffer_size)
        return (uint32_t)WASMOS_ERR_FRAMEBUFFER_TOO_SMALL;
    /* Split, so "no caller" and "not permitted to map MMIO" stay distinct. */
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    if (warp_require_mmio_capability(context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    uint8_t* lmem = warp_linear_mem_window(ctx, wasm_off, size);
    if (!lmem)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_WINDOW;
    if (addr_cast(uint64_t, lmem) & 0xFFF)
        return (uint32_t)WASMOS_ERR_KERNEL_UNALIGNED;
    uint64_t virt = addr_cast(uint64_t, lmem);
    uint64_t phys = info.framebuffer_base;
    uint64_t pages = (uint64_t)size / 0x1000ULL;
    for (uint64_t i = 0; i < pages; ++i) {
        paging_unmap_4k(virt + i * 0x1000ULL);
        if (paging_map_4k(virt + i * 0x1000ULL, phys + i * 0x1000ULL, 3ULL) < 0)
            return (uint32_t)WASMOS_ERR_KERNEL_MAP_FAILED;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Boot config
// ---------------------------------------------------------------------------

static uint32_t warp_boot_config_size(void* ctx_) {
    (void)ctx_;
    if (!g_warp_boot_info || !g_warp_boot_info->boot_config ||
        g_warp_boot_info->boot_config_size == 0)
        return (uint32_t)WASMOS_NOENT;
    return (uint32_t)g_warp_boot_info->boot_config_size;
}

/* hostcalls.yaml `boot_config_copy`: copy exactly `len` bytes of the boot config blob
 * starting at `offset` into guest memory at `buf_off`.  Unlike initfs_entry_copy this
 * refuses a range that runs past the end (WASMOS_INVAL) instead of clamping it, and
 * returns 0 on success rather than a byte count.  WASMOS_NOENT when no boot config was
 * handed over, WASMOS_ERR_KERNEL_BAD_POINTER for a guest range outside linear memory. */
static uint32_t warp_boot_config_copy(uint32_t buf_off, uint32_t len, uint32_t offset, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    /* The size check belongs here, as in wasm3: without it a zero-length boot
     * config reports success-and-nothing for offset 0 / len 0 instead of
     * "there is no boot config". */
    if (!g_warp_boot_info || !g_warp_boot_info->boot_config || !g_warp_boot_info->boot_config_size)
        return (uint32_t)WASMOS_NOENT;
    uint32_t total = (uint32_t)g_warp_boot_info->boot_config_size;
    if (offset > total || len > total - offset)
        return (uint32_t)WASMOS_INVAL;
    if (len == 0)
        return 0;
    uint8_t* dst = warp_mem(ctx, buf_off, len);
    if (!dst)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    const uint8_t* src = static_cast<const uint8_t*>(g_warp_boot_info->boot_config);
    __builtin_memcpy(dst, src + offset, len);
    return 0;
}

// ---------------------------------------------------------------------------
// initfs_find_path
// ---------------------------------------------------------------------------

/* ASCII case-insensitive string equality — matches wasm3's strcasecmp-based
 * initfs path matching so both runtimes resolve the same names. */
static bool warp_path_ieq(const char* a, const char* b) {
    for (;; ++a, ++b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb + 32);
        if (ca != cb)
            return false;
        if (ca == '\0')
            return true;
    }
}

/* hostcalls.yaml `initfs_find_path`: resolve the `path_len` guest bytes at `path_off`
 * to an initfs entry index.  Matching is ASCII case-insensitive; leading '/' and an
 * "init/" prefix are stripped, and an entry matches on either its full stored path or
 * its basename, so "/init/foo.wasm", "foo.wasm" and "dir/foo.wasm" can all resolve.
 * Returns the entry index, or WASMOS_INVAL, WASMOS_ERR_FS_PATH_TOO_LONG for 112 bytes
 * or more, WASMOS_ERR_FS_NO_IMAGE, WASMOS_ERR_FS_NOT_FOUND,
 * WASMOS_ERR_KERNEL_BAD_POINTER. */
static uint32_t warp_initfs_find_path(uint32_t path_off, uint32_t path_len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)path_len <= 0)
        return (uint32_t)WASMOS_INVAL;
    if (path_len >= 112u)
        return (uint32_t)WASMOS_ERR_FS_PATH_TOO_LONG;
    const uint8_t* raw = warp_mem(ctx, path_off, path_len);
    if (!raw)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    char local_path[112];
    __builtin_memcpy(local_path, raw, path_len);
    local_path[path_len] = '\0';
    uint32_t ri = 0;
    while (local_path[ri] == '/')
        ri++;
    if ((local_path[ri] == 'i' || local_path[ri] == 'I') &&
        (local_path[ri + 1] == 'n' || local_path[ri + 1] == 'N') &&
        (local_path[ri + 2] == 'i' || local_path[ri + 2] == 'I') &&
        (local_path[ri + 3] == 't' || local_path[ri + 3] == 'T') && local_path[ri + 4] == '/')
        ri += 5;
    if (local_path[ri] == '\0')
        return (uint32_t)WASMOS_INVAL;
    const wasmos_initfs_header_t* hdr = nullptr;
    const uint8_t* base = nullptr;
    if (warp_initfs_header_get(&hdr, &base) != 0)
        return (uint32_t)WASMOS_ERR_FS_NO_IMAGE;
    for (uint32_t i = 0; i < hdr->entry_count; ++i) {
        wasmos_initfs_entry_t e;
        if (warp_initfs_entry_at(i, &e) != 0)
            continue;
        if (warp_path_ieq(e.path, &local_path[ri]))
            return i;
        const char* bn = e.path;
        for (uint32_t j = 0; e.path[j]; ++j)
            if (e.path[j] == '/')
                bn = &e.path[j + 1];
        if (warp_path_ieq(bn, &local_path[ri]))
            return i;
    }
    return (uint32_t)WASMOS_ERR_FS_NOT_FOUND;
}

// ---------------------------------------------------------------------------
// Early log
// ---------------------------------------------------------------------------

static uint32_t warp_early_log_size(void* ctx_) {
    (void)ctx_;
    return (uint32_t)serial_early_log_size();
}

/* hostcalls.yaml `early_log_copy`: copy exactly `len` bytes of the pre-service serial
 * log starting at `offset` into guest memory at `buf_off`.  A range past the end is
 * refused with WASMOS_INVAL, not clamped.  Returns 0 on success and for len == 0, or
 * WASMOS_ERR_KERNEL_BAD_POINTER.  The log can still be appended to, so a size read
 * earlier may already be stale. */
static uint32_t warp_early_log_copy(uint32_t buf_off, uint32_t len, uint32_t offset, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t total = (uint32_t)serial_early_log_size();
    if (offset > total || len > total - offset)
        return (uint32_t)WASMOS_INVAL;
    if (len == 0)
        return 0;
    uint8_t* dst = warp_mem(ctx, buf_off, len);
    if (!dst)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    serial_early_log_copy(dst, offset, len);
    return 0;
}

/* hostcalls.yaml `kmsg_read`: page the kernel log ring by sequence number.  The
 * ring is read under the serial lock with interrupts off, so it is copied out in
 * bounce-sized pieces; a piece that no longer starts where the previous one ended
 * (the bytes were overwritten in between) ends the read, and the guest's next call
 * reports the gap.  Returns the bytes copied, WASMOS_INVAL, or
 * WASMOS_ERR_KERNEL_BAD_POINTER. */
static uint32_t warp_kmsg_read(uint32_t buf_off, uint32_t len, uint32_t seq_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    if ((int32_t)len < 0)
        return (uint32_t)WASMOS_INVAL;
    uint8_t* dst = len ? warp_mem(ctx, buf_off, len) : nullptr;
    uint8_t* seq_ptr = warp_mem(ctx, seq_off, sizeof(uint64_t));
    if ((len && !dst) || !seq_ptr)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint64_t want = 0;
    __builtin_memcpy(&want, seq_ptr, sizeof(want));
    uint64_t start = want;
    uint32_t copied = 0;
    uint8_t bounce[256];
    do {
        uint64_t at = start + copied;
        uint32_t chunk =
            len - copied < (uint32_t)sizeof(bounce) ? len - copied : (uint32_t)sizeof(bounce);
        int32_t n = serial_kmsg_read(copied ? &at : &start, bounce, chunk);
        if (n < 0)
            return (uint32_t)n;
        if (copied && at != start + copied)
            break;
        if (n > 0)
            __builtin_memcpy(dst + copied, bounce, (uint32_t)n);
        copied += (uint32_t)n;
        if ((uint32_t)n < chunk)
            break;
    } while (copied < len);
    __builtin_memcpy(seq_ptr, &start, sizeof(start));
    return copied;
}

/* hostcalls.yaml `kmsg_subscribe`: wake `endpoint`, which the caller must own, on
 * kernel-log appends (serial_kmsg_subscribe).  Returns 0,
 * WASMOS_ERR_KERNEL_NOT_AUTHORIZED, WASMOS_ERR_KERNEL_NO_SUBSCRIBER_SLOT, or
 * WASMOS_ERR_KERNEL_NO_CALLER. */
static uint32_t warp_kmsg_subscribe(uint32_t endpoint, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    return (uint32_t)serial_kmsg_subscribe(context_id, endpoint);
}

/* A mark is dropped: wasm3 implements it and this backend does not.  Reports success so
 * a guest that instruments itself runs identically under both runtimes. */
static uint32_t warp_debug_mark(uint32_t /*tag*/, void* ctx_) {
    (void)ctx_;
    return 0;
}

/* Dump the caller's page-table kernel mappings to the kernel log and verify that no
 * identity low slot survives in the root the caller actually executes against.
 * Returns 0, WASMOS_ERR_KERNEL_LOW_SLOT_PRESENT when that verification fails, or
 * WASMOS_ERR_KERNEL_NO_CALLER when the caller or its context root cannot be resolved.
 *
 * TWO ROOTS, and they are not the same table.  A WARP guest does NOT execute against
 * mm_context_root_table(proc->context_id): measured on a booted CLI, the context root
 * was 0x2c31000 while the live CR3 on the host-call path was 0x2cd8000, and the context
 * root's PML4[1] -- the slot covering USER_VA_MIN, where WARP_R3_JIT_BASE and
 * WARP_R3_LINMEM_BASE live -- was empty.  warp_ring3_sync_linmem_user_window and
 * warp_mem_ring3_map_linmem publish guest windows into paging_get_current_root_table(),
 * not into the context root.
 *
 * The low-slot invariant therefore belongs to the ACTIVE root.  Verifying the context
 * root instead reports a failure on every healthy boot -- that root legitimately keeps
 * its low slot, because no ring-3 code runs against it.  The wasm3 counterpart verifies
 * the context root correctly, because the ring-3 paths it can see (process_set_user_entry
 * and the native user-thread spawn) do run against that root and strip the slot there.
 *
 * A host call can also arrive with the KERNEL root active, in which case there is no
 * ring-3 root to hold to the invariant and only the dump is produced -- the same guard
 * warp_ring3_sync_linmem_user_window uses to stay safe on a ring-0 call. */
static uint32_t warp_kmap_dump(void* ctx_) {
    (void)ctx_;
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0) {
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    }
    uint64_t ctx_root = mm_context_root_table(proc->context_id);
    if (!ctx_root) {
        return (uint32_t)WASMOS_ERR_KERNEL_NO_CALLER;
    }
    uint64_t active_root = paging_get_current_root_table();
    uint64_t kernel_root = paging_get_root_table();

    klog_printf("[kmap] pid=%u ctx_root=%016llx active_root=%016llx\n",
                (unsigned)proc->pid,
                (unsigned long long)ctx_root,
                (unsigned long long)active_root);
    paging_dump_user_root_kernel_mappings(ctx_root);
    if (active_root != 0 && active_root != ctx_root) {
        klog_write("[kmap] active root:\n");
        paging_dump_user_root_kernel_mappings(active_root);
    }
    if (active_root != 0 && active_root != kernel_root &&
        paging_verify_user_root_no_low_slot(active_root, 1) != 0) {
        return (uint32_t)WASMOS_ERR_KERNEL_LOW_SLOT_PRESENT;
    }
    return 0;
}

/* Same dump as warp_kmap_dump, for every active process rather than the caller, each
 * labelled with its pid so the page-table lines are attributable.
 *
 * Dumps CONTEXT roots only, and verifies nothing.  A process's active root is the CR3 of
 * whichever CPU is running it, which is not observable from here -- and per
 * warp_kmap_dump the context root is the wrong table to hold the low-slot invariant to,
 * so verifying it would report a failure for every WARP process on a healthy boot.
 * A process whose entry, context, or root cannot be resolved is skipped.
 *
 * Returns 0 when at least one context was dumped, otherwise
 * WASMOS_ERR_KERNEL_NO_CONTEXT_DUMPED.  Every skip above is silent, so the trailing count is
 * what distinguishes a dump that covered the system from one that covered nothing; without
 * it, a caller receiving success cannot tell the two apart, and neither can a test. */
static uint32_t warp_kmap_dump_all(void* ctx_) {
    (void)ctx_;
    uint32_t count = process_count_active();
    uint32_t dumped = 0;

    klog_write("[kmap] contexts begin\n");
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t pid = 0;
        uint32_t parent_pid = 0;
        const char* name = 0;
        if (process_info_at_ex(i, &pid, &parent_pid, &name) != 0) {
            continue;
        }
        process_t* proc = process_get(pid);
        if (!proc || proc->context_id == 0) {
            continue;
        }
        uint64_t root = mm_context_root_table(proc->context_id);
        if (!root) {
            continue;
        }
        klog_printf("[kmap] pid=%u name=%s ctx_root=%016llx\n",
                    (unsigned)pid,
                    name ? name : "?",
                    (unsigned long long)root);
        dumped++;
        paging_dump_user_root_kernel_mappings(root);
    }
    klog_printf("[kmap] contexts end count=%u\n", (unsigned)dumped);
    return dumped == 0 ? (uint32_t)WASMOS_ERR_KERNEL_NO_CONTEXT_DUMPED : 0u;
}
/* Stub, as recorded in abi/hostcalls.yaml (id 49): reports an empty ready queue
 * rather than the live count wasm3 returns, so a guest cannot use this to size
 * the runqueue under WARP.
 * TODO(warp-sched-stats): return process_ready_count() as the wasm3 side does. */
static uint32_t warp_sched_ready_count(void* ctx_) {
    (void)ctx_;
    return 0;
}
/* hostcalls.yaml `sched_cpu_count`: number of CPUs the kernel brought up. */
static uint32_t warp_sched_cpu_count(void* ctx_) {
    (void)ctx_;
    return (uint32_t)g_cpu_count;
}
/* hostcalls.yaml `kernel_runtime`: which WASM backend the guest is running under.
 * 1 = WARP; the wasm3 build of this call answers differently, and it is the supported
 * way for a guest to tell the two apart at runtime. */
static uint32_t warp_kernel_runtime(void* ctx_) {
    (void)ctx_;
    return 1u; /* WARP */
}

/* hostcalls.yaml `physmem_stats`: write {total_bytes, free_bytes} as two u64s at guest
 * offset `out_off`.  Returns 0 on success or WASMOS_ERR_KERNEL_BAD_POINTER.  A
 * snapshot: free_bytes can change before the guest reads it. */
static uint32_t warp_physmem_stats(uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    typedef struct {
        uint64_t total_bytes;
        uint64_t free_bytes;
    } physmem_stats_t;
    uint8_t* raw = warp_mem(ctx, out_off, sizeof(physmem_stats_t));
    if (!raw)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    physmem_stats_t tmp;
    tmp.total_bytes = pfa_total_bytes();
    tmp.free_bytes = pfa_free_bytes();
    __builtin_memcpy(raw, &tmp, sizeof(tmp));
    return 0;
}

/* hostcalls.yaml `ipc_recv_messages` / `ipc_try_recv_messages`: resolve the guest's
 * message array of `len` bytes at `out_off`, then receive into it (warp_ipc_recv_into).
 * A `len` that holds no whole message is refused before guest memory is touched. */
/* The array is resolved before the receive so that a bad range is refused with
 * nothing dequeued. A blocking receive then checks it again: while the caller waits,
 * another of its threads may map a read-only window over the range, which the ring-3
 * dispatch's check before the call cannot see, and the write goes through the kernel
 * alias, which that window leaves read-only (warp_guest_out_writable). Refused then,
 * the dequeued message stays the caller's last-received message (ipc_last_message). */
static uint32_t warp_ipc_recv_messages_common(uint32_t endpoint, uint32_t out_off, uint32_t len,
                                              void* ctx_, int block) {
    if (ipc_guest_message_capacity((int32_t)len) == 0u)
        return (uint32_t)WASMOS_INVAL;
    uint8_t* out = warp_mem(warp_call_ctx(ctx_), out_off, len);
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint32_t rc = warp_ipc_recv_first(endpoint, (int32_t)len, block);
    if ((int32_t)rc <= 0)
        return rc;
    if (block) {
        out = warp_guest_out_writable(ctx_, out_off, len)
                  ? warp_mem(warp_call_ctx(ctx_), out_off, len)
                  : nullptr;
        if (!out)
            return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    return warp_ipc_recv_rest(endpoint, out, (int32_t)len);
}

static uint32_t warp_ipc_recv_messages(uint32_t endpoint, uint32_t out_off, uint32_t len,
                                       void* ctx_) {
    return warp_ipc_recv_messages_common(endpoint, out_off, len, ctx_, 1);
}

static uint32_t warp_ipc_try_recv_messages(uint32_t endpoint, uint32_t out_off, uint32_t len,
                                           void* ctx_) {
    return warp_ipc_recv_messages_common(endpoint, out_off, len, ctx_, 0);
}

/* hostcalls.yaml `ipc_select_wait_recv`: the wait of ipc_select_wait /
 * ipc_select_wait_timeout, then a non-blocking receive from `endpoint` alone. The
 * array is resolved before the wait, so a bad range is refused with nothing
 * waited for or dequeued, and checked again after it, for the reason
 * warp_ipc_recv_messages_common gives. An untimed wait whose wake finds the set
 * empty (another receiver took the message) waits again; a timed one reports the
 * timeout, as ipc_select_wait_timeout does. */
static uint32_t warp_ipc_select_wait_recv(uint32_t sel_id, uint32_t endpoint, uint32_t out_off,
                                          uint32_t len, uint32_t timeout_ms, void* ctx_) {
    if (ipc_guest_message_capacity((int32_t)len) == 0u || (int32_t)timeout_ms < 0)
        return (uint32_t)WASMOS_INVAL;
    if ((int32_t)endpoint < 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (!warp_mem(warp_call_ctx(ctx_), out_off, len))
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    uint32_t ready = timeout_ms != 0u ? warp_ipc_select_wait_timeout(sel_id, timeout_ms, ctx_)
                                      : warp_ipc_select_wait(sel_id, ctx_);
    if ((int32_t)ready < 0)
        return ready;
    uint32_t rc = warp_ipc_recv_first(endpoint, (int32_t)len, 0);
    if ((int32_t)rc <= 0)
        return rc;
    uint8_t* out = warp_guest_out_writable(ctx_, out_off, len)
                       ? static_cast<uint8_t*>(warp_mem(warp_call_ctx(ctx_), out_off, len))
                       : nullptr;
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    return warp_ipc_recv_rest(endpoint, out, (int32_t)len);
}

/* hostcalls.yaml `ipc_last_message`: the caller's last-received message at guest
 * offset `out_off`. */
static uint32_t warp_ipc_last_message(uint32_t out_off, void* ctx_) {
    uint8_t* out = warp_mem(warp_call_ctx(ctx_), out_off, IPC_GUEST_MESSAGE_BYTES);
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    return warp_ipc_last_message_into(out);
}

/* hostcalls.yaml `ipc_endpoint_next`: the next endpoint after `after` owned by `pid`
 * (0 = any), as a wasmos_ipc_endpoint_info_t at guest offset `out_off`. */
static uint32_t warp_ipc_endpoint_next(uint32_t after, uint32_t pid, uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint8_t* raw = warp_mem(ctx, out_off, sizeof(hostcall_ipc_endpoint_info_t));
    if (!raw)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    hostcall_ipc_endpoint_info_t tmp;
    int32_t rc = hostcall_ipc_endpoint_next(after, pid, &tmp);
    if (rc != WASMOS_OK)
        return (uint32_t)rc;
    __builtin_memcpy(raw, &tmp, sizeof(tmp));
    return 0;
}

/* hostcalls.yaml `ipc_endpoint_contacts`: `endpoint`'s hangup destinations from
 * `start`, as u32s into the `len` bytes at guest offset `out_off`; returns the total. */
static uint32_t warp_ipc_endpoint_contacts(uint32_t endpoint, uint32_t start, uint32_t out_off,
                                           uint32_t len, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t cap = len / (uint32_t)sizeof(uint32_t);
    uint32_t* out = nullptr;
    if (cap) {
        out = reinterpret_cast<uint32_t*>(warp_mem(ctx, out_off, cap * sizeof(uint32_t)));
        if (!out)
            return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    return (uint32_t)hostcall_ipc_endpoint_contacts(endpoint, start, out, cap);
}

/* hostcalls.yaml `linmem_slots`: write {used, limit, total} as three u32s at guest
 * offset `out_off` (wasmos_linmem_slot_stats_t). */
static uint32_t warp_linmem_slots(uint32_t out_off, void* ctx_) {
    auto* ctx = warp_call_ctx(ctx_);
    uint32_t tmp[3];
    uint8_t* raw = warp_mem(ctx, out_off, sizeof(tmp));
    if (!raw)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    linmem_slot_stats(&tmp[0], &tmp[1], &tmp[2]);
    __builtin_memcpy(raw, tmp, sizeof(tmp));
    return 0;
}

/* AssemblyScript runtime abort(msg, file, line, column) → exit process.
 * Called by AS-compiled modules on assertion failure or trap.
 * WASM signature: void(i32,i32,i32,i32). */
static void warp_env_abort(uint32_t msg, uint32_t file, uint32_t line, uint32_t column,
                           void* ctx_) {
    (void)msg;
    (void)file;
    (void)line;
    (void)column;
    (void)ctx_;
    process_t* proc = process_get(process_current_pid());
    if (proc) {
        process_set_exit(proc, -1, PROC_EXIT_REASON_TRAPPED);
        process_yield(PROCESS_RUN_EXITED);
    }
}

/* WASMOS_SYMBOLS(LINK) is generated from abi/hostcalls.yaml
 * (scripts/gen_abi_hostcalls.py) and expands the whole host-call list through
 * the caller-supplied LINK macro, so no table can drift out of sync with the
 * IDL.  Table position is the ring-3 host-call id.
 *
 * The kernel instantiates it exactly once, through R3_LINK below, producing
 * Linkage::DYNAMIC entries.  A STATIC entry would bake kernel function pointers
 * into the compiled code, which ring-3 guests cannot call and which
 * initFromCompiledBinary — the tail of every module init path — rejects with
 * Wrong_type. */
#include "wasmos_symbols_warp.inc"

// Context accessor — called from warp_driver.cpp after WasmModule construction
// to wire up the per-module call context so host functions can access linear
// memory and the calling pid.
static WarpCallContext* ctx_acquire(uint32_t pid) {
    if (pid == 0) {
        return nullptr;
    }
    WarpCallContext* c = static_cast<WarpCallContext*>(pid_map_put(&g_ctx_map, pid));
    if (!c) {
        return nullptr; // out of memory — genuine, not a fixed cap
    }
    /* hashmap_put zeroes new entries and returns existing ones unchanged. */
    c->pid = pid;
    c->boot_info = g_warp_boot_info;
    return c;
}

/* Contracts for warp_bind_module / warp_context_for_pid / warp_ctx_release_pid are on
 * their declarations in warp/link.h. */
void warp_bind_module(vb::WasmModule* module, uint32_t pid) {
    WarpCallContext* c = ctx_acquire(pid);
    if (!c) {
        return;
    }
    c->module = module;
    c->pid = pid;
    module->setContext(c);
}

void warp_bind_driver(uint32_t pid, wasm_driver_t* driver) {
    WarpCallContext* c = ctx_find(pid);
    if (c) {
        c->driver = driver;
    }
}

void* warp_context_for_pid(uint32_t pid) {
    return ctx_acquire(pid);
}

void warp_ctx_release_pid(uint32_t pid) {
    pid_map_remove(&g_ctx_map, pid);
}

/* Release ALL per-pid WARP state for an exiting process.  Called once from
 * process_reap() (the single funnel, alongside wasm3_heap_release /
 * native_driver_heap_release).  Without this, the per-pid slot pools below
 * accumulate one dead entry per spawn and eventually wedge new spawns.  This
 * only clears bookkeeping (hashmap entry + slot tags); the heavyweight ring-3
 * teardown stays in wasm_driver_stop(), so this path touches no page tables. */
/* Unmap every firmware table `pid`'s phys_map windows placed in its linear-memory slot.
 * The slot's decommit frees every frame still mapped there, and these frames are the
 * firmware's, so this comes before any decommit: before the module is deleted
 * (wasm_driver_stop -- the module's linear memory is the slot) and before
 * warp_heap_release.  Idempotent: a released window is gone from the table. */
extern "C" void warp_phys_map_release_pid(uint32_t pid) {
    phys_map_window_release_pid(pid, warp_phys_map_unmap_slot);
}

extern "C" void warp_release_pid(uint32_t pid) {
    if (pid == 0) {
        return;
    }
    pid_map_remove(&g_ctx_map, pid);
    pid_map_remove(&g_ipc_last_map, pid);
    pid_map_remove(&g_fs_peer_map, pid);
    /* Reclaim the per-pid block buffer pages before dropping the slot, else the
     * 2 pages leak on every process exit. */
    /* Removed under g_pid_maps_lock before the owner's reference is dropped, so a
     * block_buffer_copy/write still running on another thread of the process
     * either finds no slot or has already pinned the frames (warp_block_pin_own). */
    uint64_t block_phys = 0;
    ksync_spinlock_lock(&g_pid_maps_lock);
    if (auto* bslot = static_cast<WarpBlockSlot*>(hashmap_get(&g_block_map, pid))) {
        block_phys = bslot->phys;
    }
    (void)hashmap_remove(&g_block_map, pid);
    ksync_spinlock_unlock(&g_pid_maps_lock);
    if (block_phys) {
        pfa_free_pages(block_phys, WARP_BLOCK_BUF_PAGES);
    }
    /* Every window record of the process: block buffer, regions, xfer overlays. */
    warp_overlay_map_release_pid(pid);
    linmem_arena_release_pid(pid);
    warp_phys_map_release_pid(pid);
    /* Per-pid WARP heap config (warp/shim.cpp). */
    warp_heap_release(pid);
}

/* process_reap() calls both backends' release hooks unconditionally; in a WARP kernel
 * no wasm3 per-pid state exists, so this one does nothing. */
/* A WARP guest runs in ring 3 and never faults in kernel mode on its own
 * stores, so there is no wasm3 checkpoint to resume at (wasm3_trap.h). */
extern "C" uintptr_t wasm3_trap_fault(uint64_t addr, int is_write) {
    (void)addr;
    (void)is_write;
    return 0;
}

extern "C" void wasm3_release_pid(uint32_t pid) {
    (void)pid;
}

#ifdef WASMOS_WASM_RUNTIME_WARP
// ---------------------------------------------------------------------------
// Ring-3 DYNAMIC_LINK symbol table — trampoline VAs as function pointers.
//
// Each R3_LINK entry uses the HC trampoline stub for that HC ID as the `ptr`.
// When WARP's JIT code in ring-3 calls a DYNAMIC_LINK function, it loads the
// ptr from the basedata indirection table (at user VA linMem - offset) and
// calls it.  The ptr is the user-space HC stub address.  The stub raises
// syscall WARP_HC_SYSCALL_BASE + hc_id; the kernel dispatches to
// warp_ring3_dispatch(hc_id, frame).
//
// R3_LINK uses __COUNTER__ to assign sequential HC IDs matching the
// WASMOS_SYMBOLS expansion order. g_r3_sym_counter_base must be declared
// immediately before the expansion so the counter offset is 0-indexed.
// ---------------------------------------------------------------------------

vb::Span<vb::NativeSymbol const> warp_wasmos_symbols_ring3(void) {
    static constexpr int g_r3_sym_counter_base = __COUNTER__;
#define R3_LINK(module, name, fnc)                                                                 \
    vb::NativeSymbol {                                                                             \
        vb::NativeSymbol::Linkage::DYNAMIC, module, name,                                          \
            vb::function_traits<vb::remove_noexcept_t<decltype(fnc)>>::getSignature(),             \
            reinterpret_cast<void const*>(WARP_R3_HC_TRAMPOLINE +                                  \
                                          (uint64_t)(__COUNTER__ - g_r3_sym_counter_base - 1) *    \
                                              WARP_R3_HC_STUB_BYTES)                               \
    }
    static vb::NativeSymbol syms[] = {WASMOS_SYMBOLS(R3_LINK)};
#undef R3_LINK
    return vb::Span<vb::NativeSymbol const>(syms, sizeof(syms) / sizeof(syms[0]));
}

// ---------------------------------------------------------------------------
// Ring-3 hostcall dispatch
//
// Called from syscall_dispatch when a ring-3 host-call stub raises a syscall
// numbered in [WARP_HC_SYSCALL_BASE, WARP_HC_SYSCALL_BASE + WARP_HC_MAX).
// hc_id = number - WARP_HC_SYSCALL_BASE (== HC index in WASMOS_SYMBOLS order).
//
// Arguments are read through arch_warp_r3_hostcall_arg (arch/warp_ring3_arch.h),
// which knows the architecture's native calling convention: registers first,
// then the caller's user stack.
// ctx_ is always the last argument, passed by the JIT from the DYNAMIC_LINK
// basedata slot (which holds the kernel WarpCallContext* set by warp_bind_module).
// ---------------------------------------------------------------------------

/* Arg-unpacking dispatch generated from abi/hostcalls.yaml
 * (scripts/gen_abi_hostcalls.py); warp_ring3_dispatch decodes the frame. */
#include "wasmos_ring3_dispatch.inc"

extern "C" uint32_t warp_ring3_dispatch(uint32_t hc_id, void* frame_ptr) {
    return warp_ring3_dispatch_table(hc_id, static_cast<const syscall_frame_t*>(frame_ptr));
}
#endif /* WASMOS_WASM_RUNTIME_WARP */

// ---------------------------------------------------------------------------
// Public C API
// ---------------------------------------------------------------------------

extern "C" {

/* Contract on the declaration in warp/link.h. */
void warp_link_init(const boot_info_t* boot_info) {
    g_warp_boot_info = boot_info;
    warp_ipc_slots_init();
    /* Pre-sized to comfortably exceed the typical live-process count so the
     * spawn hot path does not trigger a rehash (which would malloc under the
     * preempt-guard drain). It still grows automatically if exceeded. */
    hashmap_init(&g_ctx_map, sizeof(WarpCallContext), 64);
}

#ifdef WASMOS_WASM_RUNTIME_WARP
/* Re-publish `pid`'s whole linear-memory allocation into `user_root`.  Called from the
 * context-switch path so a ring-3 WARP process resuming on any CPU sees a linear memory
 * that grew or was remapped while it was descheduled.  Unlike
 * warp_ring3_sync_linmem_user_window the root is named explicitly rather than taken
 * from the current CR3, because the target address space is not yet active.  Returns 0
 * on success, -1 for a zero pid or root, an unbound pid, or a mapping failure. */
int warp_sync_linmem_for_pid(uint32_t pid, uint64_t user_root) {
    if (pid == 0 || user_root == 0) {
        return -1;
    }
    WarpCallContext* ctx = ctx_find(pid);
    if (!ctx || !ctx->module) {
        return -1;
    }
    uint8_t* linmem = ctx->module->getLinearMemoryRegion(0, 0);
    if (!linmem) {
        return -1;
    }
    return warp_mem_ring3_map_linmem(user_root, linmem);
}
#endif

} // extern "C"

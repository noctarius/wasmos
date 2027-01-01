/* api.h - WASM import declarations for all WASMOS host system calls.
 * Each extern function maps to a kernel-provided import in the "wasmos" module.
 * These are the sole entry points from WASM user space into the kernel.
 *
 * The per-call import declarations are GENERATED from abi/hostcalls.yaml (the
 * single source of truth) and pulled in via the #include below; edit the IDL +
 * run scripts/gen_abi_hostcalls.py, never hand-edit the declaration list. This
 * header supplies the C-only context the generated decls need: the struct
 * typedefs some calls take by reference, the shared #defines, and the two
 * native-only user-mutex imports (which are not WASM host calls). */
#ifndef WASMOS_LIBC_WASMOS_API_H
#define WASMOS_LIBC_WASMOS_API_H

#include "wasmos/imports.h"
/* Packed error codes returned by host calls (single-sourced in
 * abi/errors.yaml); host-call returns are a subsystem boundary, so they
 * carry a named code rather than a bare -1. */
#include "../../../../abi/generated/c/wasmos_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Buffer-object kind selector for the generic wasmos_buffer_* host calls (the
 * xfer-buffer kind is the only one the kernel implements; any other value is
 * rejected with WASMOS_ERR_XFER_BUFFER_INVALID_KIND). The wasmos_xfer_buffer_*
 * calls are the kind-less shorthand for the same objects and take no kind. */
#define WASMOS_BUFFER_KIND_XFER 1
/* Access rights passed as the `flags` bitmask of buffer_borrow/reborrow: READ
 * lets the grantee call xfer_buffer_read, WRITE lets it call xfer_buffer_write.
 * The mask must be non-zero and contain no other bits, and a reborrow may only
 * narrow (never widen) the rights of the borrow it derives from. */
#define WASMOS_BUFFER_GRANT_READ 0x1
#define WASMOS_BUFFER_GRANT_WRITE 0x2
/* Not a right, and accepted only by an owner's borrow: with it the grantee
 * endpoint also receives the owed WASMOS_IPC_BORROW_OFFER notice, the open of a
 * completion channel (docs/architecture/33-completion-ports.md, "Opening a
 * channel"). A reborrow refuses it. */
#define WASMOS_BUFFER_GRANT_OFFER 0x4

/* Physical memory snapshot: total/free bytes as seen by the kernel PFA. */
typedef struct {
    uint64_t total_bytes;
    uint64_t free_bytes;
} wasmos_physmem_stats_t;

/* The linear-memory slot pool, filled by wasmos_linmem_slots: slots in use, the
 * limit allocation stops at, and the pool size. */
typedef struct {
    uint32_t used;
    uint32_t limit;
    uint32_t total;
} wasmos_linmem_slot_stats_t;

/* One allocated message-signalled interrupt vector, filled by wasmos_msi_alloc.
 * address/data are the opaque interrupt-controller pair a device must write to
 * raise `vector`; a driver forwards them verbatim to the bus driver that owns
 * config space (pci-bus) and never interprets them. */
typedef struct {
    uint32_t address_lo;
    uint32_t address_hi;
    uint32_t data;
    uint32_t vector;
} wasmos_msi_desc_t;

/* Per-process statistics returned by wasmos_proc_info_stats. It carries the
 * fields of the kernel's process_stats_t except host_tag (the execution
 * environment behind a brokered process, /sys/proc/<pid>/host) and
 * dispatches (/sys/proc/<pid>/dispatches), in this fixed 80-byte layout; it is a snapshot taken
 * while the process table is walked and is stale the moment it lands in guest memory.
 *
 * state: kernel process_state_t (1=READY, 2=RUNNING, 3=BLOCKED, 4=ZOMBIE,
 *     7=NEW), derived for a live process from its threads: RUNNING if one is
 *     dispatched, READY if one is runnable, otherwise BLOCKED. Enumeration skips
 *     free and mid-reap slots, so those never appear.
 * block_reason: kernel process_block_reason_t when state is BLOCKED (1=IPC,
 *     2=wait/join, 3=event wait: receive, select, futex, sleep), else 0.
 * runtime_tag: subsystem/runtime label ("WARP", "KERNEL", …), NUL-padded but
 *     NOT NUL-terminated when the tag uses all 8 bytes.
 * current_tid: the TID this process is running on the reporting CPU right now,
 *     or 0 when it is not the CPU's current process.
 * cpu_ticks: scheduler ticks summed over the process's threads.
 * linmem_bytes: guest linear memory the WASM runtime has committed; 0 for a
 *     kernel or native process.
 * thread_kstack_total_bytes: kernel stacks of all live threads.
 * runtime_bytes: other kernel memory held for the process -- the WASM runtime's
 *     allocations for it (code, module/instance state, compiler scratch), the
 *     package image the process manager copied for it, or a native driver's
 *     loaded image.
 * mem_total_bytes: linmem_bytes + thread_kstack_total_bytes + runtime_bytes.
 *     Committed memory, not resident pages: every committed page is backed.
 * last_cpu: CPU id the main thread last ran on.
 * ring: privilege ring the process's code runs in -- 3 once one of its threads
 *     was set up to run at CPL 3 / EL0 (a ring-3 native image; a WARP process
 *     from its first guest call on, so a freshly spawned one can briefly read
 *     0), 0 for code that only runs in the kernel (a ring-0 native image, the
 *     kernel's own processes). The same value as
 *     /sys/proc/<pid>/ring.
 *
 * The record is 80 bytes: `ring` sits in the 4 bytes after `last_cpu` that
 * pad the struct to its 8-byte alignment, and a binary that declares the
 * record without it reads the same size. */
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
} wasmos_proc_stats_t;

/* One IPC endpoint, filled by wasmos_ipc_endpoint_next. A snapshot taken under
 * the endpoint's lock: consistent with itself, stale once it lands here.
 *
 * owner_pid: the owning process; 0 for a kernel-owned endpoint.
 * type: 0 = message endpoint, 1 = notification endpoint.
 * queued: messages waiting in its queue.
 * notify_count: a notification endpoint's pending count; 0 otherwise.
 * waiters: threads blocked receiving on it.
 * watched: 1 when a select set watches it.
 * contact_count: endpoints it has sent to that are still alive, each of which
 *     is told when it ends (wasmos_ipc_endpoint_contacts lists them).
 * refused_count: sends it refused because its queue was full.
 * pending_hangups: hangups owed to it that wait for room in its queue. */
typedef struct {
    uint32_t id;
    uint32_t owner_pid;
    uint32_t type;
    uint32_t queued;
    uint32_t notify_count;
    uint32_t waiters;
    uint32_t watched;
    uint32_t contact_count;
    uint32_t refused_count;
    uint32_t pending_hangups;
} wasmos_ipc_endpoint_info_t;

/* Per-CPU scheduler counters filled by wasmos_sched_cpu_stats(cpu_id, out).
 * ready_count is the number of ready threads queued on that CPU summed over all
 * priority bands; running_pid is 0 when the CPU runs no process; steal_count and
 * dispatch_count are running totals (threads stolen from another CPU's queue,
 * and threads dispatched here); last_pid is the pid dispatched most recently. */
typedef struct {
    uint32_t ready_count;
    uint32_t running_pid;
    uint32_t steal_count;
    uint32_t dispatch_count;
    uint32_t last_pid;
} wasmos_sched_cpu_stats_t;

/* GOP framebuffer geometry filled by wasmos_framebuffer_info. framebuffer_base
 * is the PHYSICAL base (usable with wasmos_framebuffer_map, not dereferenceable
 * from a guest); framebuffer_size is in bytes; framebuffer_stride is PIXELS per
 * scanline and is >= framebuffer_width; framebuffer_gop_pixel_format is the raw
 * EFI_GRAPHICS_PIXEL_FORMAT value reported by firmware. */
typedef struct {
    uint64_t framebuffer_base;
    uint64_t framebuffer_size;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint32_t framebuffer_stride;
    uint32_t framebuffer_gop_pixel_format;
} wasmos_framebuffer_info_t;

/* One IPC message as ipc_recv_messages, ipc_try_recv_messages and
 * ipc_last_message write it into linear memory: eight int32 words, 32 bytes
 * (abi/hostcalls.yaml). `source` is the endpoint the sender declared as its
 * reply address and is what a server answers on; `destination` is the endpoint
 * the message was delivered to. The four args are opaque payload words whose
 * meaning belongs to `type`; by convention arg2 carries a transfer-buffer id
 * when one is involved. The order differs from ipc_last_field's field ids
 * (0=type, 1=request_id, 2=arg0, 3=arg1, 4=source, 5=destination, 6=arg2,
 * 7=arg3). */
typedef struct {
    int32_t type;
    int32_t request_id;
    int32_t arg0;
    int32_t arg1;
    int32_t arg2;
    int32_t arg3;
    int32_t source;
    int32_t destination;
} wasmos_ipc_message_t;

/* A dl_load request and its answer (docs/architecture/41-dynamic-libraries.md,
 * "dlopen"), mirrored field for field by the kernel's hostcall_dl_load_t
 * (src/kernel/include/hostcall_dl.h).
 *
 * In: version (WASMOS_DL_LOAD_VERSION); soname/soname_len, the name the library
 * is loaded as (no '/', at most WASMOS_DL_SONAME_MAX bytes); memory_base and
 * memory_size, the zeroed data block offered for the library, or 0.
 * Out: status (WASMOS_DL_*); handle, when LOADED, with start, relocs and
 * ctors, the function pointers of the library's wasm start function (0 when it
 * has none) and of its own __wasm_apply_data_relocs and __wasm_call_ctors (0
 * when it exports none), which the caller calls in that order (a start
 * function the library imports rather than defines is not supported: the
 * call fails with WASMOS_ERR_DL_UNRESOLVED); memory_size and memory_align, the
 * block the library needs, when NEED_MEMORY; needed/needed_len, the NEEDED soname to load first,
 * when NEED_LIBRARY. */
#define WASMOS_DL_LOAD_VERSION 2u
#define WASMOS_DL_SONAME_MAX 64u
#define WASMOS_DL_LOADED 0u
#define WASMOS_DL_NEED_MEMORY 1u
#define WASMOS_DL_NEED_LIBRARY 2u
/* The dl_sym handle of the main module. A library's handle is never 0. */
#define WASMOS_DL_MAIN 1u
/* The longest symbol name dl_sym looks up, in bytes. */
#define WASMOS_DL_SYMBOL_MAX 4096u
typedef struct {
    uint32_t version;
    uint32_t memory_base;
    uint32_t memory_size;
    uint32_t memory_align;
    uint32_t status;
    uint32_t handle;
    uint32_t soname_len;
    uint32_t needed_len;
    uint32_t start;
    uint32_t relocs;
    uint32_t ctors;
    char soname[64];
    char needed[64];
} wasmos_dl_load_t;

/* GENERATED "wasmos"-module host-call import declarations (source of truth:
 * abi/hostcalls.yaml via scripts/gen_abi_hostcalls.py). Included by relative
 * path so the generated header (which lives outside src/, out of the
 * format/lint scope) does not require threading -Iabi/generated/c through every
 * app/driver/service/test compile that pulls in libc. Must follow the struct
 * typedefs above (some decls take them by reference) and the WASMOS_WASM_IMPORT
 * macro from wasmos/imports.h. */
#include "../../../../abi/generated/c/wasmos_imports.h"

/* Kernel-backed recursive mutex using the wasmos_mutex_t struct in WASM memory.
 * mutex_ptr is the int32 WASM linear-memory address of the wasmos_mutex_t.
 * try_lock returns 0=acquired, 1=contended (caller must retry), <0=error.
 * unlock returns 0=released, <0=error (e.g. not the owner).
 *
 * Declared here rather than in abi/hostcalls.yaml, and exempted from the
 * --verify-source client guard by C_CLIENT_ALLOWLIST in
 * scripts/gen_abi_hostcalls.py. Only wasmos/mutex.h calls them, and only under
 * __wasm__; the native path uses the syscalls
 * (wasmos_sys_mutex_try_lock/unlock) and native drivers use the
 * mutex_try_lock/mutex_unlock entries of the wasmos_driver_api_t vtable.
 * FIXME(user-mutex-import): no kernel link table exports "wasmos"."mutex_try_lock"
 * or "mutex_unlock", so a WASM guest that actually calls these fails to
 * instantiate on an unresolved import.
 * TODO(user-mutex-futex): migrate the contended path onto futex_wait/futex_wake
 * so user mutexes stop yield-spinning (see wasmos/mutex.h). */
extern int32_t wasmos_mutex_try_lock_host(int32_t mutex_ptr)
    WASMOS_WASM_IMPORT("wasmos", "mutex_try_lock");
extern int32_t wasmos_mutex_unlock_host(int32_t mutex_ptr)
    WASMOS_WASM_IMPORT("wasmos", "mutex_unlock");

#ifdef __cplusplus
}
#endif

#endif

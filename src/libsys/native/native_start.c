/* native_start.c - the start file of a native image that runs in ring 3
 * (docs/architecture/13-runtime-and-packaging.md, "Native Payloads";
 * docs/architecture/11-ring3-isolation-and-separation.md, "Native Service
 * Isolation").
 *
 * The kernel enters such an image in user mode at _wasmos_native_start
 * (native_start_<arch>.S), which calls wasmos_native_start_main on the stack
 * the kernel built. That fills a wasmos_driver_api_t in the image's own data
 * from the system-call wrappers of wasmos/syscall_native.h, calls the image's
 * entry -- the symbol wasmos_native_entry, which the link binds to the entry
 * the manifest names (--defsym, scripts/buildgen/wasmos_rules.py native()) --
 * and ends the process with what the entry returned. So a driver written
 * against the table runs unchanged in ring 3, and every call it makes is a
 * system call the kernel checks against the calling process.
 *
 * Each entry keeps the contract wasmos_native_driver.h states for it; where a
 * system call reports differently (a negative code for a NULL pointer, a
 * two-register result) the shim converts. Context-id arguments are passed on
 * and ignored by the kernel, which acts as the calling process; so the pid
 * sched_current_pid answers, which callers pass as those arguments, is read
 * once at start and is a load from then on (a process's pid never changes).
 * Pointers the
 * table returns (vm_map, xfer_buffer_acquire, dma_region_alloc) are user
 * addresses of the calling process. */
#include <stdint.h>
#include "wasmos_native_driver.h"
#include "wasmos_status.h"
#include "wasmos_constants.h"
#include "wasmos/syscall_native.h"

/* IPC_ENDPOINT_NONE (src/kernel/include/ipc.h): the endpoint id no endpoint
 * has. */
#define NATIVE_START_ENDPOINT_NONE 0xFFFFFFFFu

/* The image's entry, bound at link time. */
extern int wasmos_native_entry(wasmos_driver_api_t* api);

/* Called by _wasmos_native_start; does not return. */
__attribute__((noreturn)) void wasmos_native_start_main(void);

static int ns_console_write(const char* ptr, int len) {
    if (!ptr || len <= 0) {
        return WASMOS_INVAL;
    }
    return (int)wasmos_sys_console_write(ptr, (uint32_t)len);
}

static int ns_console_read(char* ptr, int len) {
    if (!ptr || len <= 0) {
        return WASMOS_INVAL;
    }
    return (int)wasmos_sys_console_read(ptr, (uint32_t)len);
}

static int ns_framebuffer_info(nd_framebuffer_info_t* out) {
    if (!out) {
        return WASMOS_INVAL;
    }
    return (int)wasmos_sys_framebuffer_info(out);
}

static int ns_framebuffer_pixel(uint32_t x, uint32_t y, uint32_t color) {
    return (int)wasmos_sys_framebuffer_pixel(x, y, color);
}

static int ns_io_in8(uint16_t port, uint8_t* out) {
    if (!out) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    wasmos_sysret2_t r = wasmos_sys_io_in8(port);
    if (r.r0 < 0) {
        return (int)r.r0;
    }
    *out = (uint8_t)r.r1;
    return 0;
}

static int ns_io_in16(uint16_t port, uint16_t* out) {
    if (!out) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    wasmos_sysret2_t r = wasmos_sys_io_in16(port);
    if (r.r0 < 0) {
        return (int)r.r0;
    }
    *out = (uint16_t)r.r1;
    return 0;
}

static int ns_io_out8(uint16_t port, uint8_t val) {
    return (int)wasmos_sys_io_out8(port, val);
}

static int ns_io_out16(uint16_t port, uint16_t val) {
    return (int)wasmos_sys_io_out16(port, val);
}

static uint32_t ns_ipc_create_endpoint(void) {
    int64_t r = wasmos_sys_ipc_create_endpoint();
    return r < 0 ? NATIVE_START_ENDPOINT_NONE : (uint32_t)r;
}

static int ns_ipc_send(uint32_t sender_context_id, uint32_t endpoint,
                       const nd_ipc_message_t* message) {
    if (!message) {
        return WASMOS_INVAL;
    }
    return (int)wasmos_sys_ipc_send(sender_context_id, endpoint, message);
}

static int ns_ipc_recv(uint32_t receiver_context_id, uint32_t endpoint,
                       nd_ipc_message_t* out_message) {
    if (!out_message) {
        return WASMOS_INVAL;
    }
    return (int)wasmos_sys_ipc_recv(receiver_context_id, endpoint, out_message);
}

static void ns_sched_yield(void) {
    (void)wasmos_sys_yield();
}

static uint32_t ns_sched_ticks(void) {
    return (uint32_t)wasmos_sys_sched_ticks();
}

/* The calling process's pid, read by wasmos_native_start_main before the
 * entry runs. */
static uint32_t g_native_pid;

static uint32_t ns_sched_current_pid(void) {
    return g_native_pid;
}

static uint32_t ns_thread_current_tid(void) {
    return (uint32_t)wasmos_sys_gettid();
}

static int ns_mutex_try_lock(uint64_t mutex_addr) {
    return (int)wasmos_sys_mutex_try_lock(mutex_addr);
}

static int ns_mutex_unlock(uint64_t mutex_addr) {
    return (int)wasmos_sys_mutex_unlock(mutex_addr);
}

static void ns_proc_exit(int code) {
    wasmos_sys_exit(code);
}

static void ns_proc_notify_ready(void) {
    (void)wasmos_sys_notify_ready();
}

static uint32_t ns_early_log_size(void) {
    int64_t r = wasmos_sys_early_log_size();
    return r < 0 ? 0u : (uint32_t)r;
}

static void ns_early_log_copy(uint8_t* dst, uint32_t offset, uint32_t len) {
    (void)wasmos_sys_early_log_copy(dst, offset, len);
}

static int ns_ipc_endpoint_owner(uint32_t endpoint, uint32_t* out_owner_context_id) {
    if (!out_owner_context_id) {
        return WASMOS_INVAL;
    }
    wasmos_sysret2_t r = wasmos_sys_ipc_endpoint_owner(endpoint);
    if (r.r0 < 0) {
        return (int)r.r0;
    }
    *out_owner_context_id = (uint32_t)r.r1;
    return 0;
}

static int ns_console_register_fb(uint32_t context_id, uint32_t endpoint) {
    return (int)wasmos_sys_console_register_fb(context_id, endpoint);
}

static int ns_spawn_info(wasmos_spawn_info_t* out, char* args_buf, uint32_t args_cap) {
    if (!out) {
        return WASMOS_INVAL;
    }
    return (int)wasmos_sys_spawn_info(out, args_buf, args_buf ? args_cap : 0u);
}

static void* ns_xfer_buffer_acquire(uint32_t kind, uint32_t size, uint32_t* out_buffer_id) {
    wasmos_sysret2_t r = wasmos_sys_xfer_buffer_acquire(kind, size);
    if (out_buffer_id) {
        *out_buffer_id = r.r0 < 0 ? 0u : (uint32_t)r.r1;
    }
    return r.r0 < 0 ? (void*)0 : (void*)(uintptr_t)r.r0;
}

static void* ns_xfer_buffer_map_borrowed(uint32_t kind, uint32_t buffer_id, uint32_t borrow_id) {
    int64_t r = wasmos_sys_xfer_buffer_map_borrowed(kind, buffer_id, borrow_id);
    return r < 0 ? (void*)0 : (void*)(uintptr_t)r;
}

static int ns_xfer_buffer_unmap_borrowed(uint32_t borrow_id) {
    return (int)wasmos_sys_xfer_buffer_unmap_borrowed(borrow_id);
}

static int ns_xfer_buffer_borrow(uint32_t grantee_endpoint, uint32_t buffer_id, uint32_t flags) {
    return (int)wasmos_sys_xfer_buffer_borrow(grantee_endpoint, buffer_id, flags);
}

static int ns_xfer_buffer_unborrow(uint32_t borrow_id) {
    return (int)wasmos_sys_xfer_buffer_unborrow(borrow_id);
}

static int ns_xfer_buffer_release(uint32_t buffer_id) {
    return (int)wasmos_sys_xfer_buffer_release(buffer_id);
}

/* The table's ipc_wait reports every wake as 0, a timeout and a spurious wake
 * included; the system call tells them apart (1 = IPC_EMPTY, WASMOS_TIMEOUT). */
static int ns_ipc_wait(uint32_t receiver_context_id, uint32_t endpoint, uint32_t timeout_ms) {
    int64_t r = wasmos_sys_ipc_wait(receiver_context_id, endpoint, timeout_ms);
    if (r == 1 || r == WASMOS_TIMEOUT) {
        return 0;
    }
    return (int)r;
}

static int ns_ipc_select_listen(uint32_t owner_context_id, const uint32_t* endpoints,
                                uint32_t count, uint32_t* out_select_id) {
    if (!endpoints || !out_select_id || count == 0u) {
        return WASMOS_INVAL;
    }
    wasmos_sysret2_t r = wasmos_sys_ipc_select_listen(owner_context_id, endpoints, count);
    if (r.r0 < 0) {
        return (int)r.r0;
    }
    *out_select_id = (uint32_t)r.r1;
    return 0;
}

static int ns_ipc_select_wait(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_ready_ep,
                              uint32_t timeout_ms) {
    if (!out_ready_ep) {
        return WASMOS_INVAL;
    }
    wasmos_sysret2_t r = wasmos_sys_ipc_select_wait(select_id, owner_context_id, timeout_ms);
    if (r.r0 == 0) {
        *out_ready_ep = (uint32_t)r.r1;
    }
    return (int)r.r0;
}

static void ns_ipc_select_destroy(uint32_t select_id, uint32_t owner_context_id) {
    (void)wasmos_sys_ipc_select_destroy(select_id, owner_context_id);
}

static void* ns_vm_map(uint32_t size) {
    int64_t r = wasmos_sys_vm_map(size);
    return r < 0 ? (void*)0 : (void*)(uintptr_t)r;
}

static void ns_vm_unmap(void* addr, uint32_t size) {
    (void)wasmos_sys_vm_unmap(addr, size);
}

static int ns_ipc_peer_await(uint32_t caller_context_id, uint32_t waiter, uint32_t awaited) {
    return (int)wasmos_sys_ipc_peer_await(caller_context_id, waiter, awaited);
}

static int ns_io_region_read(uint32_t region, uint32_t offset, uint32_t width, uint32_t* out) {
    if (!out) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    wasmos_sysret2_t r = wasmos_sys_io_region_read(region, offset, width);
    if (r.r0 < 0) {
        return (int)r.r0;
    }
    *out = (uint32_t)r.r1;
    return 0;
}

static int ns_io_region_write(uint32_t region, uint32_t offset, uint32_t width, uint32_t value) {
    return (int)wasmos_sys_io_region_write(region, offset, width, value);
}

static int ns_dma_region_alloc(uint32_t pages, void** out_ptr, uint64_t* out_phys) {
    if (!out_ptr || !out_phys) {
        return WASMOS_ERR_DMA_INVALID;
    }
    wasmos_sysret2_t r = wasmos_sys_dma_region_alloc(pages);
    if (r.r0 < 0) {
        return (int)r.r0;
    }
    *out_ptr = (void*)(uintptr_t)r.r0;
    *out_phys = (uint64_t)r.r1;
    return 0;
}

static int ns_framebuffer_set_geometry(uint32_t width, uint32_t height, uint32_t stride) {
    return (int)wasmos_sys_framebuffer_set_geometry(width, height, stride);
}

static uint32_t ns_xfer_buffer_borrowed_size(uint32_t borrow_id) {
    int64_t r = wasmos_sys_xfer_buffer_borrowed_size(borrow_id);
    return r < 0 ? 0u : (uint32_t)r;
}

static int ns_ipc_endpoint_has_cap(uint32_t endpoint, uint32_t cap) {
    return (int)wasmos_sys_ipc_endpoint_has_cap(endpoint, cap);
}

static int ns_xfer_buffer_lent_borrow(uint32_t buffer_id, uint32_t lender_endpoint,
                                      uint32_t flags) {
    return (int)wasmos_sys_xfer_buffer_lent_borrow(buffer_id, lender_endpoint, flags);
}

static int ns_xfer_buffer_borrow_size(uint32_t borrow_id) {
    return (int)wasmos_sys_xfer_buffer_borrow_size(borrow_id);
}

static int ns_xfer_buffer_lent_borrow_context(uint32_t buffer_id, uint32_t lender_context,
                                              uint32_t flags) {
    return (int)wasmos_sys_xfer_buffer_lent_borrow_context(buffer_id, lender_context, flags);
}

static int ns_ipc_notify(uint32_t sender_context_id, uint32_t endpoint) {
    (void)sender_context_id;
    return (int)wasmos_sys_ipc_notify(endpoint);
}

static int ns_ipc_notification_create(uint32_t* out_endpoint) {
    if (!out_endpoint) {
        return WASMOS_INVAL;
    }
    int64_t r = wasmos_sys_ipc_notification_create();
    if (r < 0) {
        return (int)r;
    }
    *out_endpoint = (uint32_t)r;
    return 0;
}

static int ns_ipc_notify_grant(uint32_t owner_context_id, uint32_t endpoint,
                               uint32_t grantee_endpoint) {
    return (int)wasmos_sys_ipc_notify_grant(owner_context_id, endpoint, grantee_endpoint);
}

static int ns_ipc_notify_revoke(uint32_t owner_context_id, uint32_t endpoint,
                                uint32_t grantee_context) {
    return (int)wasmos_sys_ipc_notify_revoke(owner_context_id, endpoint, grantee_context);
}

static int ns_ipc_notification_take(uint32_t owner_context_id, uint32_t endpoint) {
    return (int)wasmos_sys_ipc_notification_take(owner_context_id, endpoint);
}

/* The table handed to the entry. It lives in the image's writable data, so
 * nothing about it is shared with another process or with the kernel. */
static wasmos_driver_api_t g_native_api = {
    .console_write = ns_console_write,
    .console_read = ns_console_read,
    .framebuffer_info = ns_framebuffer_info,
    .framebuffer_pixel = ns_framebuffer_pixel,
    .io_in8 = ns_io_in8,
    .io_in16 = ns_io_in16,
    .io_out8 = ns_io_out8,
    .io_out16 = ns_io_out16,
    .ipc_create_endpoint = ns_ipc_create_endpoint,
    .ipc_send = ns_ipc_send,
    .ipc_recv = ns_ipc_recv,
    .sched_yield = ns_sched_yield,
    .sched_ticks = ns_sched_ticks,
    .sched_current_pid = ns_sched_current_pid,
    .thread_current_tid = ns_thread_current_tid,
    .mutex_try_lock = ns_mutex_try_lock,
    .mutex_unlock = ns_mutex_unlock,
    .proc_exit = ns_proc_exit,
    .proc_notify_ready = ns_proc_notify_ready,
    .early_log_size = ns_early_log_size,
    .early_log_copy = ns_early_log_copy,
    .ipc_endpoint_owner = ns_ipc_endpoint_owner,
    .console_register_fb = ns_console_register_fb,
    .abi_magic = WASMOS_NATIVE_ABI_MAGIC,
    .abi_version = WASMOS_NATIVE_ABI_VERSION,
    .spawn_info = ns_spawn_info,
    .xfer_buffer_acquire = ns_xfer_buffer_acquire,
    .xfer_buffer_map_borrowed = ns_xfer_buffer_map_borrowed,
    .xfer_buffer_unmap_borrowed = ns_xfer_buffer_unmap_borrowed,
    .xfer_buffer_borrow = ns_xfer_buffer_borrow,
    .xfer_buffer_unborrow = ns_xfer_buffer_unborrow,
    .xfer_buffer_release = ns_xfer_buffer_release,
    .ipc_wait = ns_ipc_wait,
    .ipc_select_listen = ns_ipc_select_listen,
    .ipc_select_wait = ns_ipc_select_wait,
    .ipc_select_destroy = ns_ipc_select_destroy,
    .vm_map = ns_vm_map,
    .vm_unmap = ns_vm_unmap,
    .ipc_peer_await = ns_ipc_peer_await,
    .io_region_read = ns_io_region_read,
    .io_region_write = ns_io_region_write,
    .dma_region_alloc = ns_dma_region_alloc,
    .framebuffer_set_geometry = ns_framebuffer_set_geometry,
    .xfer_buffer_borrowed_size = ns_xfer_buffer_borrowed_size,
    .ipc_endpoint_has_cap = ns_ipc_endpoint_has_cap,
    .xfer_buffer_lent_borrow = ns_xfer_buffer_lent_borrow,
    .ipc_notify = ns_ipc_notify,
    .ipc_notification_create = ns_ipc_notification_create,
    .ipc_notify_grant = ns_ipc_notify_grant,
    .ipc_notify_revoke = ns_ipc_notify_revoke,
    .ipc_notification_take = ns_ipc_notification_take,
    .xfer_buffer_borrow_size = ns_xfer_buffer_borrow_size,
    .xfer_buffer_lent_borrow_context = ns_xfer_buffer_lent_borrow_context,
};

/* Runs the entry and ends the process with its result, as the ring-0 loader
 * reports it: -2, the entry's refusal of the table's ABI version, ends the
 * process WASMOS_ERR_DRIVER_ABI_MISMATCH with PROC_EXIT_REASON_START_FAILED --
 * it never started -- as the ring-0 loader's failed start does. The kernel
 * accepts that reason only before the process announced readiness
 * (process_exit_reason_self_ok); after it, the end is an ordinary exit. An
 * entry that ends the process itself (proc_exit) never comes back here. */
void wasmos_native_start_main(void) {
    g_native_pid = (uint32_t)wasmos_sys_getpid();
    int rc = wasmos_native_entry(&g_native_api);
    if (rc == -2) {
        (void)wasmos_sys_exit_reason(WASMOS_ERR_DRIVER_ABI_MISMATCH, PROC_EXIT_REASON_START_FAILED);
        rc = WASMOS_ERR_DRIVER_ABI_MISMATCH;
    }
    wasmos_sys_exit(rc);
}

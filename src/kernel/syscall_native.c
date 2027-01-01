/* syscall_native.c - Kernel bodies of the native driver API system calls.
 *
 * One sys_native_<name> per `dispatch: generated` entry of abi/syscalls.yaml,
 * declared by abi/generated/kernel/wasmos_syscall_bodies.h and called by the
 * generated dispatch (wasmos_syscall_dispatch.inc, included by syscall.c). The
 * per-call contract is the entry's `doc` in abi/syscalls.yaml; see also
 * docs/architecture/11-ring3-isolation-and-separation.md, "Native System
 * Calls".
 *
 * Invariants every body keeps:
 *   - Called from the dispatch, a body runs after the dispatch has resolved
 *     `caller`, checked every 32-bit argument and found every `out` range
 *     writable by the caller's context.
 *   - Two bodies are also the ring-0 wasmos_driver_api_t entries' gate, called
 *     directly from native_driver.c with the current process as `caller`:
 *     sys_native_xfer_buffer_acquire (nd_xfer_buffer_acquire; its second
 *     value goes to a kernel slot) and sys_native_console_register_fb
 *     (nd_console_register_fb). Neither takes a user address, and neither may
 *     use mm_user_read or mm_user_write: a ring-0 caller's pointers are not
 *     user addresses. sys_native_framebuffer_allowed is the framebuffer gate
 *     of both paths.
 *   - The caller's context is caller->context_id. No body takes a context id
 *     from an argument register.
 *   - A user address is reached only through mm_user_read and mm_user_write
 *     (memory.h), never dereferenced: the kernel copies into or out of its own
 *     memory, so a caller cannot change a value between its check and its use.
 *   - A body decodes and validates, then calls the core the ring-0
 *     wasmos_driver_api_t entry (native_driver.c) and the WASM host call of the
 *     same name use, apart from the two bodies the ring-0 entries call
 *     themselves. A refusal is that core's packed abi/errors.yaml code; IPC
 *     calls return the IPC layer's IPC_ERR_* value.
 *   - A body that returns a second value stores it only on success; the
 *     dispatch zeroed the slot. */
#include "capability.h"
#include "framebuffer.h"
#include "hostcall_dma.h"
#include "io_region.h"
#include "ipc.h"
#include "memory.h"
#include "native_driver.h"
#include "paging.h"
#include "physmap.h"
#include "physmem.h"
#include "policy.h"
#include "process.h"
#include "process_manager.h"
#include "serial.h"
#include "string.h"
#include "timer.h"
#include "wasmos_spawn_info.h"
#include "wasmos_status.h"
#include "../../abi/generated/kernel/wasmos_syscall_bodies.h"
#include "xfer_buffer.h"

/* The fixed sizes abi/syscalls.yaml gives as `bytes:`. */
_Static_assert(sizeof(ipc_message_t) == 32, "abi/syscalls.yaml: ipc_send/ipc_recv message size");
_Static_assert(sizeof(framebuffer_info_t) == 32, "abi/syscalls.yaml: framebuffer_info size");
_Static_assert(sizeof(wasmos_spawn_info_t) == 36, "abi/syscalls.yaml: spawn_info size");

#define PAGE_SIZE 0x1000ULL

/* Bytes the kernel copies per step between a user range and a kernel source or
 * sink that is not addressable as one run. */
#define SYS_NATIVE_BOUNCE_BYTES 256u

/* Contract on the declaration in native_driver.h. */
int sys_native_framebuffer_allowed(const process_t* caller) {
    return policy_authorize(caller->context_id, POLICY_ACTION_MMIO_MAP, 0);
}

int64_t sys_native_console_write(process_t* caller, uint64_t buf, uint32_t len) {
    char chunk[NATIVE_CONSOLE_CHUNK_MAX];
    if ((int32_t)len < 0) {
        return WASMOS_INVAL;
    }
    const uint32_t tty = process_current_ctty();
    uint32_t done = 0;
    while (done < len) {
        uint32_t n = len - done;
        if (n > sizeof(chunk)) {
            n = (uint32_t)sizeof(chunk);
        }
        int32_t rc = mm_user_read(caller->context_id, chunk, buf + done, n);
        if (rc != 0) {
            return rc;
        }
        native_console_write_chunk(tty, chunk, n);
        done += n;
    }
    return 0;
}

int32_t sys_native_console_read_check(process_t* caller, uint64_t buf, uint32_t len) {
    (void)caller;
    (void)buf;
    return (int32_t)len <= 0 ? WASMOS_INVAL : 0;
}

int64_t sys_native_console_read(process_t* caller, uint64_t buf, uint32_t len) {
    uint32_t n = 0;
    while (n < len) {
        uint8_t c = 0;
        if (serial_read_char(&c) <= 0) {
            break;
        }
        /* The dispatch found the range writable; a page that went away since
         * costs this one byte and ends the read. The bytes already stored are
         * consumed from the console, so their count is the answer. */
        int32_t rc = mm_user_write(caller->context_id, buf + n, &c, 1u);
        if (rc != 0) {
            return n != 0u ? (int64_t)n : rc;
        }
        ++n;
    }
    return (int64_t)n;
}

int64_t sys_native_framebuffer_info(process_t* caller, uint64_t out) {
    framebuffer_info_t info;
    if (sys_native_framebuffer_allowed(caller) != 0) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    memset(&info, 0, sizeof(info));
    wasmos_error_code_t rc = framebuffer_get_info(&info);
    if (rc != WASMOS_OK) {
        return rc;
    }
    return mm_user_write(caller->context_id, out, &info, sizeof(info));
}

int64_t sys_native_framebuffer_pixel(process_t* caller, uint32_t x, uint32_t y, uint32_t color) {
    if (sys_native_framebuffer_allowed(caller) != 0) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    return framebuffer_put_pixel(x, y, color);
}

int64_t sys_native_io_in8(process_t* caller, uint32_t port, uint64_t* out_value) {
    uint32_t value = 0;
    int32_t rc = native_io_port_read(caller->context_id, port, 1u, &value);
    if (rc == 0) {
        *out_value = value;
    }
    return rc;
}

int64_t sys_native_io_in16(process_t* caller, uint32_t port, uint64_t* out_value) {
    uint32_t value = 0;
    int32_t rc = native_io_port_read(caller->context_id, port, 2u, &value);
    if (rc == 0) {
        *out_value = value;
    }
    return rc;
}

int64_t sys_native_io_out8(process_t* caller, uint32_t port, uint32_t value) {
    return native_io_port_write(caller->context_id, port, 1u, value);
}

int64_t sys_native_io_out16(process_t* caller, uint32_t port, uint32_t value) {
    return native_io_port_write(caller->context_id, port, 2u, value);
}

int64_t sys_native_ipc_create_endpoint(process_t* caller) {
    uint32_t endpoint = IPC_ENDPOINT_NONE;
    int rc = ipc_endpoint_create(caller->context_id, &endpoint);
    if (rc != IPC_OK) {
        return rc < 0 ? rc : IPC_ERR_FULL;
    }
    return (int64_t)endpoint;
}

int64_t sys_native_ipc_send(process_t* caller, uint32_t endpoint, uint64_t message) {
    ipc_message_t msg;
    int32_t rc = mm_user_read(caller->context_id, &msg, message, sizeof(msg));
    if (rc != 0) {
        return rc;
    }
    return ipc_send_from(caller->context_id, endpoint, &msg);
}

int64_t sys_native_ipc_recv(process_t* caller, uint32_t endpoint, uint64_t out_message) {
    ipc_message_t msg;
    int rc = ipc_recv_for(caller->context_id, endpoint, &msg);
    if (rc != IPC_OK) {
        return rc;
    }
    /* The dispatch found out_message writable before the message was
     * dequeued. A page unmapped since loses this message: the caller withdrew
     * its own receive buffer during its own receive. */
    return mm_user_write(caller->context_id, out_message, &msg, sizeof(msg));
}

int64_t sys_native_sched_ticks(void) {
    return (int64_t)(uint32_t)timer_ticks();
}

/* timer_now_ns() stays below 2^63 for 292 years after boot, so the value is
 * never read as a negative status. */
int64_t sys_native_clock_monotonic_ns(void) {
    return (int64_t)timer_now_ns();
}

int64_t sys_native_early_log_size(void) {
    return (int64_t)serial_early_log_size();
}

int32_t sys_native_early_log_copy_check(process_t* caller, uint64_t dst, uint32_t offset,
                                        uint32_t len) {
    (void)caller;
    (void)dst;
    const uint32_t total = serial_early_log_size();
    return (offset > total || len > total - offset) ? WASMOS_INVAL : 0;
}

/* serial_early_log_size never shrinks (it saturates at the ring's capacity), so
 * the range sys_native_early_log_copy_check accepted is still inside the log. */
int64_t sys_native_early_log_copy(process_t* caller, uint64_t dst, uint32_t offset, uint32_t len) {
    uint8_t bounce[SYS_NATIVE_BOUNCE_BYTES];
    uint32_t done = 0;
    while (done < len) {
        uint32_t n = len - done;
        if (n > sizeof(bounce)) {
            n = (uint32_t)sizeof(bounce);
        }
        serial_early_log_copy(bounce, offset + done, n);
        int32_t rc = mm_user_write(caller->context_id, dst + done, bounce, n);
        if (rc != 0) {
            return rc;
        }
        done += n;
    }
    return 0;
}

int64_t sys_native_ipc_endpoint_owner(process_t* caller, uint32_t endpoint,
                                      uint64_t* out_owner_context_id) {
    uint32_t owner = 0;
    (void)caller;
    int rc = ipc_endpoint_owner(endpoint, &owner);
    if (rc == IPC_OK) {
        *out_owner_context_id = owner;
    }
    return rc;
}

int64_t sys_native_console_register_fb(process_t* caller, uint32_t endpoint) {
    uint32_t owner = 0;
    if (endpoint == IPC_ENDPOINT_NONE) {
        return WASMOS_INVAL;
    }
    /* Three conditions, all the caller's own: the capability the framebuffer
     * needs, the endpoint it nominates, and the framebuffer object itself
     * (#762). */
    if (sys_native_framebuffer_allowed(caller) != 0 ||
        ipc_endpoint_owner(endpoint, &owner) != IPC_OK || owner != caller->context_id ||
        !native_xfer_buffer_owns_mapped_kind(caller->context_id, BUFFER_KIND_FRAMEBUFFER)) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    process_manager_set_framebuffer_endpoint(endpoint);
    return 0;
}

int64_t sys_native_spawn_info(process_t* caller, uint64_t out, uint64_t args, uint32_t args_cap) {
    uint8_t bounce[SYS_NATIVE_BOUNCE_BYTES];
    native_spawn_info_view_t view;
    int32_t rc =
        native_spawn_info_view(caller->context_id, caller->spawn_info_buffer_id, args_cap, &view);
    if (rc != 0) {
        return rc;
    }
    rc = mm_user_write(caller->context_id, out, &view.header, sizeof(view.header));
    if (rc != 0) {
        return rc;
    }
    /* The whole arguments, then zeros to args_cap. Bounced: the list lives in
     * the caller's own buffer, which `args` may overlap. */
    uint32_t done = 0;
    while (done < args_cap) {
        uint32_t n = args_cap - done;
        if (n > sizeof(bounce)) {
            n = (uint32_t)sizeof(bounce);
        }
        for (uint32_t i = 0; i < n; ++i) {
            bounce[i] = done + i < view.args_whole_len ? view.args[done + i] : 0u;
        }
        rc = mm_user_write(caller->context_id, args + done, bounce, n);
        if (rc != 0) {
            return rc;
        }
        done += n;
    }
    return 0;
}

int64_t sys_native_xfer_buffer_acquire(process_t* caller, uint32_t kind, uint32_t size,
                                       uint64_t* out_buffer_id) {
    uint64_t virt = 0;
    uint32_t buffer_id = 0;
    /* The framebuffer object is the display's device memory, mapped writable. */
    if (kind == BUFFER_KIND_FRAMEBUFFER && sys_native_framebuffer_allowed(caller) != 0) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    int32_t rc = native_xfer_buffer_acquire(caller->context_id, kind, size, &virt, &buffer_id);
    if (rc != 0) {
        return rc;
    }
    *out_buffer_id = buffer_id;
    return (int64_t)virt;
}

int64_t sys_native_xfer_buffer_map_borrowed(process_t* caller, uint32_t kind, uint32_t buffer_id,
                                            uint32_t borrow_id) {
    uint64_t virt = 0;
    int32_t rc =
        native_xfer_buffer_map_borrowed(caller->context_id, kind, buffer_id, borrow_id, &virt);
    return rc != 0 ? rc : (int64_t)virt;
}

int64_t sys_native_xfer_buffer_unmap_borrowed(process_t* caller, uint32_t borrow_id) {
    return native_xfer_buffer_unmap_borrowed(caller->context_id, borrow_id);
}

int64_t sys_native_xfer_buffer_borrow(process_t* caller, uint32_t grantee_endpoint,
                                      uint32_t buffer_id, uint32_t flags) {
    uint32_t borrow_id = 0;
    int32_t rc = native_xfer_buffer_borrow(
        caller->context_id, grantee_endpoint, buffer_id, flags, &borrow_id);
    return rc != 0 ? rc : (int64_t)borrow_id;
}

int64_t sys_native_xfer_buffer_unborrow(process_t* caller, uint32_t borrow_id) {
    return native_xfer_buffer_unborrow(caller->context_id, borrow_id);
}

int64_t sys_native_xfer_buffer_release(process_t* caller, uint32_t buffer_id) {
    return native_xfer_buffer_release(caller->context_id, buffer_id);
}

int64_t sys_native_ipc_wait(process_t* caller, uint32_t endpoint, uint32_t timeout_ms) {
    return ipc_endpoint_wait_for(caller->context_id, endpoint, timeout_ms);
}

int64_t sys_native_ipc_select_listen(process_t* caller, uint64_t endpoints, uint32_t count,
                                     uint64_t* out_select_id) {
    uint32_t ids[IPC_SELECT_EPS_MAX];
    uint32_t select_id = 0;
    if (count == 0u || count > IPC_SELECT_EPS_MAX) {
        return IPC_ERR_INVALID;
    }
    int32_t rc = mm_user_read(caller->context_id, ids, endpoints, (uint64_t)count * sizeof(ids[0]));
    if (rc != 0) {
        return rc;
    }
    int ipc_rc = ipc_select_listen(caller->context_id, ids, count, &select_id);
    if (ipc_rc == IPC_OK) {
        *out_select_id = select_id;
    }
    return ipc_rc;
}

int64_t sys_native_ipc_select_wait(process_t* caller, uint32_t select_id, uint32_t timeout_ms,
                                   uint64_t* out_ready_endpoint) {
    uint32_t ready = 0;
    int rc = ipc_select_wait(select_id, caller->context_id, &ready, timeout_ms);
    if (rc == IPC_OK) {
        *out_ready_endpoint = ready;
    }
    return rc;
}

int64_t sys_native_ipc_select_destroy(process_t* caller, uint32_t select_id) {
    ipc_select_destroy(select_id, caller->context_id);
    return 0;
}

/* Reserves address space only: mm_user_region_reserve allocates no frame, and
 * each page of the region gets a zeroed one at first touch, so the cost of the
 * call does not grow with `size`.
 * TODO(#784): a process has no limit on the pages it commits this way or on
 * the regions it creates; one process can exhaust the frame allocator. */
int64_t sys_native_vm_map(process_t* caller, uint32_t size) {
    uint64_t base = 0;
    if (size == 0u) {
        return WASMOS_INVAL;
    }
    const uint64_t pages = ((uint64_t)size + (PAGE_SIZE - 1u)) / PAGE_SIZE;
    int32_t rc =
        mm_user_region_reserve(caller->context_id,
                               MM_USER_NATIVE_HEAP_BASE,
                               MM_USER_NATIVE_HEAP_SIZE,
                               pages,
                               MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER,
                               MEM_REGION_HEAP,
                               &base);
    if (rc != 0) {
        return rc;
    }
    return (int64_t)base;
}

int64_t sys_native_vm_unmap(process_t* caller, uint64_t addr, uint32_t size) {
    if (addr < MM_USER_NATIVE_HEAP_BASE ||
        addr >= MM_USER_NATIVE_HEAP_BASE + MM_USER_NATIVE_HEAP_SIZE || size == 0u) {
        return WASMOS_INVAL;
    }
    return mm_user_region_remove(caller->context_id, addr, size);
}

int64_t sys_native_ipc_peer_await(process_t* caller, uint32_t waiter, uint32_t awaited) {
    return ipc_peer_await(caller->context_id, waiter, awaited);
}

int64_t sys_native_io_region_read(process_t* caller, uint32_t region, uint32_t offset,
                                  uint32_t width, uint64_t* out_value) {
    uint32_t value = 0;
    int rc = io_region_read(caller->context_id, region, offset, width, &value);
    if (rc == 0) {
        *out_value = value;
    }
    return rc;
}

int64_t sys_native_io_region_write(process_t* caller, uint32_t region, uint32_t offset,
                                   uint32_t width, uint32_t value) {
    return io_region_write(caller->context_id, region, offset, width, value);
}

int64_t sys_native_dma_region_alloc(process_t* caller, uint32_t pages, uint64_t* out_phys) {
    uint64_t phys = 0;
    uint64_t base = 0;
    int32_t rc = dma_region_reserve(caller->context_id, pages, &phys);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    /* The region owns the frames, so they are freed with the process's address
     * space; the DMA budget is per context and goes with the context.
     * The reap path quiesces the PCI function the context drives before the
     * regions are released (pci_quiesce_context, process.c).
     * TODO(#785): a function no spawn profile named is never quiesced, so a
     * driver spawned without a descriptor leaves a device that can still
     * write these frames after they are freed.
     * The mapping is Normal write-back, the physmap alias's own attributes:
     * the flags carry no MEM_REGION_FLAG_DEVICE, and MEM_REGION_DEVICE only
     * names the window's purpose. Write-back is correct because DMA is
     * cache-coherent on every supported platform (hostcall_dma.h).
     * TODO(#175): a write-combining policy for scanout regions is not
     * offered. */
    rc = mm_user_region_place(caller->context_id,
                              MM_USER_NATIVE_DMA_BASE,
                              MM_USER_NATIVE_DMA_SIZE,
                              pages,
                              phys,
                              1,
                              MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER,
                              MEM_REGION_DEVICE,
                              &base);
    if (rc != 0) {
        dma_region_unreserve(caller->context_id, phys, pages);
        return rc;
    }
    *out_phys = phys;
    return (int64_t)base;
}

int64_t sys_native_framebuffer_set_geometry(process_t* caller, uint32_t width, uint32_t height,
                                            uint32_t stride) {
    if (sys_native_framebuffer_allowed(caller) != 0) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    return native_framebuffer_set_geometry(caller->context_id, width, height, stride);
}

int64_t sys_native_xfer_buffer_borrowed_size(process_t* caller, uint32_t borrow_id) {
    return (int64_t)native_xfer_buffer_borrowed_size(caller->context_id, borrow_id);
}

int64_t sys_native_ipc_endpoint_has_cap(uint32_t endpoint, uint32_t cap) {
    return native_ipc_endpoint_has_cap(endpoint, cap);
}

int64_t sys_native_xfer_buffer_lent_borrow(process_t* caller, uint32_t buffer_id,
                                           uint32_t lender_endpoint, uint32_t flags) {
    uint32_t borrow_id = 0;
    int32_t rc = native_xfer_buffer_lent_borrow(
        caller->context_id, buffer_id, lender_endpoint, flags, &borrow_id);
    return rc != 0 ? rc : (int64_t)borrow_id;
}

int64_t sys_native_ipc_notification_create(process_t* caller) {
    uint32_t endpoint = IPC_ENDPOINT_NONE;
    int rc = ipc_notification_create(caller->context_id, &endpoint);
    if (rc != IPC_OK) {
        return rc;
    }
    return (int64_t)endpoint;
}

int64_t sys_native_ipc_notify_grant(process_t* caller, uint32_t endpoint,
                                    uint32_t grantee_endpoint) {
    return ipc_notify_grant(caller->context_id, endpoint, grantee_endpoint);
}

int64_t sys_native_ipc_notify_revoke(process_t* caller, uint32_t endpoint,
                                     uint32_t grantee_context) {
    return ipc_notify_revoke(caller->context_id, endpoint, grantee_context);
}

/* The cleared count, saturated at INT32_MAX as the ipc_notification_take host
 * call answers it, so a count never reads as a code. */
int64_t sys_native_ipc_notification_take(process_t* caller, uint32_t endpoint) {
    uint32_t count = 0;
    int rc = ipc_notification_take(caller->context_id, endpoint, &count);
    if (rc != IPC_OK) {
        return rc;
    }
    return count > (uint32_t)INT32_MAX ? (int64_t)INT32_MAX : (int64_t)count;
}

int64_t sys_native_xfer_buffer_borrow_size(process_t* caller, uint32_t borrow_id) {
    return native_xfer_buffer_borrow_size(caller->context_id, borrow_id);
}

int64_t sys_native_xfer_buffer_lent_borrow_context(process_t* caller, uint32_t buffer_id,
                                                   uint32_t lender_context, uint32_t flags) {
    uint32_t borrow_id = 0;
    int32_t rc = native_xfer_buffer_lent_borrow_context(
        caller->context_id, buffer_id, lender_context, flags, &borrow_id);
    return rc != 0 ? rc : (int64_t)borrow_id;
}

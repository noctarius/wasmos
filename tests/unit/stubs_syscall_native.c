/* stubs_syscall_native.c - see stubs_syscall_native.h. */
#include "stubs_syscall_native.h"

#include <string.h>

#include "hostcall_dma.h"
#include "io_region.h"
#include "memory.h"
#include "physmap.h"
#include "physmem.h"
#include "policy.h"
#include "serial.h"
#include "wasmos_status.h"

sn_stub_state_t g_sn;

/* Frames pfa_alloc_pages hands out: dirtied on every allocation, so a body
 * that maps them without zeroing is caught. */
static uint8_t g_sn_frames[SN_STUB_PAGES_MAX * 0x1000u];

void sn_reset(void) {
    memset(&g_sn, 0, sizeof(g_sn));
}

void sn_user_range_add(uint32_t context_id, const void* base, uint64_t size, int writable) {
    if (g_sn.range_count < SN_USER_RANGES_MAX) {
        g_sn.ranges[g_sn.range_count].context_id = context_id;
        g_sn.ranges[g_sn.range_count].base = (uint64_t)(uintptr_t)base;
        g_sn.ranges[g_sn.range_count].size = size;
        g_sn.ranges[g_sn.range_count].writable = writable;
        g_sn.range_count++;
    }
}

static void sn_core(uint32_t context_id) {
    g_sn.core_context = context_id;
    g_sn.core_calls++;
}

/* ------------------------------------------------------------ user memory */

int mm_user_range_permitted(uint32_t context_id, uint64_t user_addr, uint64_t size,
                            uint32_t needed_flags) {
    if (context_id == 0 || user_addr == 0 || size == 0 || user_addr + size < user_addr) {
        return -1;
    }
    for (uint32_t i = 0; i < g_sn.range_count; ++i) {
        if (g_sn.ranges[i].context_id == context_id && user_addr >= g_sn.ranges[i].base &&
            user_addr + size <= g_sn.ranges[i].base + g_sn.ranges[i].size &&
            (!(needed_flags & MEM_REGION_FLAG_WRITE) || g_sn.ranges[i].writable)) {
            return 0;
        }
    }
    return -1;
}

int32_t mm_user_read(uint32_t context_id, void* dst, uint64_t user_src, uint64_t size) {
    g_sn.user_reads++;
    if (size == 0) {
        return 0;
    }
    if (mm_user_range_permitted(context_id, user_src, size, MEM_REGION_FLAG_READ) != 0) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (g_sn.user_copy_rc != 0) {
        return g_sn.user_copy_rc;
    }
    memcpy(dst, (const void*)(uintptr_t)user_src, (size_t)size);
    return 0;
}

int32_t mm_user_write(uint32_t context_id, uint64_t user_dst, const void* src, uint64_t size) {
    g_sn.user_writes++;
    if (size == 0) {
        return 0;
    }
    if (mm_user_range_permitted(context_id, user_dst, size, MEM_REGION_FLAG_WRITE) != 0) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (g_sn.user_copy_rc != 0 && g_sn.user_writes > g_sn.user_write_ok_first) {
        return g_sn.user_copy_rc;
    }
    memcpy((void*)(uintptr_t)user_dst, src, (size_t)size);
    return 0;
}

int32_t mm_user_region_place(uint32_t context_id, uint64_t window_base, uint64_t window_size,
                             uint64_t pages, uint64_t phys_base, int owned, uint32_t flags,
                             mem_region_type_t type, uint64_t* out_base) {
    (void)window_size;
    (void)flags;
    (void)type;
    sn_core(context_id);
    g_sn.region_places++;
    g_sn.region_window = window_base;
    g_sn.region_pages = pages;
    g_sn.region_owned = owned;
    const uint8_t* frames = (const uint8_t*)phys_to_virt(phys_base);
    g_sn.placed_frames_were_zero = 1;
    for (uint64_t i = 0; i < pages * 0x1000u; ++i) {
        if (frames[i] != 0u) {
            g_sn.placed_frames_were_zero = 0;
            break;
        }
    }
    if (g_sn.region_rc != 0) {
        return g_sn.region_rc;
    }
    *out_base = g_sn.region_base;
    return 0;
}

int32_t mm_user_region_reserve(uint32_t context_id, uint64_t window_base, uint64_t window_size,
                               uint64_t pages, uint32_t flags, mem_region_type_t type,
                               uint64_t* out_base) {
    (void)window_size;
    (void)type;
    sn_core(context_id);
    g_sn.region_reserves++;
    g_sn.region_window = window_base;
    g_sn.region_pages = pages;
    g_sn.region_flags = flags;
    if (g_sn.region_rc != 0) {
        return g_sn.region_rc;
    }
    *out_base = g_sn.region_base;
    return 0;
}

int32_t mm_user_region_remove(uint32_t context_id, uint64_t base, uint64_t size) {
    (void)size;
    sn_core(context_id);
    g_sn.region_removes++;
    g_sn.region_removed_base = base;
    return g_sn.region_rc;
}

/* ----------------------------------------------------------------- frames */

uint64_t pfa_alloc_pages(uint64_t pages) {
    if (g_sn.pfa_fail || pages == 0 || pages > SN_STUB_PAGES_MAX) {
        return 0;
    }
    g_sn.pfa_allocs++;
    memset(g_sn_frames, 0xA5, sizeof(g_sn_frames));
    /* phys_to_virt adds KERNEL_PHYSMAP_BASE; the difference wraps back to the
     * host array. */
    return (uint64_t)(uintptr_t)g_sn_frames - KERNEL_PHYSMAP_BASE;
}

void pfa_free_pages(uint64_t base, uint64_t pages) {
    (void)base;
    (void)pages;
    g_sn.pfa_frees++;
}

int32_t dma_region_reserve(uint32_t context_id, uint32_t pages, uint64_t* out_phys) {
    sn_core(context_id);
    g_sn.core_args[0] = pages;
    if (g_sn.core_rc != 0) {
        return g_sn.core_rc;
    }
    /* dma_region_reserve's contract: the frames are zero-filled. */
    *out_phys = pfa_alloc_pages(pages);
    if (*out_phys) {
        memset(g_sn_frames, 0, sizeof(g_sn_frames));
    }
    return *out_phys ? 0 : WASMOS_ERR_DMA_UNAVAILABLE;
}

void dma_region_unreserve(uint32_t context_id, uint64_t phys, uint32_t pages) {
    (void)context_id;
    (void)phys;
    (void)pages;
    g_sn.dma_unreserves++;
}

/* ----------------------------------------------------------------- policy */

int policy_authorize(uint32_t context_id, policy_action_t action, uint32_t arg0) {
    (void)arg0;
    g_sn.policy_calls++;
    g_sn.policy_context = context_id;
    return (g_sn.policy_allowed & (1u << (uint32_t)action)) ? 0 : -1;
}

/* ---------------------------------------------------------------- console */

uint32_t process_current_ctty(void) {
    return g_sn.ctty;
}

void native_console_write_chunk(uint32_t tty, const char* bytes, uint32_t len) {
    (void)tty;
    if (len > NATIVE_CONSOLE_CHUNK_MAX) {
        len = NATIVE_CONSOLE_CHUNK_MAX;
    }
    if (g_sn.console_len + len <= sizeof(g_sn.console)) {
        memcpy(g_sn.console + g_sn.console_len, bytes, len);
        g_sn.console_len += len;
    }
}

int serial_read_char(uint8_t* out_char) {
    if (!g_sn.serial_input || g_sn.serial_input[g_sn.serial_taken] == '\0') {
        return 0;
    }
    *out_char = (uint8_t)g_sn.serial_input[g_sn.serial_taken++];
    return 1;
}

uint32_t serial_early_log_size(void) {
    return g_sn.early_log_len;
}

void serial_early_log_copy(uint8_t* dst, uint32_t offset, uint32_t len) {
    memcpy(dst, g_sn.early_log + offset, len);
}

/* ------------------------------------------------------------ framebuffer */

wasmos_error_code_t framebuffer_get_info(framebuffer_info_t* out) {
    g_sn.core_calls++;
    if (g_sn.fb_rc != 0) {
        return g_sn.fb_rc;
    }
    *out = g_sn.fb_info;
    return WASMOS_OK;
}

wasmos_error_code_t framebuffer_put_pixel(uint32_t x, uint32_t y, uint32_t color) {
    g_sn.core_calls++;
    g_sn.core_args[0] = x;
    g_sn.core_args[1] = y;
    g_sn.core_args[2] = color;
    return g_sn.fb_rc;
}

void process_manager_set_framebuffer_endpoint(uint32_t endpoint) {
    g_sn.fb_endpoint = endpoint;
    g_sn.fb_endpoint_sets++;
}

int32_t native_framebuffer_set_geometry(uint32_t context_id, uint32_t width, uint32_t height,
                                        uint32_t stride) {
    sn_core(context_id);
    g_sn.core_args[0] = width;
    g_sn.core_args[1] = height;
    g_sn.core_args[2] = stride;
    return g_sn.core_rc;
}

/* ------------------------------------------------------------- native I/O */

int32_t native_io_port_read(uint32_t context_id, uint32_t port, uint32_t width, uint32_t* out) {
    sn_core(context_id);
    g_sn.core_args[0] = port;
    g_sn.core_args[1] = width;
    if (g_sn.core_rc == 0) {
        *out = g_sn.core_value;
    }
    return g_sn.core_rc;
}

int32_t native_io_port_write(uint32_t context_id, uint32_t port, uint32_t width, uint32_t value) {
    sn_core(context_id);
    g_sn.core_args[0] = port;
    g_sn.core_args[1] = width;
    g_sn.core_args[2] = value;
    return g_sn.core_rc;
}

int io_region_read(uint32_t context_id, uint32_t region, uint32_t offset, uint32_t width,
                   uint32_t* out) {
    sn_core(context_id);
    g_sn.core_args[0] = region;
    g_sn.core_args[1] = offset;
    g_sn.core_args[2] = width;
    if (g_sn.core_rc == 0) {
        *out = g_sn.core_value;
    }
    return g_sn.core_rc;
}

int io_region_write(uint32_t context_id, uint32_t region, uint32_t offset, uint32_t width,
                    uint32_t value) {
    sn_core(context_id);
    g_sn.core_args[0] = region;
    g_sn.core_args[1] = offset;
    g_sn.core_args[2] = width;
    g_sn.core_args[3] = value;
    return g_sn.core_rc;
}

/* ------------------------------------------------------- transfer buffers */

int32_t native_xfer_buffer_acquire(uint32_t driver_ctx, uint32_t kind, uint32_t size,
                                   uint64_t* out_virt, uint32_t* out_buffer_id) {
    sn_core(driver_ctx);
    g_sn.core_args[0] = kind;
    g_sn.core_args[1] = size;
    if (g_sn.core_rc == 0) {
        *out_virt = g_sn.core_virt;
        *out_buffer_id = g_sn.core_id;
    }
    return g_sn.core_rc;
}

int native_xfer_buffer_owns_mapped_kind(uint32_t driver_ctx, uint32_t kind) {
    (void)driver_ctx;
    (void)kind;
    return g_sn.owns_framebuffer_object;
}

int32_t native_xfer_buffer_map_borrowed(uint32_t driver_ctx, uint32_t kind, uint32_t buffer_id,
                                        uint32_t borrow_id, uint64_t* out_virt) {
    sn_core(driver_ctx);
    g_sn.core_args[0] = kind;
    g_sn.core_args[1] = buffer_id;
    g_sn.core_args[2] = borrow_id;
    if (g_sn.core_rc == 0) {
        *out_virt = g_sn.core_virt;
    }
    return g_sn.core_rc;
}

int32_t native_xfer_buffer_unmap_borrowed(uint32_t driver_ctx, uint32_t borrow_id) {
    sn_core(driver_ctx);
    g_sn.core_args[0] = borrow_id;
    return g_sn.core_rc;
}

uint32_t native_xfer_buffer_borrowed_size(uint32_t driver_ctx, uint32_t borrow_id) {
    sn_core(driver_ctx);
    g_sn.core_args[0] = borrow_id;
    return g_sn.core_value;
}

int32_t native_xfer_buffer_borrow(uint32_t driver_ctx, uint32_t grantee_endpoint,
                                  uint32_t buffer_id, uint32_t flags, uint32_t* out_borrow_id) {
    sn_core(driver_ctx);
    g_sn.core_args[0] = grantee_endpoint;
    g_sn.core_args[1] = buffer_id;
    g_sn.core_args[2] = flags;
    if (g_sn.core_rc == 0) {
        *out_borrow_id = g_sn.core_id;
    }
    return g_sn.core_rc;
}

int32_t native_xfer_buffer_unborrow(uint32_t driver_ctx, uint32_t borrow_id) {
    sn_core(driver_ctx);
    g_sn.core_args[0] = borrow_id;
    return g_sn.core_rc;
}

int32_t native_xfer_buffer_release(uint32_t driver_ctx, uint32_t buffer_id) {
    sn_core(driver_ctx);
    g_sn.core_args[0] = buffer_id;
    return g_sn.core_rc;
}

int32_t native_xfer_buffer_lent_borrow(uint32_t context_id, uint32_t buffer_id,
                                       uint32_t lender_endpoint, uint32_t flags,
                                       uint32_t* out_borrow_id) {
    sn_core(context_id);
    g_sn.core_args[0] = buffer_id;
    g_sn.core_args[1] = lender_endpoint;
    g_sn.core_args[2] = flags;
    if (g_sn.core_rc == 0) {
        *out_borrow_id = g_sn.core_id;
    }
    return g_sn.core_rc;
}

int32_t native_xfer_buffer_lent_borrow_context(uint32_t context_id, uint32_t buffer_id,
                                               uint32_t lender_context, uint32_t flags,
                                               uint32_t* out_borrow_id) {
    sn_core(context_id);
    g_sn.core_args[0] = buffer_id;
    g_sn.core_args[1] = lender_context;
    g_sn.core_args[2] = flags;
    if (g_sn.core_rc == 0) {
        *out_borrow_id = g_sn.core_id;
    }
    return g_sn.core_rc;
}

int32_t native_xfer_buffer_borrow_size(uint32_t context_id, uint32_t borrow_id) {
    sn_core(context_id);
    g_sn.core_args[0] = borrow_id;
    return g_sn.core_rc != 0 ? g_sn.core_rc : (int32_t)g_sn.core_value;
}

int32_t native_ipc_endpoint_has_cap(uint32_t endpoint, uint32_t cap) {
    g_sn.core_calls++;
    g_sn.core_args[0] = endpoint;
    g_sn.core_args[1] = cap;
    return g_sn.core_rc;
}

int32_t native_spawn_info_view(uint32_t context_id, uint32_t spawn_info_buffer_id,
                               uint32_t args_cap, native_spawn_info_view_t* out) {
    sn_core(context_id);
    g_sn.spawn_buffer_id = spawn_info_buffer_id;
    g_sn.core_args[0] = args_cap;
    if (g_sn.core_rc == 0) {
        *out = g_sn.spawn_view;
        if (out->args_whole_len > args_cap) {
            out->args_whole_len = args_cap;
        }
    }
    return g_sn.core_rc;
}

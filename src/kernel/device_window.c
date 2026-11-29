/* device_window.c - kernel mappings of device register windows. See
 * device_window.h for the contract. */
#include "device_window.h"

#include "arch/vm_layout.h"
#include "klog.h"
#include "memory.h"
#include "paging.h"
#include "physmem.h"
#include "sync/spinlock.h"

#define DEVICE_WINDOW_PAGE 0x1000ULL

/* One live window; refs == 0 marks a free entry. */
typedef struct {
    uint64_t phys;
    uint64_t length;
    uint64_t kva;
    uint32_t refs;
} device_window_t;

/* Written under g_window_lock. */
static device_window_t g_windows[DEVICE_WINDOW_LIMIT];
static ksync_spinlock_t g_window_lock;

/* Unmap `pages` pages from va and drop their translations on every CPU. */
static void device_window_unmap_pages(uint64_t va, uint64_t pages) {
    if (pages == 0u) {
        return;
    }
    for (uint64_t i = 0; i < pages; ++i) {
        (void)paging_unmap_4k(va + i * DEVICE_WINDOW_PAGE);
    }
    paging_invalidate_range_all(va, pages * DEVICE_WINDOW_PAGE);
}

/* Lowest VA in the device-window span where `length` bytes overlap no live
 * window, or 0 when none is left. */
static uint64_t device_window_find_va(uint64_t length) {
    const uint64_t span_end = KERNEL_MMIO_DEVICE_VA + KERNEL_MMIO_DEVICE_BYTES;
    uint64_t va = KERNEL_MMIO_DEVICE_VA;
    for (;;) {
        uint8_t moved = 0;
        if (va + length > span_end) {
            return 0;
        }
        for (uint32_t i = 0; i < DEVICE_WINDOW_LIMIT; ++i) {
            const device_window_t* w = &g_windows[i];
            if (w->refs != 0u && va < w->kva + w->length && w->kva < va + length) {
                va = w->kva + w->length;
                moved = 1;
            }
        }
        if (!moved) {
            return va;
        }
    }
}

int device_window_map(uint64_t phys, uint64_t length, uint64_t* out_kva) {
    uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_DEVICE;
    uint64_t pages = length / DEVICE_WINDOW_PAGE;
    device_window_t* slot = 0;
    uint64_t va = 0;
    if (!out_kva || phys == 0u || length == 0u || length > DEVICE_WINDOW_MAX_BYTES ||
        (phys & (DEVICE_WINDOW_PAGE - 1u)) != 0u || (length & (DEVICE_WINDOW_PAGE - 1u)) != 0u ||
        phys + length < phys) {
        return -1;
    }
    if (pfa_range_overlaps_ram(phys, length)) {
        klog_printf("[device-window] refused %016llx+%llx: overlaps RAM\n",
                    (unsigned long long)phys,
                    (unsigned long long)length);
        return -1;
    }

    ksync_spinlock_lock(&g_window_lock);
    for (uint32_t i = 0; i < DEVICE_WINDOW_LIMIT; ++i) {
        device_window_t* w = &g_windows[i];
        if (w->refs != 0u && phys >= w->phys && phys + length <= w->phys + w->length) {
            w->refs++;
            *out_kva = w->kva + (phys - w->phys);
            ksync_spinlock_unlock(&g_window_lock);
            return 0;
        }
        if (w->refs == 0u && !slot) {
            slot = w;
        }
    }
    va = slot ? device_window_find_va(length) : 0u;
    if (va == 0u) {
        ksync_spinlock_unlock(&g_window_lock);
        klog_printf("[device-window] refused %016llx+%llx: no window left\n",
                    (unsigned long long)phys,
                    (unsigned long long)length);
        return -1;
    }
    /* The VA may have held a released window; device_window_release dropped its
     * translations everywhere, so mapping the absent pages needs only the
     * local invalidation. */
    for (uint64_t i = 0; i < pages; ++i) {
        if (paging_map_4k(va + i * DEVICE_WINDOW_PAGE, phys + i * DEVICE_WINDOW_PAGE, flags) != 0) {
            device_window_unmap_pages(va, i);
            ksync_spinlock_unlock(&g_window_lock);
            return -1;
        }
        paging_invalidate(va + i * DEVICE_WINDOW_PAGE);
    }
    slot->phys = phys;
    slot->length = length;
    slot->kva = va;
    slot->refs = 1u;
    ksync_spinlock_unlock(&g_window_lock);
    klog_printf("[device-window] %016llx+%llx at %016llx\n",
                (unsigned long long)phys,
                (unsigned long long)length,
                (unsigned long long)va);
    *out_kva = va;
    return 0;
}

void device_window_release(uint64_t kva) {
    ksync_spinlock_lock(&g_window_lock);
    for (uint32_t i = 0; i < DEVICE_WINDOW_LIMIT; ++i) {
        device_window_t* w = &g_windows[i];
        if (w->refs == 0u || kva < w->kva || kva >= w->kva + w->length) {
            continue;
        }
        if (--w->refs == 0u) {
            device_window_unmap_pages(w->kva, w->length / DEVICE_WINDOW_PAGE);
            klog_printf("[device-window] %016llx+%llx released\n",
                        (unsigned long long)w->phys,
                        (unsigned long long)w->length);
        }
        break;
    }
    ksync_spinlock_unlock(&g_window_lock);
}

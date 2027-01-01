/* native_driver.c - Kernel-native (C) driver instance runner.
 * Spawns a native driver as a dedicated kernel thread with its own capability
 * profile and IPC endpoint, mirroring the WASM driver model without a WASM
 * runtime. */
#include "native_driver.h"
#include "arch/arch_cpu.h"
#include "klog.h"
#include "memory.h"
#include "paging.h"
#include "physmap.h"
#include "physmem.h"
#include "process.h"
#include "thread.h"
#include "process_manager.h"
#include "serial.h"
#include "framebuffer.h"
#include "idtable.h"
#include "ipc.h"
#include "arch/arch_io.h"
#include "list.h"
#include "user_mutex.h"
#include "policy.h"
#include "wasmos_driver_abi.h"
#include "capability.h"
#include "sync/spinlock.h"
#include "timer.h"
#include "xfer_buffer.h"
#include "hostcall_dma.h"
#include "io_region.h"
#include "native_image.h"
/* The system-call bodies (syscall_native.c): the table entries whose gate is
 * the system call's call them. */
#include "../../abi/generated/kernel/wasmos_syscall_bodies.h"
#include <string.h>
#include <stddef.h>

/* Virtual base used for framebuffer mapping in native driver processes.
 * Matches MM_USER_DEVICE_BASE in memory.c — kept as a local constant to
 * avoid exposing memory-layout internals in the shared ABI header. */
#define ND_DEVICE_VIRT_BASE 0x0000008400000000ULL

/* Verify ABI structs are layout-compatible with the kernel types. */
_Static_assert(sizeof(nd_framebuffer_info_t) == sizeof(framebuffer_info_t),
               "nd_framebuffer_info_t size mismatch");
_Static_assert(sizeof(nd_ipc_message_t) == sizeof(ipc_message_t), "nd_ipc_message_t size mismatch");

/* ELF64 constants — local to avoid a dependency on the boot-time elf.h. */
#define ELF_MAG0 0x7fu
#define ELF_MAG1 'E'
#define ELF_MAG2 'L'
#define ELF_MAG3 'F'
#define ELFCLASS64 2
#define ET_EXEC 2
#define ET_DYN 3
#define PT_LOAD 1
#define PF_W 2
#define PF_X 1

typedef struct {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} elf64_ehdr_t;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} elf64_phdr_t;

#define PAGE_SIZE 0x1000ULL
/* Committed image bytes per native-driver pid: a chunked list (list.h) of
 * {pid, bytes} entries under g_nd_heap_lock. An entry is reused through pid 0
 * rather than removed, and the list grows when every entry is taken. Created on
 * first use. */
typedef struct {
    uint32_t pid;
    uint64_t bytes;
} nd_heap_entry_t;
static list_t g_nd_heap;
static uint8_t g_nd_heap_ready;
static ksync_spinlock_t g_nd_heap_lock = {0};
#define ND_HEAP_CHUNK 16u

/* The entry of `pid`, or NULL. Caller holds g_nd_heap_lock. */
static nd_heap_entry_t* nd_heap_find_locked(uint32_t pid) {
    list_iter_t it;
    if (!g_nd_heap_ready) {
        return 0;
    }
    for (nd_heap_entry_t* e = (nd_heap_entry_t*)list_first(&g_nd_heap, &it); e;
         e = (nd_heap_entry_t*)list_next(&it)) {
        if (e->pid == pid) {
            return e;
        }
    }
    return 0;
}

/* Native coroutines may run on a driver-owned low virtual stack. Keep the
 * console staging buffer in the kernel image window: serial's
 * kernel-alias handling must never mistake a driver stack address for a
 * physical kernel pointer. */
static char g_nd_console_buffer[NATIVE_CONSOLE_CHUNK_MAX + 1u];
static ksync_spinlock_t g_nd_console_lock = {0};

/* Records `bytes` for `pid`. Dropped silently when no entry can be had (no
 * memory): the figure is accounting for ps, not something a load depends on. */
static void nd_heap_set(uint32_t pid, uint64_t bytes) {
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_nd_heap_lock);
    if (!g_nd_heap_ready && list_init(&g_nd_heap,
                                      (uint32_t)sizeof(nd_heap_entry_t),
                                      LIST_IMPL_ARRAY_CHUNK,
                                      ND_HEAP_CHUNK) == 0) {
        g_nd_heap_ready = 1;
    }
    nd_heap_entry_t* e = nd_heap_find_locked(pid);
    if (!e) {
        e = nd_heap_find_locked(0);
    }
    if (!e && g_nd_heap_ready) {
        e = (nd_heap_entry_t*)list_alloc(&g_nd_heap);
    }
    if (e) {
        e->pid = pid;
        e->bytes = bytes;
    }
    ksync_spinlock_unlock(&g_nd_heap_lock);
}

/* Bytes of process memory committed for a native driver's loaded image, as
 * recorded when its segments were mapped.  0 for pid 0 and for a pid with no
 * recorded entry — no distinction is made between "unknown" and "nothing
 * committed".  Reads under g_nd_heap_lock. */
uint64_t native_driver_heap_committed_bytes(uint32_t pid) {
    uint64_t bytes = 0;
    if (pid == 0) {
        return 0;
    }
    ksync_spinlock_lock(&g_nd_heap_lock);
    nd_heap_entry_t* e = nd_heap_find_locked(pid);
    if (e) {
        bytes = e->bytes;
    }
    ksync_spinlock_unlock(&g_nd_heap_lock);
    return bytes;
}

/* Drops a pid's accounting slot so it can be reused by a later process.  It
 * frees no memory — the pages themselves go with the address space at reap —
 * and is safe to call for a pid that has no slot.  pid 0 is ignored. */
void native_driver_heap_release(uint32_t pid) {
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_nd_heap_lock);
    nd_heap_entry_t* e = nd_heap_find_locked(pid);
    if (e) {
        e->pid = 0;
        e->bytes = 0;
    }
    ksync_spinlock_unlock(&g_nd_heap_lock);
}

/* -------------------------------------------------------------------------
 * API implementations
 * ---------------------------------------------------------------------- */

/* Writes len <= NATIVE_CONSOLE_CHUNK_MAX bytes to text slot `tty` through
 * g_nd_console_buffer; the caller holds g_nd_console_lock. */
static void nd_console_write_chunk_locked(uint32_t tty, const char* bytes, uint32_t len) {
    memcpy(g_nd_console_buffer, bytes, len);
    g_nd_console_buffer[len] = '\0';
    console_write_tty(tty, g_nd_console_buffer);
}

/* Contract on the declaration in native_driver.h. */
void native_console_write_chunk(uint32_t tty, const char* bytes, uint32_t len) {
    if (!bytes || len == 0u) {
        return;
    }
    if (len > NATIVE_CONSOLE_CHUNK_MAX) {
        len = NATIVE_CONSOLE_CHUNK_MAX;
    }
    ksync_spinlock_lock_noirq(&g_nd_console_lock);
    nd_console_write_chunk_locked(tty, bytes, len);
    ksync_spinlock_unlock_noirq(&g_nd_console_lock);
}

/* The ring-0 table entry holds g_nd_console_lock across the whole write, so
 * the bytes of one call reach the console contiguously whatever their count:
 * `ptr` is kernel-reachable memory and no access to it can fault or block. */
static int nd_console_write(const char* ptr, int len) {
    if (!ptr || len <= 0) {
        return WASMOS_INVAL;
    }
    uint32_t remaining = (uint32_t)len;
    uint32_t tty = process_current_ctty();
    ksync_spinlock_lock_noirq(&g_nd_console_lock);
    while (remaining > 0u) {
        uint32_t chunk =
            remaining > NATIVE_CONSOLE_CHUNK_MAX ? NATIVE_CONSOLE_CHUNK_MAX : remaining;
        nd_console_write_chunk_locked(tty, ptr + ((uint32_t)len - remaining), chunk);
        remaining -= chunk;
    }
    ksync_spinlock_unlock_noirq(&g_nd_console_lock);
    return 0;
}

/* The nd_* functions are the entries of the ring-0 wasmos_driver_api_t table
 * (wasmos_native_driver.h). Each resolves the calling process and calls the
 * native_* core that the ring-3 system call of the same name also calls
 * (syscall_native.c); the cores take the caller's context explicitly and answer
 * packed abi/errors.yaml codes. Where the system call's gate lives in its body,
 * the entry uses that gate too: nd_xfer_buffer_acquire and
 * nd_console_register_fb call the bodies, and nd_framebuffer_info,
 * nd_framebuffer_pixel and nd_framebuffer_set_geometry ask
 * sys_native_framebuffer_allowed (#762).
 *
 * TODO(#583): the table entries nd_console_read, nd_framebuffer_info,
 * nd_xfer_buffer_acquire, nd_xfer_buffer_map_borrowed,
 * nd_xfer_buffer_unmap_borrowed, nd_xfer_buffer_unborrow,
 * nd_xfer_buffer_release, nd_mutex_try_lock, nd_mutex_unlock,
 * nd_console_register_fb and nd_spawn_info answer native modules with a bare -1
 * or NULL, the contract of native ABI 21, in place of the core's code: a
 * caller cannot tell one failure from another. Passing the code through needs a
 * WASMOS_NATIVE_ABI_VERSION bump and every native caller updated. */
static int nd_console_read(char* ptr, int len) {
    if (!ptr || len <= 0) {
        return -1;
    }
    int n = 0;
    while (n < len) {
        uint8_t c = 0;
        if (serial_read_char(&c) <= 0) {
            break;
        }
        ptr[n++] = (char)c;
    }
    return n;
}

/* -1 for a caller without `mmio.map` (TODO(#583) above). */
static int nd_framebuffer_info(nd_framebuffer_info_t* out) {
    process_t* proc = process_get(process_current_pid());
    if (!out || !proc || sys_native_framebuffer_allowed(proc) != 0) {
        return -1;
    }
    /* framebuffer_info_t and nd_framebuffer_info_t are layout-identical
     * (verified by the _Static_assert above); cast is safe. */
    return framebuffer_get_info((framebuffer_info_t*)out);
}

static uint32_t nd_sched_ticks(void) {
    return (uint32_t)timer_ticks();
}

/* Per-driver borrow bookkeeping so buffer_release can reverse the exact borrow
 * and page mapping established by buffer_borrow.
 *
 * This is an idtable rather than a fixed array, so it grows on demand and
 * bounds each owner instead of handing the first driver to ask the whole pool
 * (docs/architecture/35-kernel-object-tables.md, obligations 1 and 4). The
 * distinction matters here more than the ceiling did: the pool is shared by
 * every native service, so an unbounded one lets a single driver starve the
 * framebuffer and the net stack, and the property worth having is that the
 * NEIGHBOUR still works.
 *
 * Lookup is by the caller's borrow_id or buffer_id, not by the table's own id,
 * so the walks below iterate the store rather than calling idtable_get. That is
 * the same scan the fixed array did, over a store that is no longer capped.
 *
 * LOCKING: idtable holds no lock of its own by design, so g_nd_borrow_lock is
 * this table's. Native services are separate processes and these entry points
 * run on whichever CPU the caller is on, so the previous unlocked global array
 * was racy on SMP as well as bounded. */
#define ND_BORROW_CHUNK 16

/* Per driver context. net-stack is the heaviest known consumer: several
 * persistent mappings (RX frame, four TX slots, interface class lookup and
 * subscribe, hrng) plus two per open socket, and a TCP server needs the
 * listening socket and each accepted one on top. The compositor adds one per
 * attached window surface. 64 leaves room for both without letting one driver's
 * leak reach its neighbours, and caps a context's mapping window at
 * 64 * ND_MAP_STRIDE = 1 GiB.
 * TODO(#1143): the table is fixed, so a native service past 64 mappings (a
 * channel service with many clients) is refused for want of table room, not
 * by a quota. */
#define ND_BORROW_PER_OWNER_MAX 64

typedef struct {
    idtable_header_t header; /* FIRST member: required by idtable */
    uint32_t driver_ctx;     /* 0 => free slot */
    uint32_t kind;
    uint32_t key_buffer_id; /* caller-supplied lookup key (0 for owner-local) */
    uint8_t owner_local;    /* 1 => object was acquired here (framebuffer) */
    xfer_buffer_owner_t owner;
    xfer_buffer_borrow_t borrow;
    uint64_t virt;
    uint64_t pages;
    /* The object's size in bytes (xfer_buffer_cpu_window_t.size_bytes) for a
     * borrowed slot: what xfer_buffer_borrowed_size answers. */
    uint32_t size_bytes;
    /* A borrowed slot only (owner_local 0). pinned_phys: the object's frames
     * the mapping holds a reference on (xfer_buffer_cpu_pin), 0 once detached.
     * reserve_phys: for a writable mapping, the zeroed frames a revoke maps in
     * its place, allocated with the mapping so a revoke never needs memory and
     * cannot fail; owned by the slot until the service unmaps it. 0 for a
     * read-only mapping, which a revoke points at the shared zero page. */
    uint64_t pinned_phys;
    uint64_t reserve_phys;
} nd_borrow_slot_t;

static idtable_t g_nd_borrows;
static ksync_spinlock_t g_nd_borrow_lock = {0};
static uint8_t g_nd_borrows_ready;

/* Distinct VA window per mapped buffer in a driver's address space, so a driver
 * can hold several owned buffers mapped at once without overlap. */
#define ND_MAP_STRIDE 0x01000000ULL /* 16 MiB */

/* Call with g_nd_borrow_lock held. */
static int nd_borrows_ensure_ready(void) {
    if (g_nd_borrows_ready) {
        return 0;
    }
    if (idtable_init(&g_nd_borrows,
                     (uint32_t)sizeof(nd_borrow_slot_t),
                     ND_BORROW_CHUNK,
                     ND_BORROW_PER_OWNER_MAX) != WASMOS_OK) {
        return -1;
    }
    g_nd_borrows_ready = 1;
    return 0;
}

/* A fresh slot for driver_ctx, or NULL with *out_status set: WASMOS_NOMEM when
 * the table cannot be created, else idtable_alloc's status (WASMOS_FULL at the
 * per-owner quota or when the store cannot grow). Call with g_nd_borrow_lock
 * held. */
static nd_borrow_slot_t* nd_borrow_alloc(uint32_t driver_ctx, int32_t* out_status) {
    int status = 0;
    if (nd_borrows_ensure_ready() != 0) {
        *out_status = WASMOS_NOMEM;
        return (nd_borrow_slot_t*)0;
    }
    nd_borrow_slot_t* slot = (nd_borrow_slot_t*)idtable_alloc(&g_nd_borrows, driver_ctx, &status);
    if (!slot) {
        *out_status = status != 0 ? (int32_t)status : WASMOS_FULL;
    }
    return slot;
}

/* Call with g_nd_borrow_lock held. */
static void nd_borrow_slot_clear(nd_borrow_slot_t* slot) {
    if (!slot) {
        return;
    }
    (void)idtable_free(&g_nd_borrows, slot->header.id);
}

/* The lowest ND_MAP_STRIDE window this context is not already using. VA only
 * has to be unique WITHIN a driver's address space, so the search is scoped to
 * one owner; the quota above is what bounds it. Call with the lock held. */
static uint64_t nd_borrow_pick_virt(uint32_t driver_ctx, const nd_borrow_slot_t* skip) {
    for (uint32_t index = 0; index < ND_BORROW_PER_OWNER_MAX; ++index) {
        const uint64_t candidate = ND_DEVICE_VIRT_BASE + (uint64_t)index * ND_MAP_STRIDE;
        list_iter_t it;
        const nd_borrow_slot_t* e = (const nd_borrow_slot_t*)list_first(&g_nd_borrows.store, &it);
        int taken = 0;
        while (e) {
            if (e != skip && e->header.in_use && e->driver_ctx == driver_ctx &&
                e->virt == candidate) {
                taken = 1;
                break;
            }
            e = (const nd_borrow_slot_t*)list_next(&it);
        }
        if (!taken) {
            return candidate;
        }
    }
    return 0;
}

/* Find this context's slot by the caller's key. Call with the lock held. */
static nd_borrow_slot_t* nd_borrow_find(uint32_t driver_ctx, uint32_t borrow_id,
                                        uint32_t key_buffer_id, int want_owner_local) {
    list_iter_t it;
    nd_borrow_slot_t* e;
    if (!g_nd_borrows_ready) {
        return (nd_borrow_slot_t*)0;
    }
    e = (nd_borrow_slot_t*)list_first(&g_nd_borrows.store, &it);
    while (e) {
        if (e->header.in_use && e->driver_ctx == driver_ctx &&
            (int)e->owner_local == want_owner_local) {
            if (borrow_id != 0u && e->borrow.borrow_id == borrow_id) {
                return e;
            }
            if (key_buffer_id != 0u && e->key_buffer_id == key_buffer_id) {
                return e;
            }
        }
        e = (nd_borrow_slot_t*)list_next(&it);
    }
    return (nd_borrow_slot_t*)0;
}

static int nd_map_pages(mm_context_t* ctx, uint64_t virt, uint64_t phys_base, uint64_t pages,
                        uint32_t borrow_flags) {
    uint32_t map_flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER;
    if (borrow_flags & BUFFER_BORROW_WRITE) {
        map_flags |= MEM_REGION_FLAG_WRITE;
    }
    for (uint64_t i = 0; i < pages; ++i) {
        (void)paging_unmap_4k_in_root(ctx->root_table, virt + i * PAGE_SIZE);
        if (paging_map_4k_in_root(
                ctx->root_table, virt + i * PAGE_SIZE, phys_base + i * PAGE_SIZE, map_flags) < 0) {
            for (uint64_t j = 0; j < i; ++j) {
                (void)paging_unmap_4k_in_root(ctx->root_table, virt + j * PAGE_SIZE);
            }
            return -1;
        }
    }
    return 0;
}

static void nd_unmap_pages(mm_context_t* ctx, uint64_t virt, uint64_t pages) {
    for (uint64_t i = 0; i < pages; ++i) {
        (void)paging_unmap_4k_in_root(ctx->root_table, virt + i * PAGE_SIZE);
    }
}

/* Map a transfer-buffer window: `pages` pages at `virt` onto the frames at
 * phys_base, and record them as a user region of the context so that
 * mm_user_access (memory.h) accepts a pointer into the window as a system-call
 * argument. The region has no backing of its own: the pages are mapped here
 * and by nd_borrow_detach_locked only, so a page of the window that is not
 * mapped is never demand-mapped. Returns 0, WASMOS_NOMEM when the region
 * cannot be recorded, or WASMOS_ERR_KERNEL_MAP_FAILED. */
static int32_t nd_window_map(mm_context_t* ctx, uint64_t virt, uint64_t phys_base, uint64_t pages,
                             uint32_t borrow_flags) {
    uint32_t region_flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER;
    if (borrow_flags & BUFFER_BORROW_WRITE) {
        region_flags |= MEM_REGION_FLAG_WRITE;
    }
    if (mm_context_add_region(ctx, virt, pages * PAGE_SIZE, region_flags, MEM_REGION_DEVICE) != 0) {
        return WASMOS_NOMEM;
    }
    if (nd_map_pages(ctx, virt, phys_base, pages, borrow_flags) != 0) {
        (void)mm_user_region_remove(ctx->id, virt, pages * PAGE_SIZE);
        return WASMOS_ERR_KERNEL_MAP_FAILED;
    }
    return 0;
}

/* Unmap a window nd_window_map made and drop its region record. */
static void nd_window_unmap(uint32_t context_id, uint64_t virt, uint64_t pages) {
    if (mm_user_region_remove(context_id, virt, pages * PAGE_SIZE) == 0) {
        return;
    }
    mm_context_t* ctx = mm_context_get(context_id);
    if (ctx && ctx->root_table != 0u) {
        nd_unmap_pages(ctx, virt, pages);
    }
}

/* Owner-push transfer-buffer object API for native drivers, mirroring
 * the WASM xfer_buffer_* hostcalls. Native drivers access buffer bytes through a
 * mapping, so acquire maps the owned object into the driver's address space and
 * returns the pointer; borrow grants a peer (returns a borrow_id for the wire)
 * without mapping; release unmaps + destroys (cascade-revoking borrows). The
 * per-driver slot table tracks the owned+mapped objects. */

/* Contract on the declaration in native_driver.h. */
int32_t native_xfer_buffer_acquire(uint32_t driver_ctx, uint32_t kind, uint32_t size,
                                   uint64_t* out_virt, uint32_t* out_buffer_id) {
    int32_t status = 0;
    if (!out_virt || !out_buffer_id || size == 0u) {
        return WASMOS_INVAL;
    }
    if (kind != BUFFER_KIND_TRANSFER && kind != BUFFER_KIND_FRAMEBUFFER) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    if (driver_ctx == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    mm_context_t* ctx = mm_context_get(driver_ctx);
    if (!ctx || ctx->root_table == 0) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }

    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
    nd_borrow_slot_t* slot = nd_borrow_alloc(driver_ctx, &status);
    if (!slot) {
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        return status;
    }
    uint64_t virt = nd_borrow_pick_virt(driver_ctx, slot);
    if (virt == 0u) {
        nd_borrow_slot_clear(slot);
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        return WASMOS_ERR_KERNEL_NO_WINDOW;
    }
    slot->driver_ctx = driver_ctx;
    slot->virt = virt;
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);

    xfer_buffer_owner_t owner = {0};
    status = xfer_buffer_acquire(kind, driver_ctx, size, &owner);
    uint64_t phys_base = 0u;
    uint64_t pages = 0u;
    if (status == WASMOS_ERR_NONE) {
        phys_base = xfer_buffer_object_phys(&owner.buffer);
        if (phys_base == 0u) {
            (void)xfer_buffer_release_owned(&owner);
            status = WASMOS_ERR_XFER_BUFFER_NO_BACKING;
        }
    }
    if (status == WASMOS_ERR_NONE) {
        pages = ((uint64_t)owner.buffer.size_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
        status =
            nd_window_map(ctx, virt, phys_base, pages, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE);
        if (status != 0) {
            (void)xfer_buffer_release_owned(&owner);
        }
    }
    if (status != WASMOS_ERR_NONE) {
        ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
        nd_borrow_slot_clear(slot);
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        return status;
    }
    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);

    slot->driver_ctx = driver_ctx;
    slot->kind = kind;
    slot->key_buffer_id = owner.buffer.buffer_id;
    slot->owner_local = 1;
    slot->owner = owner;
    memset(&slot->borrow, 0, sizeof(slot->borrow));
    slot->virt = virt;
    slot->pages = pages;
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
    *out_buffer_id = owner.buffer.buffer_id;
    *out_virt = virt;
    return 0;
}

/* Contract on the declaration in native_driver.h. */
int native_xfer_buffer_owns_mapped_kind(uint32_t driver_ctx, uint32_t kind) {
    int found = 0;
    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
    if (g_nd_borrows_ready) {
        list_iter_t it;
        const nd_borrow_slot_t* e = (const nd_borrow_slot_t*)list_first(&g_nd_borrows.store, &it);
        while (e) {
            if (e->header.in_use && e->driver_ctx == driver_ctx && e->owner_local &&
                e->kind == kind && e->key_buffer_id != 0u) {
                found = 1;
                break;
            }
            e = (const nd_borrow_slot_t*)list_next(&it);
        }
    }
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
    return found;
}

/* wasmos_driver_api_t.xfer_buffer_acquire: NULL on any refusal (TODO(#583)).
 * The system call's body decides, so a ring-0 image meets the gate a ring-3
 * image does: a BUFFER_KIND_FRAMEBUFFER object needs `mmio.map` (#762). */
static void* nd_xfer_buffer_acquire(uint32_t kind, uint32_t size, uint32_t* out_buffer_id) {
    process_t* proc = process_get(process_current_pid());
    uint64_t buffer_id = 0u;
    if (out_buffer_id) {
        *out_buffer_id = 0;
    }
    if (!proc) {
        return (void*)0;
    }
    const int64_t virt = sys_native_xfer_buffer_acquire(proc, kind, size, &buffer_id);
    if (virt <= 0) {
        return (void*)0;
    }
    if (out_buffer_id) {
        *out_buffer_id = (uint32_t)buffer_id;
    }
    return ptr_cast(void, (uint64_t)virt);
}

/* Drop what a borrowed slot holds once no page table names it any more: the
 * object frames it still pins, and its reserved replacement frames. The shared
 * zero page is never freed. */
static void nd_borrow_release_frames(uint64_t pinned_phys, uint64_t reserve_phys, uint64_t pages) {
    if (pinned_phys != 0u) {
        pfa_free_pages(pinned_phys, pages);
    }
    if (reserve_phys != 0u) {
        pfa_free_pages(reserve_phys, pages);
    }
}

/* One zeroed frame every detached read-only borrowed mapping points at; mapped
 * only read-only, so it stays zero. Allocated on first use and never freed. */
static uint64_t g_nd_zero_page;

/* A zeroed run of `pages` frames, zeroed through the physmap, or 0. */
static uint64_t nd_alloc_zeroed(uint64_t pages) {
    uint64_t phys = pfa_alloc_pages(pages);
    if (phys != 0u) {
        memset(phys_to_virt(phys), 0, (size_t)(pages * PAGE_SIZE));
    }
    return phys;
}

/* The shared zero page, allocated on first use; 0 when no frame could be had. */
static uint64_t nd_zero_page(void) {
    uint64_t page = __atomic_load_n(&g_nd_zero_page, __ATOMIC_ACQUIRE);
    if (page != 0u) {
        return page;
    }
    uint64_t fresh = nd_alloc_zeroed(1u);
    if (fresh == 0u) {
        return 0u;
    }
    uint64_t expected = 0u;
    if (!__atomic_compare_exchange_n(
            &g_nd_zero_page, &expected, fresh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pfa_free_pages(fresh, 1u);
        return expected;
    }
    return fresh;
}

/* Map a transfer-buffer grant owned by a peer into the calling native
 * service. The wire carries both buffer_id and borrow_id, so validate their
 * association rather than accepting a borrow for an unrelated object.
 *
 * The mapping holds a frame reference on the object's pages, taken together
 * with the authority check (xfer_buffer_cpu_pin), and lives as long as the
 * borrow: when the borrow ends -- unborrow, the owner's release or exit -- the
 * revoke hook swaps zeroed frames in under it (native_driver_xfer_windows_revoked)
 * before that reference is dropped, so the service's pointer stays mapped but
 * never reaches frames the allocator may hand out again. A revoke that lands
 * while this call is mapping is caught by the re-check after the slot is
 * recorded. */
int32_t native_xfer_buffer_map_borrowed(uint32_t driver_ctx, uint32_t kind, uint32_t buffer_id,
                                        uint32_t borrow_id, uint64_t* out_virt) {
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_cpu_window_t win = {0};
    mm_context_t* ctx;
    nd_borrow_slot_t* slot;
    uint64_t pages;
    uint64_t virt;
    int32_t status = 0;

    if (!out_virt || buffer_id == 0u || borrow_id == 0u) {
        return WASMOS_INVAL;
    }
    if (kind != BUFFER_KIND_TRANSFER) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_KIND;
    }
    if (driver_ctx == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    ctx = mm_context_get(driver_ctx);
    if (!ctx || ctx->root_table == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    status = xfer_buffer_get_borrowed(borrow_id, driver_ctx, &borrow, 0);
    if (status != WASMOS_ERR_NONE) {
        return status;
    }
    if (borrow.buffer.kind != kind || borrow.buffer.buffer_id != buffer_id) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    status = xfer_buffer_cpu_pin(buffer_id, borrow_id, driver_ctx, &win);
    if (status != WASMOS_ERR_NONE) {
        return status;
    }
    pages = ((uint64_t)win.size_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
    /* What a revoke will map in place of the object, secured now: a revoke must
     * take the mapping off the object's frames, and an allocation could fail. */
    uint64_t reserve = 0u;
    if (win.rights & BUFFER_BORROW_WRITE) {
        reserve = nd_alloc_zeroed(pages);
        if (reserve == 0u) {
            pfa_free_pages(win.phys_base, pages);
            return WASMOS_NOMEM;
        }
    } else if (nd_zero_page() == 0u) {
        pfa_free_pages(win.phys_base, pages);
        return WASMOS_NOMEM;
    }

    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
    /* One mapping per borrow: unmap_borrowed names its mapping by borrow id,
     * so a second mapping of the same borrow would let a short-lived one
     * (a title read) unmap a long-lived one (a surface) under its user. */
    if (nd_borrow_find(driver_ctx, borrow_id, 0u, 0)) {
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        nd_borrow_release_frames(win.phys_base, reserve, pages);
        return WASMOS_ERR_XFER_BUFFER_ALREADY_MAPPED;
    }
    slot = nd_borrow_alloc(driver_ctx, &status);
    if (!slot) {
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        nd_borrow_release_frames(win.phys_base, reserve, pages);
        return status;
    }
    virt = nd_borrow_pick_virt(driver_ctx, slot);
    if (virt == 0u) {
        nd_borrow_slot_clear(slot);
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        nd_borrow_release_frames(win.phys_base, reserve, pages);
        return WASMOS_ERR_KERNEL_NO_WINDOW;
    }
    /* Published before the mapping so a concurrent allocation for this context
     * cannot pick the same window. */
    slot->driver_ctx = driver_ctx;
    slot->virt = virt;
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);

    status = nd_window_map(ctx, virt, win.phys_base, pages, win.rights);
    if (status != 0) {
        ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
        nd_borrow_slot_clear(slot);
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        nd_borrow_release_frames(win.phys_base, reserve, pages);
        return status;
    }
    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
    slot->kind = kind;
    slot->key_buffer_id = buffer_id;
    slot->owner_local = 0;
    slot->borrow = borrow;
    slot->borrow.flags = win.rights;
    slot->pages = pages;
    slot->size_bytes = win.size_bytes;
    slot->pinned_phys = win.phys_base;
    slot->reserve_phys = reserve;
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
    /* A revoke that ran while the slot was being filled found nothing to
     * detach; it is recorded now, so the re-check detaches it if needed. */
    native_driver_xfer_windows_revoked(buffer_id);
    *out_virt = virt;
    return 0;
}

/* wasmos_driver_api_t.xfer_buffer_map_borrowed: NULL on any refusal
 * (TODO(#583)). */
static void* nd_xfer_buffer_map_borrowed(uint32_t kind, uint32_t buffer_id, uint32_t borrow_id) {
    process_t* proc = process_get(process_current_pid());
    uint64_t virt = 0u;
    if (!proc ||
        native_xfer_buffer_map_borrowed(proc->context_id, kind, buffer_id, borrow_id, &virt) != 0) {
        return (void*)0;
    }
    return ptr_cast(void, virt);
}

/* Take a borrowed slot off the object's frames without unmapping it: a native
 * service runs in ring 0, so a page it may still read must stay mapped. Every
 * page is pointed at the slot's reserved zeroed frames (a writable mapping) or
 * at the shared zero page, read-only (a read-only one) -- both secured when the
 * mapping was made, so this allocates nothing and cannot fail. The replacement
 * is invalidated on every CPU (paging_map_4k_in_root), and only then is the
 * object's reference dropped. A service whose address space is already gone
 * just drops the reference. Caller holds g_nd_borrow_lock. */
static void nd_borrow_detach_locked(nd_borrow_slot_t* slot) {
    mm_context_t* ctx = mm_context_get(slot->driver_ctx);
    if (ctx && ctx->root_table != 0u) {
        const uint64_t zero_page = __atomic_load_n(&g_nd_zero_page, __ATOMIC_ACQUIRE);
        uint32_t map_flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_USER;
        if (slot->reserve_phys != 0u) {
            map_flags |= MEM_REGION_FLAG_WRITE;
        }
        for (uint64_t i = 0; i < slot->pages; ++i) {
            const uint64_t va = slot->virt + i * PAGE_SIZE;
            const uint64_t replacement =
                slot->reserve_phys != 0u ? slot->reserve_phys + i * PAGE_SIZE : zero_page;
            if (paging_map_4k_in_root(ctx->root_table, va, replacement, map_flags) < 0) {
                /* Unmapped rather than left on the object: a fault in the
                 * service is a defect it reports, a read of recycled frames is
                 * not. */
                (void)paging_unmap_4k_in_root(ctx->root_table, va);
            }
        }
    }
    pfa_free_pages(slot->pinned_phys, slot->pages);
    slot->pinned_phys = 0u;
}

/* The next borrowed slot after table id `after` that holds the object's frames
 * and maps `buffer_id` (any object for 0), copied out; 0 when there is none.
 * Call with g_nd_borrow_lock held. */
static uint32_t nd_borrow_next_pinned_locked(uint32_t buffer_id, uint32_t after,
                                             nd_borrow_slot_t* out) {
    list_iter_t it;
    uint32_t best = 0u;
    nd_borrow_slot_t* e = (nd_borrow_slot_t*)list_first(&g_nd_borrows.store, &it);
    while (e) {
        if (e->header.in_use && !e->owner_local && e->pinned_phys != 0u && e->header.id > after &&
            (best == 0u || e->header.id < best) &&
            (buffer_id == 0u || e->key_buffer_id == buffer_id)) {
            best = e->header.id;
            *out = *e;
        }
        e = (nd_borrow_slot_t*)list_next(&it);
    }
    return best;
}

/* The registry is asked about each slot with g_nd_borrow_lock DROPPED: its lock
 * masks interrupts and its release re-enables preemption, which must not
 * happen while this lock -- which native services spin on -- is held. A slot
 * that lost its authority is detached only if it is still the same mapping
 * when the lock is taken again. */
void native_driver_xfer_windows_revoked(uint32_t buffer_id) {
    uint32_t after = 0u;
    for (;;) {
        nd_borrow_slot_t seen;
        ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
        uint32_t id =
            g_nd_borrows_ready ? nd_borrow_next_pinned_locked(buffer_id, after, &seen) : 0u;
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        if (id == 0u) {
            return;
        }
        after = id;
        if (xfer_buffer_cpu_authorized(
                seen.key_buffer_id, seen.borrow.borrow_id, 0u, seen.driver_ctx)) {
            continue;
        }
        ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
        nd_borrow_slot_t* e = (nd_borrow_slot_t*)idtable_get(&g_nd_borrows, id);
        if (e && e->header.in_use && !e->owner_local && e->pinned_phys == seen.pinned_phys &&
            e->borrow.borrow_id == seen.borrow.borrow_id && e->driver_ctx == seen.driver_ctx) {
            nd_borrow_detach_locked(e);
        }
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
    }
}

/* Contract on the declaration in native_driver.h. */
uint32_t native_xfer_buffer_borrowed_size(uint32_t driver_ctx, uint32_t borrow_id) {
    nd_borrow_slot_t* slot;
    uint32_t size = 0u;
    if (driver_ctx == 0u || borrow_id == 0u) {
        return 0u;
    }
    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
    slot = nd_borrow_find(driver_ctx, borrow_id, 0u, 0);
    if (slot && slot->virt != 0u) {
        size = slot->size_bytes;
    }
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
    return size;
}

static uint32_t nd_xfer_buffer_borrowed_size(uint32_t borrow_id) {
    process_t* proc = process_get(process_current_pid());
    return proc ? native_xfer_buffer_borrowed_size(proc->context_id, borrow_id) : 0u;
}

/* Contract on the declaration in native_driver.h. */
int32_t native_xfer_buffer_unmap_borrowed(uint32_t driver_ctx, uint32_t borrow_id) {
    nd_borrow_slot_t* slot = (nd_borrow_slot_t*)0;
    if (driver_ctx == 0u || borrow_id == 0u) {
        return WASMOS_INVAL;
    }
    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
    slot = nd_borrow_find(driver_ctx, borrow_id, 0u, 0);
    if (!slot) {
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        return WASMOS_ERR_XFER_BUFFER_NOT_MAPPED;
    }
    const uint64_t virt = slot->virt;
    const uint64_t pages = slot->pages;
    const uint64_t pinned_phys = slot->pinned_phys;
    const uint64_t reserve_phys = slot->reserve_phys;
    nd_borrow_slot_clear(slot);
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);

    nd_window_unmap(driver_ctx, virt, pages);
    nd_borrow_release_frames(pinned_phys, reserve_phys, pages);
    return 0;
}

static int nd_xfer_buffer_unmap_borrowed(uint32_t borrow_id) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return -1;
    }
    return native_xfer_buffer_unmap_borrowed(proc->context_id, borrow_id) == 0 ? 0 : -1;
}

/* Contract on the declaration in native_driver.h. */
int32_t native_xfer_buffer_borrow(uint32_t driver_ctx, uint32_t grantee_endpoint,
                                  uint32_t buffer_id, uint32_t flags, uint32_t* out_borrow_id) {
    const uint32_t rights = flags & ~(uint32_t)BUFFER_BORROW_OFFER;
    if (!out_borrow_id || rights == 0u ||
        (rights & ~(uint32_t)(BUFFER_BORROW_READ | BUFFER_BORROW_WRITE)) != 0u) {
        return WASMOS_INVAL;
    }
    if (driver_ctx == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (flags & BUFFER_BORROW_OFFER) {
        return xfer_buffer_borrow_offer(
            driver_ctx, grantee_endpoint, buffer_id, rights, out_borrow_id);
    }
    uint32_t grantee_ctx = 0;
    if (ipc_endpoint_owner(grantee_endpoint, &grantee_ctx) != IPC_OK || grantee_ctx == 0) {
        return WASMOS_NOENT;
    }

    xfer_buffer_t key = {BUFFER_KIND_TRANSFER, buffer_id, 0u};
    xfer_buffer_owner_t owner = {0};
    int32_t status = xfer_buffer_get_owned(&key, driver_ctx, &owner);
    if (status != WASMOS_ERR_NONE) {
        return status;
    }
    xfer_buffer_borrow_t borrow = {0};
    status = xfer_buffer_borrow(&owner, grantee_ctx, flags, &borrow);
    if (status != WASMOS_ERR_NONE) {
        return status;
    }
    *out_borrow_id = borrow.borrow_id;
    return 0;
}

/* wasmos_driver_api_t.xfer_buffer_borrow: the borrow id (> 0), or the packed
 * code native_xfer_buffer_borrow answers, as the ring-3 system call returns it
 * (sys_native_xfer_buffer_borrow). */
static int nd_xfer_buffer_borrow(uint32_t grantee_endpoint, uint32_t buffer_id, uint32_t flags) {
    process_t* proc = process_get(process_current_pid());
    uint32_t borrow_id = 0u;
    if (!proc) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    int32_t rc =
        native_xfer_buffer_borrow(proc->context_id, grantee_endpoint, buffer_id, flags, &borrow_id);
    if (rc != 0) {
        return rc;
    }
    return (int)borrow_id;
}

/* Contract on the declaration in native_driver.h. */
int32_t native_xfer_buffer_unborrow(uint32_t driver_ctx, uint32_t borrow_id) {
    if (driver_ctx == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    xfer_buffer_borrow_t borrow = {0};
    int32_t status = xfer_buffer_get_lent(borrow_id, driver_ctx, &borrow);
    if (status != WASMOS_ERR_NONE) {
        return status;
    }
    return xfer_buffer_unborrow(&borrow);
}

static int nd_xfer_buffer_unborrow(uint32_t borrow_id) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return -1;
    }
    return native_xfer_buffer_unborrow(proc->context_id, borrow_id) == WASMOS_ERR_NONE ? 0 : -1;
}

/* Contract on the declaration in native_driver.h. */
int32_t native_xfer_buffer_release(uint32_t driver_ctx, uint32_t buffer_id) {
    if (driver_ctx == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (buffer_id == 0u) {
        return WASMOS_INVAL;
    }

    /* Scoped to owner-local slots: map_borrowed records the peer's buffer_id
     * under the same key, and releasing through a borrowed slot would hand
     * xfer_buffer_release_owned a zeroed owner. */
    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
    nd_borrow_slot_t* slot = nd_borrow_find(driver_ctx, 0u, buffer_id, 1);
    if (!slot) {
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        return WASMOS_ERR_XFER_BUFFER_NOT_MAPPED;
    }
    const uint64_t virt = slot->virt;
    const uint64_t pages = slot->pages;
    const xfer_buffer_owner_t owner = slot->owner;
    nd_borrow_slot_clear(slot);
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);

    nd_window_unmap(driver_ctx, virt, pages);
    xfer_buffer_owner_t releasing = owner;
    return xfer_buffer_release_owned(&releasing);
}

static int nd_xfer_buffer_release(uint32_t buffer_id) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return -1;
    }
    return native_xfer_buffer_release(proc->context_id, buffer_id) == WASMOS_ERR_NONE ? 0 : -1;
}

/* A dying native service takes its borrow mappings with it. Without this the
 * slots stayed live forever with no owner to unmap them, which mattered doubly
 * when the table was a fixed global pool: driver churn drained it and every
 * other native service lost the ability to map anything
 * (docs/architecture/35-kernel-object-tables.md, obligation 5).
 *
 * The address space is torn down separately by mm_context_destroy, so the page
 * mappings need no unmapping here; what has to be undone is the xfer-buffer
 * object each owner-local slot still holds. */
/* A borrowed slot's frames go with the dying service; its address space, and
 * with it the mapping, is torn down by mm_context_destroy. Owner-local slots
 * are gone before this runs (native_driver_release_owner). */
static void nd_borrow_teardown(void* elem, void* user) {
    nd_borrow_slot_t* slot = (nd_borrow_slot_t*)elem;
    (void)user;
    if (slot && !slot->owner_local) {
        nd_borrow_release_frames(slot->pinned_phys, slot->reserve_phys, slot->pages);
    }
}

void native_driver_release_owner(uint32_t owner_context_id) {
    if (owner_context_id == 0u) {
        return;
    }
    /* Each owned object is released outside g_nd_borrow_lock: a release runs
     * the revoke hook, which takes that lock to detach the borrowed mappings of
     * the object. */
    for (;;) {
        xfer_buffer_owner_t releasing;
        int found = 0;
        ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
        if (g_nd_borrows_ready) {
            list_iter_t it;
            nd_borrow_slot_t* e = (nd_borrow_slot_t*)list_first(&g_nd_borrows.store, &it);
            while (e) {
                if (e->header.in_use && e->driver_ctx == owner_context_id && e->owner_local) {
                    releasing = e->owner;
                    nd_borrow_slot_clear(e);
                    found = 1;
                    break;
                }
                e = (nd_borrow_slot_t*)list_next(&it);
            }
        }
        ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
        if (!found) {
            break;
        }
        (void)xfer_buffer_release_owned(&releasing);
    }
    ksync_spinlock_lock_noirq(&g_nd_borrow_lock);
    if (g_nd_borrows_ready) {
        (void)idtable_release_owner(&g_nd_borrows, owner_context_id, nd_borrow_teardown, 0);
    }
    ksync_spinlock_unlock_noirq(&g_nd_borrow_lock);
}

static int nd_framebuffer_pixel(uint32_t x, uint32_t y, uint32_t color) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    if (sys_native_framebuffer_allowed(proc) != 0) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    return framebuffer_put_pixel(x, y, color);
}

/* Contract on the declaration in native_driver.h. */
int32_t native_io_port_read(uint32_t context_id, uint32_t port, uint32_t width, uint32_t* out) {
    if (!out || (width != 1u && width != 2u)) {
        return WASMOS_INVAL;
    }
    if (port > 0xFFFFu) {
        return WASMOS_ERR_IO_BAD_PORT;
    }
    if (policy_authorize_io(context_id, (uint16_t)port, width) != 0) {
        return WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    if (width == 1u) {
        uint8_t value = 0;
        if (arch_port_in8((uint16_t)port, &value) != 0) {
            return WASMOS_ERR_IO_NO_PORT_SPACE;
        }
        *out = value;
    } else {
        uint16_t value = 0;
        if (arch_port_in16((uint16_t)port, &value) != 0) {
            return WASMOS_ERR_IO_NO_PORT_SPACE;
        }
        *out = value;
    }
    return 0;
}

/* Contract on the declaration in native_driver.h. */
int32_t native_io_port_write(uint32_t context_id, uint32_t port, uint32_t width, uint32_t value) {
    if ((width != 1u && width != 2u) || value > (width == 1u ? 0xFFu : 0xFFFFu)) {
        return WASMOS_INVAL;
    }
    if (port > 0xFFFFu) {
        return WASMOS_ERR_IO_BAD_PORT;
    }
    if (policy_authorize_io(context_id, (uint16_t)port, width) != 0) {
        return WASMOS_ERR_IO_NOT_AUTHORIZED;
    }
    int rc = width == 1u ? arch_port_out8((uint16_t)port, (uint8_t)value)
                         : arch_port_out16((uint16_t)port, (uint16_t)value);
    return rc == 0 ? 0 : WASMOS_ERR_IO_NO_PORT_SPACE;
}

/* The value goes to `out` and the outcome to the return: 0xFF and 0xFFFF are
 * what an absent device reads back, so a refused read that returned them would
 * be indistinguishable from missing hardware. There being no current process
 * is not a policy decision and has its own code. */
static int nd_io_in8(uint16_t port, uint8_t* out) {
    process_t* proc = process_get(process_current_pid());
    uint32_t value = 0;
    if (!out) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    int32_t rc = native_io_port_read(proc->context_id, port, 1u, &value);
    if (rc == 0) {
        *out = (uint8_t)value;
    }
    return rc;
}

static int nd_io_in16(uint16_t port, uint16_t* out) {
    process_t* proc = process_get(process_current_pid());
    uint32_t value = 0;
    if (!out) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    int32_t rc = native_io_port_read(proc->context_id, port, 2u, &value);
    if (rc == 0) {
        *out = (uint16_t)value;
    }
    return rc;
}

static int nd_io_out8(uint16_t port, uint8_t val) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    return native_io_port_write(proc->context_id, port, 1u, val);
}

static int nd_io_out16(uint16_t port, uint16_t val) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    return native_io_port_write(proc->context_id, port, 2u, val);
}

/* Contract on the declaration in native_driver.h. */
int32_t native_framebuffer_set_geometry(uint32_t context_id, uint32_t width, uint32_t height,
                                        uint32_t stride) {
    uint32_t owner = 0;
    uint32_t ep = process_manager_framebuffer_endpoint();
    if (ep == IPC_ENDPOINT_NONE || ipc_endpoint_owner(ep, &owner) != IPC_OK ||
        owner != context_id) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    return framebuffer_set_geometry(width, height, stride);
}

static int nd_framebuffer_set_geometry(uint32_t width, uint32_t height, uint32_t stride) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    if (sys_native_framebuffer_allowed(proc) != 0) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    return native_framebuffer_set_geometry(proc->context_id, width, height, stride);
}

/* Register windows (wasmos_native_driver.h): the access itself is io_region's,
 * shared with the io_region_* host calls of both wasm runtimes. */
static int nd_io_region_read(uint32_t region, uint32_t offset, uint32_t width, uint32_t* out) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    if (!out) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    return io_region_read(proc->context_id, region, offset, width, out);
}

static int nd_io_region_write(uint32_t region, uint32_t offset, uint32_t width, uint32_t value) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    return io_region_write(proc->context_id, region, offset, width, value);
}

/* Driver-owned DMA region (wasmos_native_driver.h). The frames come from
 * dma_region_reserve, the gate every runtime's region allocator shares, which
 * zero-fills them, and are handed out as higher-half pointers like vm_map's.
 * TODO(nd-vm): reclaim the region when the driver exits; native drivers are
 * long-lived today, and vm_map has the same gap. */
static int nd_dma_region_alloc(uint32_t pages, void** out_ptr, uint64_t* out_phys) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    if (!out_ptr || !out_phys) {
        return WASMOS_ERR_DMA_INVALID;
    }
    uint64_t phys = 0;
    int32_t rc = dma_region_reserve(proc->context_id, pages, &phys);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    *out_ptr = ptr_cast(void, phys_to_virt(phys));
    *out_phys = phys;
    return 0;
}

static uint32_t nd_ipc_create_endpoint(void) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return IPC_ENDPOINT_NONE;
    }
    uint32_t ep = IPC_ENDPOINT_NONE;
    if (ipc_endpoint_create(proc->context_id, &ep) != 0) {
        return IPC_ENDPOINT_NONE;
    }
    return ep;
}

static int nd_ipc_send(uint32_t sender_context_id, uint32_t endpoint,
                       const nd_ipc_message_t* message) {
    return ipc_send_from(sender_context_id, endpoint, (const ipc_message_t*)message);
}

static int nd_ipc_recv(uint32_t receiver_context_id, uint32_t endpoint,
                       nd_ipc_message_t* out_message) {
    return ipc_recv_for(receiver_context_id, endpoint, (ipc_message_t*)out_message);
}

static int nd_ipc_wait(uint32_t receiver_context_id, uint32_t endpoint, uint32_t timeout_ms) {
    return ipc_endpoint_wait_for(receiver_context_id, endpoint, timeout_ms);
}

static int nd_ipc_select_listen(uint32_t owner_context_id, const uint32_t* endpoints,
                                uint32_t count, uint32_t* out_select_id) {
    return ipc_select_listen(owner_context_id, endpoints, count, out_select_id);
}

static int nd_ipc_select_wait(uint32_t select_id, uint32_t owner_context_id, uint32_t* out_ready_ep,
                              uint32_t timeout_ms) {
    return ipc_select_wait(select_id, owner_context_id, out_ready_ep, timeout_ms);
}

static void nd_ipc_select_destroy(uint32_t select_id, uint32_t owner_context_id) {
    ipc_select_destroy(select_id, owner_context_id);
}

/* The notify-grant entries (wasmos_native_driver.h, v20). The context ids a
 * ring-0 driver passes are its own, as for nd_ipc_send. */
static int nd_ipc_notify(uint32_t sender_context_id, uint32_t endpoint) {
    return ipc_notify_from(sender_context_id, endpoint);
}

static int nd_ipc_notification_create(uint32_t* out_endpoint) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    return ipc_notification_create(proc->context_id, out_endpoint);
}

static int nd_ipc_notify_grant(uint32_t owner_context_id, uint32_t endpoint,
                               uint32_t grantee_endpoint) {
    return ipc_notify_grant(owner_context_id, endpoint, grantee_endpoint);
}

static int nd_ipc_notify_revoke(uint32_t owner_context_id, uint32_t endpoint,
                                uint32_t grantee_context) {
    return ipc_notify_revoke(owner_context_id, endpoint, grantee_context);
}

/* The cleared count, saturated at INT32_MAX so it never reads as a code, as
 * sys_native_ipc_notification_take answers it. */
static int nd_ipc_notification_take(uint32_t owner_context_id, uint32_t endpoint) {
    uint32_t count = 0;
    int rc = ipc_notification_take(owner_context_id, endpoint, &count);
    if (rc != IPC_OK) {
        return rc;
    }
    return count > (uint32_t)INT32_MAX ? INT32_MAX : (int)count;
}

static void nd_sched_yield(void) {
    process_yield(PROCESS_RUN_IDLE);
}

static uint32_t nd_sched_current_pid(void) {
    return process_current_pid();
}

static uint32_t nd_thread_current_tid(void) {
    return thread_current_tid();
}

static int nd_mutex_try_lock(uint64_t mutex_addr) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return -1;
    }
    return user_mutex_user_try_lock(proc->context_id, mutex_addr, thread_current_tid(), 0);
}

static int nd_mutex_unlock(uint64_t mutex_addr) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return -1;
    }
    return user_mutex_user_unlock(proc->context_id, mutex_addr, thread_current_tid(), 0);
}

static uint32_t nd_early_log_size(void) {
    return serial_early_log_size();
}

static void nd_early_log_copy(uint8_t* dst, uint32_t offset, uint32_t len) {
    serial_early_log_copy(dst, offset, len);
}
/* Anonymous page mapping for a native service's heap. Native services run
 * supervisor and share the kernel higher-half, so physical pages returned as
 * higher-half pointers are directly usable — no per-service VA window needed
 * (identity-mapped kernel pointer). The pages are zero-filled, as ring-3
 * vm_map's are on first touch. The native stdlib slab allocator layers
 * malloc/free/calloc/realloc on top. TODO(nd-vm): track per-pid so a reaped
 * service's heap pages are reclaimed (native services are long-lived today). */
static void* nd_vm_map(uint32_t size) {
    uint64_t pages;
    uint64_t phys;
    if (size == 0) {
        return 0;
    }
    pages = ((uint64_t)size + (PAGE_SIZE - 1u)) / PAGE_SIZE;
    phys = nd_alloc_zeroed(pages);
    if (!phys) {
        return 0;
    }
    return ptr_cast(void, phys_to_virt(phys));
}

static void nd_vm_unmap(void* addr, uint32_t size) {
    uint64_t pages;
    uint64_t phys;
    if (!addr || size == 0) {
        return;
    }
    pages = ((uint64_t)size + (PAGE_SIZE - 1u)) / PAGE_SIZE;
    phys = virt_to_phys(addr);
    pfa_free_pages(phys, pages);
}
static int nd_ipc_endpoint_owner(uint32_t endpoint, uint32_t* out_owner_context_id) {
    return ipc_endpoint_owner(endpoint, out_owner_context_id);
}
/* Contract on the declaration in native_driver.h. */
int32_t native_ipc_endpoint_has_cap(uint32_t endpoint, uint32_t cap) {
    uint32_t owner = 0;
    if ((int32_t)endpoint < 0 || cap >= CAPABILITY_KIND_COUNT) {
        return WASMOS_INVAL;
    }
    if (ipc_endpoint_owner(endpoint, &owner) != IPC_OK || owner == 0u) {
        return WASMOS_NOENT;
    }
    return capability_has(owner, (capability_kind_t)cap) ? 1 : 0;
}

static int nd_ipc_endpoint_has_cap(uint32_t endpoint, uint32_t cap) {
    return native_ipc_endpoint_has_cap(endpoint, cap);
}

/* Contract on the declaration in native_driver.h. */
int32_t native_xfer_buffer_lent_borrow(uint32_t context_id, uint32_t buffer_id,
                                       uint32_t lender_endpoint, uint32_t flags,
                                       uint32_t* out_borrow_id) {
    uint32_t lender = 0;
    if (!out_borrow_id) {
        return WASMOS_INVAL;
    }
    if (context_id == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (ipc_endpoint_owner(lender_endpoint, &lender) != IPC_OK || lender == 0u) {
        return WASMOS_NOENT;
    }
    return xfer_buffer_check_lent(buffer_id, context_id, lender, flags, out_borrow_id);
}

/* Contract on the declaration in native_driver.h. */
int32_t native_xfer_buffer_lent_borrow_context(uint32_t context_id, uint32_t buffer_id,
                                               uint32_t lender_context, uint32_t flags,
                                               uint32_t* out_borrow_id) {
    if (!out_borrow_id) {
        return WASMOS_INVAL;
    }
    return xfer_buffer_check_lent(buffer_id, context_id, lender_context, flags, out_borrow_id);
}

/* wasmos_driver_api_t.xfer_buffer_lent_borrow_context: the borrow id or the
 * core's code. */
static int nd_xfer_buffer_lent_borrow_context(uint32_t buffer_id, uint32_t lender_context,
                                              uint32_t flags) {
    process_t* proc = process_get(process_current_pid());
    uint32_t borrow_id = 0;
    if (!proc) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    int32_t rc = native_xfer_buffer_lent_borrow_context(
        proc->context_id, buffer_id, lender_context, flags, &borrow_id);
    return rc != WASMOS_ERR_NONE ? rc : (int)borrow_id;
}

/* Contract on the declaration in native_driver.h. */
int32_t native_xfer_buffer_borrow_size(uint32_t context_id, uint32_t borrow_id) {
    uint32_t size = 0;
    int rc = xfer_buffer_borrow_size(borrow_id, context_id, &size);
    return rc != WASMOS_ERR_NONE ? rc : (int32_t)size;
}

/* wasmos_driver_api_t.xfer_buffer_borrow_size. */
static int nd_xfer_buffer_borrow_size(uint32_t borrow_id) {
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    return native_xfer_buffer_borrow_size(proc->context_id, borrow_id);
}

/* wasmos_driver_api_t.xfer_buffer_lent_borrow: the borrow id or the core's
 * code. */
static int nd_xfer_buffer_lent_borrow(uint32_t buffer_id, uint32_t lender_endpoint,
                                      uint32_t flags) {
    process_t* proc = process_get(process_current_pid());
    uint32_t borrow_id = 0;
    if (!proc) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    int32_t rc = native_xfer_buffer_lent_borrow(
        proc->context_id, buffer_id, lender_endpoint, flags, &borrow_id);
    return rc != WASMOS_ERR_NONE ? rc : (int)borrow_id;
}

/* wasmos_driver_api_t.console_register_fb: -1 on any refusal (TODO(#583)).
 * The system call's body decides, so a ring-0 caller meets the gate a ring-3
 * caller does (#762): the `mmio.map` capability, an endpoint of its own and a
 * mapped FRAMEBUFFER object of its own. `context_id` is not read; the caller
 * is the current process. */
static int nd_console_register_fb(uint32_t context_id, uint32_t endpoint) {
    (void)context_id;
    process_t* proc = process_get(process_current_pid());
    if (!proc || sys_native_console_register_fb(proc, endpoint) != 0) {
        return -1;
    }
    return 0;
}

static void nd_proc_exit(int code) {
    process_t* proc = process_get(process_current_pid());
    if (proc) {
        process_set_exit_status(proc, code);
    }
    process_yield(PROCESS_RUN_EXITED);
}

static void nd_proc_notify_ready(void) {
    process_manager_on_child_ready(process_current_pid());
}

/* -------------------------------------------------------------------------
 * ELF loader
 * ---------------------------------------------------------------------- */

static int elf_validate_entry(const uint8_t* data, uint32_t size) {
    const elf64_ehdr_t* hdr = (const elf64_ehdr_t*)data;
    for (uint16_t i = 0; i < hdr->e_phnum; ++i) {
        uint64_t ph_off = hdr->e_phoff + (uint64_t)i * sizeof(elf64_phdr_t);
        if (ph_off + sizeof(elf64_phdr_t) > (uint64_t)size) {
            return -1;
        }
        const elf64_phdr_t* ph = (const elf64_phdr_t*)(data + ph_off);
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X) || ph->p_memsz == 0) {
            continue;
        }
        if (hdr->e_entry >= ph->p_vaddr && hdr->e_entry - ph->p_vaddr < ph->p_memsz) {
            return 0;
        }
    }
    return -1;
}

static int elf_validate(const uint8_t* data, uint32_t size) {
    if (size < sizeof(elf64_ehdr_t)) {
        return -1;
    }
    const elf64_ehdr_t* hdr = (const elf64_ehdr_t*)data;
    if (hdr->e_ident[0] != ELF_MAG0 || hdr->e_ident[1] != (uint8_t)ELF_MAG1 ||
        hdr->e_ident[2] != (uint8_t)ELF_MAG2 || hdr->e_ident[3] != (uint8_t)ELF_MAG3) {
        return -1;
    }
    if (hdr->e_ident[4] != ELFCLASS64) {
        return -1;
    }
    if (hdr->e_machine != ARCH_ELF_MACHINE) {
        return -1;
    }
    if (hdr->e_type != ET_EXEC && hdr->e_type != ET_DYN) {
        return -1;
    }
    if (hdr->e_phentsize != sizeof(elf64_phdr_t) || hdr->e_phnum == 0) {
        return -1;
    }
    /* The whole program-header table lies inside the image, checked without
     * an offset sum that could wrap. */
    if (hdr->e_phoff > (uint64_t)size ||
        (uint64_t)hdr->e_phnum * sizeof(elf64_phdr_t) > (uint64_t)size - hdr->e_phoff) {
        return -1;
    }
    return 0;
}

/* TODO(#175): copy_into_root and zero_into_root reach a ring-0 image's
 * segments by switching to its root and writing through a 256-byte bounce
 * buffer, because load_segments maps them without MEM_REGION_FLAG_USER and
 * without a region record, so mm_user_access (memory.h) refuses them. The
 * ring-3 loader (native_driver_load_ring3) writes through the physmap; both
 * helpers go with the ring-0 path (phase P6). */
static int copy_into_root(uint64_t root_table, uint64_t dst_virt, const void* src, uint64_t size) {
    if (root_table == 0 || dst_virt == 0 || !src || size == 0) {
        return -1;
    }
    uint64_t prev_root = paging_get_current_root_table();
    const uint8_t* src_bytes = (const uint8_t*)src;
    uint64_t remaining = size;
    uint64_t dst_cur = dst_virt;
    const uint64_t chunk_size = 256ULL;
    uint8_t bounce[256];

    while (remaining > 0) {
        uint64_t n = (remaining < chunk_size) ? remaining : chunk_size;
        memcpy(bounce, src_bytes, (size_t)n);
        if (paging_switch_root(root_table) != 0) {
            (void)paging_switch_root(prev_root);
            return -1;
        }
        memcpy(ptr_cast(void, dst_cur), bounce, (size_t)n);
        /* The bytes may be code the image runs; make them visible to
         * instruction fetch while the target root still maps them. */
        paging_sync_instruction_cache(ptr_cast(void, dst_cur), n);
        if (paging_switch_root(prev_root) != 0) {
            return -1;
        }
        src_bytes += n;
        dst_cur += n;
        remaining -= n;
    }

    return 0;
}

static int zero_into_root(uint64_t root_table, uint64_t dst_virt, uint64_t size) {
    static const uint8_t zero_chunk[256] = {0};
    while (size > 0) {
        uint64_t chunk = size > sizeof(zero_chunk) ? sizeof(zero_chunk) : size;
        if (copy_into_root(root_table, dst_virt, zero_chunk, chunk) != 0) {
            return -1;
        }
        dst_virt += chunk;
        size -= chunk;
    }
    return 0;
}

typedef struct {
    uint64_t phys;
    uint64_t vpage;
    uint64_t pages;
} seg_alloc_t;

#define LOAD_SEG_MAX 64

static int load_segments(const uint8_t* elf_data, uint32_t elf_size, uint64_t root_table,
                         uint64_t* out_bytes) {
    const elf64_ehdr_t* hdr = (const elf64_ehdr_t*)elf_data;
    uint64_t total_bytes = 0;
    seg_alloc_t loaded[LOAD_SEG_MAX];
    uint32_t n_loaded = 0;

    for (uint16_t i = 0; i < hdr->e_phnum; ++i) {
        uint64_t ph_off = hdr->e_phoff + (uint64_t)i * sizeof(elf64_phdr_t);
        if (ph_off + sizeof(elf64_phdr_t) > (uint64_t)elf_size) {
            goto fail;
        }
        const elf64_phdr_t* ph = (const elf64_phdr_t*)(elf_data + ph_off);

        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        if (ph->p_offset + ph->p_filesz > (uint64_t)elf_size) {
            goto fail;
        }
        if (n_loaded >= LOAD_SEG_MAX) {
            goto fail;
        }

        /* Align the virtual base down to a page boundary. */
        uint64_t vpage = ph->p_vaddr & ~(PAGE_SIZE - 1ULL);
        uint64_t voff = ph->p_vaddr - vpage;
        uint64_t alloc_pages = (ph->p_memsz + voff + PAGE_SIZE - 1ULL) / PAGE_SIZE;

        uint64_t phys = pfa_alloc_pages(alloc_pages);
        if (phys == 0) {
            goto fail;
        }

        /* Record before any fallible operations so fail path always sees it. */
        loaded[n_loaded].phys = phys;
        loaded[n_loaded].vpage = vpage;
        loaded[n_loaded].pages = alloc_pages;
        ++n_loaded;

        uint32_t final_flags = MEM_REGION_FLAG_READ;
        if (ph->p_flags & PF_W) {
            final_flags |= MEM_REGION_FLAG_WRITE;
        }
        if (ph->p_flags & PF_X) {
            final_flags |= MEM_REGION_FLAG_EXEC;
        }

        /* Always map writable first so memcpy can populate the pages.
         * Segments that don't request write will be remapped after the copy. */
        uint32_t copy_flags = final_flags | MEM_REGION_FLAG_WRITE;

        for (uint64_t p = 0; p < alloc_pages; ++p) {
            (void)paging_unmap_4k_in_root(root_table, vpage + p * PAGE_SIZE);
            if (paging_map_4k_in_root(
                    root_table, vpage + p * PAGE_SIZE, phys + p * PAGE_SIZE, copy_flags) < 0) {
                goto fail;
            }
        }

        const uint8_t* src = elf_data + ph->p_offset;

        if (ph->p_filesz > 0) {
            if (copy_into_root(root_table, ph->p_vaddr, src, ph->p_filesz) != 0) {
                goto fail;
            }
        }
        if (ph->p_memsz > ph->p_filesz) {
            if (zero_into_root(
                    root_table, ph->p_vaddr + ph->p_filesz, ph->p_memsz - ph->p_filesz) != 0) {
                goto fail;
            }
        }

        /* Drop the temporary write permission for read-only/execute segments. */
        if (copy_flags != final_flags) {
            for (uint64_t p = 0; p < alloc_pages; ++p) {
                (void)paging_map_4k_in_root(
                    root_table, vpage + p * PAGE_SIZE, phys + p * PAGE_SIZE, final_flags);
            }
        }
        total_bytes += alloc_pages * PAGE_SIZE;
    }
    if (out_bytes) {
        *out_bytes = total_bytes;
    }
    return 0;

fail:
    for (uint32_t j = 0; j < n_loaded; ++j) {
        for (uint64_t p = 0; p < loaded[j].pages; ++p) {
            (void)paging_unmap_4k_in_root(root_table, loaded[j].vpage + p * PAGE_SIZE);
        }
        pfa_free_pages(loaded[j].phys, loaded[j].pages);
    }
    return -1;
}

/* -------------------------------------------------------------------------
 * Ring-3 loader
 * ---------------------------------------------------------------------- */

/* What nd_r3_load_piece needs besides the piece: the image and where its
 * regions go, and the bytes loaded so far. */
typedef struct {
    uint32_t context_id;
    const uint8_t* elf;
    uint64_t loaded_bytes;
} nd_r3_load_t;

/* One run of a ring-3 image's pages (native_image_plan_ring3): zeroed frames,
 * the run's file bytes copied in through the physmap, recorded at the link
 * address as a user region that owns the frames, with the run's permissions.
 * Returns 0, or -1 with the reason logged and the frames freed. */
static int nd_r3_load_piece(const native_image_piece_t* piece, void* ctx_) {
    nd_r3_load_t* ctx = (nd_r3_load_t*)ctx_;
    const uint64_t phys = pfa_alloc_pages(piece->pages);
    if (phys == 0) {
        klog_write("[native-driver] no memory for a ring-3 segment\n");
        return -1;
    }
    uint8_t* kva = ptr_cast(uint8_t, phys_to_virt(phys));
    memset(kva, 0, (size_t)(piece->pages * PAGE_SIZE));
    if (piece->file_bytes != 0) {
        memcpy(kva + (piece->file_va - piece->page_va),
               ctx->elf + piece->file_off,
               (size_t)piece->file_bytes);
    }
    uint32_t flags = MEM_REGION_FLAG_USER;
    if (piece->pf_flags & NATIVE_IMAGE_PF_R) {
        flags |= MEM_REGION_FLAG_READ;
    }
    if (piece->pf_flags & NATIVE_IMAGE_PF_W) {
        flags |= MEM_REGION_FLAG_WRITE;
    }
    if (piece->pf_flags & NATIVE_IMAGE_PF_X) {
        flags |= MEM_REGION_FLAG_EXEC;
        /* The bytes are fetched as instructions through the user mapping of
         * the same frames. */
        paging_sync_instruction_cache(kva, piece->pages * PAGE_SIZE);
    }
    const int32_t rc = mm_user_region_place_at(
        ctx->context_id, piece->page_va, piece->pages, phys, flags, MEM_REGION_CODE);
    if (rc != 0) {
        pfa_free_pages(phys, piece->pages);
        klog_write("[native-driver] ring-3 segment could not be recorded\n");
        return -1;
    }
    ctx->loaded_bytes += piece->pages * PAGE_SIZE;
    return 0;
}

/* Contract on the declaration in native_driver.h. */
int32_t native_driver_load_ring3(uint32_t context_id, const uint8_t* elf_data, uint32_t elf_size,
                                 const char* name, uint32_t stack_bytes,
                                 native_ring3_image_t* out) {
    klog_printf("[native-driver] loading %s for ring 3\n", name ? name : "?");
    uint64_t entry = 0;
    const char* why = "no image";
    if (!out || native_image_check_ring3(elf_data,
                                         elf_size,
                                         ARCH_ELF_MACHINE,
                                         MM_USER_IMAGE_BASE,
                                         MM_USER_IMAGE_SIZE,
                                         &entry,
                                         &why) != 0) {
        klog_printf("[native-driver] %s refused for ring 3: %s\n", name ? name : "?", why);
        return WASMOS_ERR_APP_START_NATIVE_LOAD;
    }
    nd_r3_load_t load = {context_id, elf_data, 0};
    if (native_image_plan_ring3(elf_data, elf_size, nd_r3_load_piece, &load) != 0) {
        return WASMOS_ERR_APP_START_NATIVE_LOAD;
    }

    const uint64_t stack_pages =
        stack_bytes == 0u ? 16u : ((uint64_t)stack_bytes + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    uint64_t stack_base = 0;
    if (mm_user_region_reserve(context_id,
                               MM_USER_NATIVE_STACK_BASE + PAGE_SIZE,
                               MM_USER_NATIVE_STACK_SIZE - PAGE_SIZE,
                               stack_pages,
                               MEM_REGION_FLAG_USER | MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE,
                               MEM_REGION_STACK,
                               &stack_base) != 0) {
        klog_write("[native-driver] no ring-3 stack\n");
        return WASMOS_ERR_APP_START_NATIVE_LOAD;
    }
    nd_heap_set(process_current_pid(), load.loaded_bytes);
    out->entry_pc = entry;
    out->stack_top = stack_base + stack_pages * PAGE_SIZE;
    return 0;
}

/* Contract on the declaration in native_driver.h. */
int32_t native_spawn_info_view(uint32_t context_id, uint32_t spawn_info_buffer_id,
                               uint32_t args_cap, native_spawn_info_view_t* out) {
    xfer_buffer_t key;
    xfer_buffer_owner_t owner;

    if (!out) {
        return WASMOS_INVAL;
    }
    if (context_id == 0u || spawn_info_buffer_id == 0u) {
        return WASMOS_NOENT;
    }
    key.kind = BUFFER_KIND_TRANSFER;
    key.buffer_id = spawn_info_buffer_id;
    key.size_bytes = 0;
    if (xfer_buffer_get_owned(&key, context_id, &owner) != WASMOS_ERR_NONE) {
        return WASMOS_NOENT;
    }
    const uint64_t phys = xfer_buffer_object_phys(&owner.buffer);
    if (phys == 0u) {
        return WASMOS_NOENT;
    }
    const uint8_t* kva = ptr_cast(uint8_t, phys_to_virt(phys));
    if (owner.buffer.size_bytes < sizeof(wasmos_spawn_info_t)) {
        return WASMOS_ERR_KERNEL_BAD_SPAWN_INFO;
    }
    /* The process owns the buffer and can write it, so the record is copied
     * once and every later use reads the copy. */
    memcpy(&out->header, kva, sizeof(out->header));
    if (out->header.magic != WASMOS_SPAWN_INFO_MAGIC) {
        return WASMOS_ERR_KERNEL_BAD_SPAWN_INFO;
    }
    out->args = (const uint8_t*)0;
    out->args_whole_len = 0u;
    if (args_cap == 0u) {
        return 0;
    }
    if (out->header.args_off > owner.buffer.size_bytes ||
        out->header.args_len > owner.buffer.size_bytes - out->header.args_off) {
        return WASMOS_ERR_KERNEL_BAD_SPAWN_INFO;
    }
    uint32_t n = out->header.args_len < args_cap ? out->header.args_len : args_cap;
    while (n > 0u && kva[out->header.args_off + n - 1u] != 0u) {
        --n;
    }
    out->args = kva + out->header.args_off;
    out->args_whole_len = n;
    return 0;
}

/* wasmos_driver_api_t.spawn_info: 0, or -1 on any refusal (TODO(#583)). */
static int nd_spawn_info(wasmos_spawn_info_t* out, char* args_buf, uint32_t args_cap) {
    process_t* proc = process_get(process_current_pid());
    native_spawn_info_view_t view;

    if (!out || !proc) {
        return -1;
    }
    if (native_spawn_info_view(
            proc->context_id, proc->spawn_info_buffer_id, args_buf ? args_cap : 0u, &view) != 0) {
        return -1;
    }
    *out = view.header;
    if (args_buf && args_cap > 0u) {
        for (uint32_t i = 0; i < args_cap; ++i) {
            args_buf[i] = i < view.args_whole_len ? (char)view.args[i] : '\0';
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Public entry point
 * ---------------------------------------------------------------------- */

/* Loads a native driver ELF into an existing memory context, builds the
 * wasmos_driver_api_t vtable, switches to that context's root, and CALLS the
 * driver's entry point.
 *
 * It does not return until the driver's entry returns, so a driver whose
 * initialize is an event loop never comes back here.  A driver that exits
 * through the process path does not return either.  When entry does return, the
 * caller's CR3 is restored first.
 *
 * elf_data is borrowed for the load; its segments are COPIED into freshly mapped
 * pages in ctx's address space, at the low VAs the ELF's program headers name,
 * so nothing keeps referencing the source buffer.  The api structure is built on
 * this function's stack and stays valid only for the duration of the call — it
 * is reachable from the driver because every callback sits in the shared
 * higher-half mapping present in both roots.
 *
 * init_argv and init_argc are accepted and DELIBERATELY IGNORED; a native driver
 * reads its startup values through api->spawn_info() instead, and entry receives
 * the api table as its only argument.
 *
 * Returns WASMOS_ERR_APP_START_NATIVE_LOAD for a failed ELF validation, a
 * missing memory context, a failed segment load, an entry point outside an
 * executable segment, or a failed CR3 switch, and WASMOS_ERR_DRIVER_ABI_MISMATCH
 * when the entry returns -2, the native ABI's rejection of the api table's
 * version (wasmos_native_driver.h). Otherwise the driver ran: 0, with the
 * entry's own status in *out_entry_status, which the process manager makes the
 * process's exit status. */
int native_driver_start(uint32_t context_id, const uint8_t* elf_data, uint32_t elf_size,
                        const char* name, const uint32_t* init_argv, uint32_t init_argc,
                        int32_t* out_entry_status) {
    uint32_t pid = process_current_pid();
    uint64_t loaded_bytes = 0;
    klog_printf("[native-driver] loading %s\n", name ? name : "?");

    if (elf_validate(elf_data, elf_size) != 0) {
        klog_write("[native-driver] ELF validation failed\n");
        return WASMOS_ERR_APP_START_NATIVE_LOAD;
    }

    mm_context_t* ctx = mm_context_get(context_id);
    if (!ctx || ctx->root_table == 0) {
        klog_write("[native-driver] no memory context\n");
        return WASMOS_ERR_APP_START_NATIVE_LOAD;
    }

    if (load_segments(elf_data, elf_size, ctx->root_table, &loaded_bytes) != 0) {
        klog_write("[native-driver] segment load failed\n");
        return WASMOS_ERR_APP_START_NATIVE_LOAD;
    }
    nd_heap_set(pid, loaded_bytes);

    const elf64_ehdr_t* hdr = (const elf64_ehdr_t*)elf_data;
    if (elf_validate_entry(elf_data, elf_size) != 0) {
        klog_write("[native-driver] ELF entry point outside executable segment\n");
        return WASMOS_ERR_APP_START_NATIVE_LOAD;
    }
    native_driver_entry_fn_t entry = fn_cast(native_driver_entry_fn_t, hdr->e_entry);

    wasmos_driver_api_t api;
    memset(&api, 0, sizeof(api));
    api.console_write = nd_console_write;
    api.console_read = nd_console_read;
    api.framebuffer_info = nd_framebuffer_info;
    api.framebuffer_pixel = nd_framebuffer_pixel;
    api.io_in8 = nd_io_in8;
    api.io_in16 = nd_io_in16;
    api.io_out8 = nd_io_out8;
    api.io_out16 = nd_io_out16;
    api.ipc_create_endpoint = nd_ipc_create_endpoint;
    api.ipc_send = nd_ipc_send;
    api.ipc_recv = nd_ipc_recv;
    api.ipc_wait = nd_ipc_wait;
    api.ipc_select_listen = nd_ipc_select_listen;
    api.ipc_select_wait = nd_ipc_select_wait;
    api.ipc_select_destroy = nd_ipc_select_destroy;
    api.sched_yield = nd_sched_yield;
    api.sched_ticks = nd_sched_ticks;
    api.sched_current_pid = nd_sched_current_pid;
    api.thread_current_tid = nd_thread_current_tid;
    api.mutex_try_lock = nd_mutex_try_lock;
    api.mutex_unlock = nd_mutex_unlock;
    api.proc_exit = nd_proc_exit;
    api.proc_notify_ready = nd_proc_notify_ready;
    api.early_log_size = nd_early_log_size;
    api.early_log_copy = nd_early_log_copy;
    api.ipc_endpoint_owner = nd_ipc_endpoint_owner;
    api.console_register_fb = nd_console_register_fb;
    api.abi_magic = WASMOS_NATIVE_ABI_MAGIC;
    api.abi_version = WASMOS_NATIVE_ABI_VERSION;
    api.spawn_info = nd_spawn_info;
    api.xfer_buffer_acquire = nd_xfer_buffer_acquire;
    api.xfer_buffer_map_borrowed = nd_xfer_buffer_map_borrowed;
    api.xfer_buffer_unmap_borrowed = nd_xfer_buffer_unmap_borrowed;
    api.xfer_buffer_borrow = nd_xfer_buffer_borrow;
    api.xfer_buffer_unborrow = nd_xfer_buffer_unborrow;
    api.xfer_buffer_release = nd_xfer_buffer_release;
    api.vm_map = nd_vm_map;
    api.vm_unmap = nd_vm_unmap;
    api.ipc_peer_await = ipc_peer_await;
    api.io_region_read = nd_io_region_read;
    api.io_region_write = nd_io_region_write;
    api.dma_region_alloc = nd_dma_region_alloc;
    api.framebuffer_set_geometry = nd_framebuffer_set_geometry;
    api.xfer_buffer_borrowed_size = nd_xfer_buffer_borrowed_size;
    api.ipc_endpoint_has_cap = nd_ipc_endpoint_has_cap;
    api.xfer_buffer_lent_borrow = nd_xfer_buffer_lent_borrow;
    api.ipc_notify = nd_ipc_notify;
    api.ipc_notification_create = nd_ipc_notification_create;
    api.ipc_notify_grant = nd_ipc_notify_grant;
    api.ipc_notify_revoke = nd_ipc_notify_revoke;
    api.ipc_notification_take = nd_ipc_notification_take;
    api.xfer_buffer_borrow_size = nd_xfer_buffer_borrow_size;
    api.xfer_buffer_lent_borrow_context = nd_xfer_buffer_lent_borrow_context;

    klog_write("[native-driver] calling initialize\n");
    /* The ELF is mapped only in the driver's address space (low VA, e.g.
     * IMAGE_BASE 0x10000000).  The kernel's page table has a bootstrap
     * identity mapping for 0..1 GB that points to different physical pages
     * than the ELF segments.  Switch to the driver's CR3 so that the entry
     * point resolves to the actual ELF code.  All kernel callback functions
     * are at higher-half VAs shared between every address space (PML4[511])
     * and remain reachable with the driver's CR3 active. */
    uint64_t kernel_cr3 = paging_get_current_root_table();
    if (paging_switch_root(ctx->root_table) != 0) {
        klog_write("[native-driver] CR3 switch to driver failed\n");
        return WASMOS_ERR_APP_START_NATIVE_LOAD;
    }
    /* entry() takes only the api table: a native driver reads its startup
     * values from api->spawn_info(), so init_argv/init_argc have nothing to
     * forward (ABI 14 dropped the three always-zero int parameters). */
    (void)init_argv;
    (void)init_argc;
    int rc = entry(&api);
    /* Restore kernel CR3 if entry() returned (error path or graceful exit
     * that did not go through process_yield(PROCESS_RUN_EXITED)). */
    (void)paging_switch_root(kernel_cr3);
    if (rc == -2) {
        klog_write("[native-driver] ABI mismatch\n");
        return WASMOS_ERR_DRIVER_ABI_MISMATCH;
    }
    klog_write("[native-driver] initialize returned\n");
    if (out_entry_status) {
        *out_entry_status = rc;
    }
    return 0;
}

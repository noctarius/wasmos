/* process_manager_spawn.c - PM SPAWN request handling.
 * Reads a WASMOS-APP payload from the FS or initfs, parses it, sets up the child
 * process address space, grants IPC endpoints and capabilities, then starts the WASM
 * or native driver.  Responds with PROC_IPC_RESP when the child is ready. */
#include "process_manager_internal.h"
#include "dylink.h"
#include "klog.h"
#include "kmem.h"
#include "pty_registry.h"
#include "process_manager.h"
#include "sync/spinlock.h"
#include "capability.h"
#include "device_window.h"
#include "pci_config.h"
#include "memory.h"
#include "paging.h"
#include "physmap.h"
#include "physmem.h"
#include "native_driver.h"
#include "string.h"
#include "timer.h"
#include "wasmos_app_meta.h"
#include "wasmos_exec_format.h"
#include "wasmos_spawn_info.h"
#include "sched.h"
#include "string.h"

/* Scheduler band for a spawned app based on its exec-format flags.  Drivers get
 * SCHED_PRIO_DRIVER so latency-critical device work -- e.g. the serial driver
 * draining the UART RX FIFO on its IRQ before it overruns -- outranks ordinary
 * apps under load.
 *
 * Services get SCHED_PRIO_SERVICE so they respond to app requests promptly
 * instead of competing in the WASM band; the VT input multiplexer in particular
 * must run to process serial input the driver hands it, or input stalls during a
 * spawn storm.  Boosting a band above the apps is only safe while every service
 * in it blocks at idle: the anti-starvation streak in cpu_sched_pick_next keeps
 * a spinning service from locking apps out entirely, but it concedes only one
 * slot in SCHED_ANTISTARVATION_STREAK, so the apps still crawl.  Plain apps keep
 * the WASM band. */
static uint8_t pm_sched_prio_for_flags(uint32_t flags) {
    if (flags & WASMOS_APP_FLAG_DRIVER) {
        return (uint8_t)SCHED_PRIO_DRIVER;
    }
    if (flags & WASMOS_APP_FLAG_SERVICE) {
        return (uint8_t)SCHED_PRIO_SERVICE;
    }
    return (uint8_t)SCHED_PRIO_WASM;
}

/* Failures of the PM's own helpers (reads, broker plans, capability grants)
 * that never leave the PM: each caller maps one onto the packed code of its
 * reply. The steps that build a child return packed codes themselves
 * (pm_spawn_from_buffer, pm_spawn_module). */
typedef enum {
    PM_SPAWN_INTERNAL_ERR_BAD_ARGS = -1000,
    PM_SPAWN_INTERNAL_ERR_ALLOC = -1001,
    PM_SPAWN_INTERNAL_ERR_BAD_PROCESS = -1005,
    PM_SPAWN_INTERNAL_ERR_CAPS_APPLY = -1006,
    PM_SPAWN_INTERNAL_ERR_RECV = -1009,
    PM_SPAWN_INTERNAL_ERR_SEND = -1010,
    PM_SPAWN_INTERNAL_ERR_BOUNDS = -1011,
    PM_SPAWN_INTERNAL_ERR_BAD_REPLY = -1012,
    /* A link-set library's STAT answered that the path does not exist: the
     * one read failure after which the library search tries its next
     * directory (pm_link_on_read). */
    PM_SPAWN_INTERNAL_ERR_LIB_ABSENT = -1013
} pm_spawn_internal_error_t;

/* --- PM's per-operation transfer buffers ----------------------------------
 * PM does NOT keep a single shared buffer. Each operation (one spawn, one FS
 * read) acquires its own BUFFER_KIND_TRANSFER object owned by PM, uses it, and
 * releases it when the operation completes. Concurrent operations therefore get
 * distinct objects and buffer_ids, matching the object model (a context owns as
 * many live buffers as it has live operations). PM hands an operation's
 * buffer_id to a provider (e.g. fs-manager) which borrows it to fill it; PM
 * reads the result out of the object it owns and then releases it.
 *
 * Returns WASMOS_ERR_NONE or xfer_buffer_acquire's packed code. A failure is
 * logged with that code, because a spawn reports it to the requester only as
 * WASMOS_ERR_PROC_*_NO_PM_FSBUF. */
static int pm_xfer_acquire(uint32_t pm_context_id, uint32_t minimum_size,
                           xfer_buffer_owner_t* out) {
    if (minimum_size == 0u) {
        minimum_size = 1u;
    }
    int rc = xfer_buffer_acquire(BUFFER_KIND_TRANSFER, pm_context_id, minimum_size, out);
    if (rc != WASMOS_ERR_NONE) {
        klog_printf("[pm] no %u-byte transfer buffer: %s (%llu KiB free)\n",
                    minimum_size,
                    wasmos_strerror((wasmos_error_code_t)rc),
                    (unsigned long long)(pfa_free_bytes() / 1024u));
    }
    return rc;
}

/* Kernel VA of the backing of a PM-owned buffer, or 0 if it is not live. */
static uint8_t* pm_xfer_owner_ptr(const xfer_buffer_owner_t* owner) {
    uint64_t phys = 0u;

    if (!owner) {
        return 0;
    }
    phys = xfer_buffer_object_phys(&owner->buffer);
    if (phys == 0u) {
        return 0;
    }
    return ptr_cast(uint8_t, phys_to_virt(phys));
}

/* Release a PM-owned per-operation buffer and mark the binding empty so a
 * double release is a no-op. */
static void pm_xfer_release(xfer_buffer_owner_t* owner) {
    if (owner && owner->buffer.buffer_id != 0u) {
        (void)xfer_buffer_release_owned(owner);
        owner->buffer.buffer_id = 0u;
    }
}

int pm_lent_region_pin(uint32_t pm_context_id, uint32_t client_context, uint32_t buffer_id,
                       uint32_t flags, uint32_t off, uint32_t size, pm_lent_region_t* out) {
    uint32_t borrow_id = 0;
    xfer_buffer_cpu_window_t win;

    out->ptr = 0;
    out->phys_base = 0;
    out->pages = 0;
    if (xfer_buffer_check_lent(buffer_id, pm_context_id, client_context, flags, &borrow_id) !=
            WASMOS_ERR_NONE ||
        xfer_buffer_cpu_pin(buffer_id, borrow_id, pm_context_id, &win) != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    out->phys_base = win.phys_base;
    /* The pin holds every 4 KiB frame of the object (xfer_buffer_cpu_pin). */
    out->pages = ((uint64_t)win.size_bytes + 4095u) / 4096u;
    if ((win.rights & flags) != flags || (uint64_t)off + size > (uint64_t)win.size_bytes) {
        pfa_free_pages(out->phys_base, out->pages);
        out->pages = 0;
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    out->ptr = ptr_cast(uint8_t, phys_to_virt(win.phys_base)) + off;
    return WASMOS_ERR_NONE;
}

void pm_lent_region_unpin(pm_lent_region_t* region) {
    if (region->pages != 0u) {
        pfa_free_pages(region->phys_base, region->pages);
    }
    region->ptr = 0;
    region->pages = 0;
}

static void pm_slot_release_owned_blob(pm_app_state_t* slot) {
    uint8_t* owned = 0;

    if (!slot) {
        return;
    }
    owned = slot->owned_blob_storage;
    if (slot->owned_blob_storage_phys != 0 && slot->owned_blob_storage_pages != 0) {
        pfa_free_pages(slot->owned_blob_storage_phys, (uint64_t)slot->owned_blob_storage_pages);
    }
    if (slot->blob == owned) {
        slot->blob = 0;
    }
    slot->owned_blob_storage = 0;
    slot->owned_blob_storage_phys = 0;
    slot->owned_blob_storage_pages = 0;
}

/* Frees the package pages of every library record in `libs`, then the list. */
static void pm_link_libs_release(list_t* libs) {
    list_iter_t it;
    for (pm_link_lib_t* lib = (pm_link_lib_t*)list_first(libs, &it); lib;
         lib = (pm_link_lib_t*)list_next(&it)) {
        if (lib->data_phys != 0u && lib->data_pages != 0u) {
            pfa_free_pages(lib->data_phys, (uint64_t)lib->data_pages);
        }
    }
    list_destroy(libs);
}

/* The record of load-order place `index`, or NULL. */
static pm_link_lib_t* pm_link_lib_at(list_t* libs, uint32_t index) {
    list_iter_t it;
    for (pm_link_lib_t* lib = (pm_link_lib_t*)list_first(libs, &it); lib;
         lib = (pm_link_lib_t*)list_next(&it)) {
        if (lib->index == index) {
            return lib;
        }
    }
    return 0;
}

static uint32_t pm_link_lib_count(list_t* libs) {
    list_iter_t it;
    uint32_t n = 0;
    for (void* lib = list_first(libs, &it); lib; lib = list_next(&it)) {
        ++n;
    }
    return n;
}

/* The libraries of `libs` in load order as wasmos_app takes them, in an array
 * the caller frees with kmem_free; NULL with *out_count 0 for none, or NULL
 * with *out_count non-zero when the array cannot be allocated. The entries
 * borrow the records' bytes. */
static wasmos_app_library_t* pm_link_libs_array(list_t* libs, uint32_t* out_count) {
    uint32_t n = pm_link_lib_count(libs);
    *out_count = n;
    if (n == 0u) {
        return 0;
    }
    wasmos_app_library_t* out = (wasmos_app_library_t*)kmem_alloc(sizeof(*out) * n);
    if (!out) {
        return 0;
    }
    for (uint32_t i = 0; i < n; ++i) {
        pm_link_lib_t* lib = pm_link_lib_at(libs, i);
        if (!lib) {
            kmem_free(out);
            return 0;
        }
        out[i].blob = lib->data;
        out[i].blob_size = lib->size;
        out[i].soname = (const uint8_t*)lib->soname;
        out[i].soname_len = lib->soname_len;
        out[i].trust = lib->trust;
    }
    return out;
}

static void pm_slot_reset(pm_app_state_t* slot) {
    if (!slot) {
        return;
    }
    pm_slot_release_owned_blob(slot);
    pm_link_libs_release(&slot->libs);
    slot->in_use = 0;
    slot->pid = 0;
    slot->flags = 0;
    slot->blob = 0;
    slot->blob_size = 0;
    slot->started = 0;
    slot->trust = WASMOS_APP_TRUST_INVALID;
    slot->entry_argc = 0;
    slot->entry_arg0 = 0;
    slot->entry_arg1 = 0;
    slot->entry_arg2 = 0;
    slot->entry_arg3 = 0;
    slot->requested_tty = 0;
    slot->spawn_cli_args_len = 0;
    memset(slot->spawn_cli_args, 0, sizeof(slot->spawn_cli_args));
    memset(slot->name, 0, sizeof(slot->name));
}

static int pm_slot_alloc_owned_blob(pm_app_state_t* slot, const uint8_t* blob, uint32_t blob_size) {
    const uint64_t page_size = 4096u;
    uint64_t pages = 0;
    uint64_t phys = 0;
    uint8_t* dst = 0;

    if (!slot || !blob || blob_size == 0) {
        return PM_SPAWN_INTERNAL_ERR_BAD_ARGS;
    }

    pages = ((uint64_t)blob_size + (page_size - 1u)) / page_size;
    phys = pfa_alloc_pages(pages);
    if (phys == 0) {
        /* Says WHAT was asked for, not only that it failed: a genuine shortage
         * and a request for a nonsensical size both surface here as ALLOC, and
         * they are fixed at opposite ends of the system. */
        klog_printf("[pm] blob alloc failed: %llu page(s) for %u bytes\n",
                    (unsigned long long)pages,
                    (unsigned)blob_size);
        return PM_SPAWN_INTERNAL_ERR_ALLOC;
    }
    dst = ptr_cast(uint8_t, phys_to_virt(phys));
    for (uint32_t i = 0; i < blob_size; ++i) {
        dst[i] = blob[i];
    }

    slot->owned_blob_storage = dst;
    slot->owned_blob_storage_phys = phys;
    slot->owned_blob_storage_pages = (uint32_t)pages;
    slot->blob = dst;
    slot->blob_size = blob_size;
    return 0;
}

static const boot_module_t* pm_module_at(uint32_t index) {
    const boot_info_t* info = g_pm.boot_info;
    if (!info || !(info->flags & BOOT_INFO_FLAG_MODULES_PRESENT)) {
        return 0;
    }
    if (!info->modules || info->module_entry_size < sizeof(boot_module_t)) {
        return 0;
    }
    if (index >= info->module_count) {
        return 0;
    }
    const uint8_t* mods = (const uint8_t*)info->modules;
    return (const boot_module_t*)(mods + index * info->module_entry_size);
}

/* Index into the boot module table of the WASMOS-APP whose embedded name matches
 * `name` exactly, or 0xFFFFFFFF when there is none — which is the sentinel
 * g_pm.init_module_index carries and every caller tests against, NOT an index.
 *
 * Linear over every module, re-parsing each header on every call; only used at
 * init and on module-index spawns, so that cost is not on a hot path.  Modules
 * that are not WASMOS-APPs, are empty, or fail to parse are skipped rather than
 * ending the search, and a name longer than 63 bytes never matches (it does not
 * fit the comparison buffer). */
uint32_t pm_find_module_index_by_name(const char* name) {
    const boot_info_t* info = g_pm.boot_info;
    if (!info || !name || !(info->flags & BOOT_INFO_FLAG_MODULES_PRESENT)) {
        return 0xFFFFFFFFu;
    }

    for (uint32_t i = 0; i < info->module_count; ++i) {
        const boot_module_t* mod = pm_module_at(i);
        if (!mod || mod->type != BOOT_MODULE_TYPE_WASMOS_APP || mod->base == 0 || mod->size == 0 ||
            mod->size > 0xFFFFFFFFULL) {
            continue;
        }
        wasmos_app_desc_t desc;
        if (wasmos_app_parse(ptr_cast(uint8_t, mod->base), (uint32_t)mod->size, &desc) != 0) {
            continue;
        }
        char temp[64];
        if (str_copy_bytes(temp, sizeof(temp), desc.name, desc.name_len) != 0) {
            continue;
        }
        if (strcmp(temp, name) == 0) {
            return i;
        }
    }
    return 0xFFFFFFFFu;
}

/* Guards the g_pm.apps list against the reap path, which releases an ended
 * process's slot from whichever CPU and context reaps it (pm_app_release_pid):
 * the list's structure (a walk against PM's list_alloc) and the claim of a slot
 * for release. Never held across wasmos_app_stop or a reap -- PM reaps its own
 * children, and the reap takes this lock. */
static ksync_spinlock_t g_pm_apps_lock;

static pm_app_state_t* pm_find_app_slot(void) {
    pm_app_state_t* found = 0;
    list_iter_t it;
    ksync_spinlock_lock(&g_pm_apps_lock);
    pm_app_state_t* slot = (pm_app_state_t*)list_first(&g_pm.apps, &it);
    while (slot) {
        if (!slot->in_use) {
            found = slot;
            break;
        }
        slot = (pm_app_state_t*)list_next(&it);
    }
    if (!found) {
        found = (pm_app_state_t*)list_alloc(&g_pm.apps);
    }
    ksync_spinlock_unlock(&g_pm_apps_lock);
    return found;
}

/* Tear down the app in `slot` if it still belongs to `pid`: stop its runtime
 * instance and reset the slot, which frees the image PM copied for it. The
 * claim -- clearing the slot's pid under g_pm_apps_lock -- makes exactly one
 * caller do it when the child's own exit path and the reap both try; the other
 * finds the pid gone and returns. */
static void pm_app_release_slot(pm_app_state_t* slot, uint32_t pid) {
    uint8_t claimed = 0;
    ksync_spinlock_lock(&g_pm_apps_lock);
    if (slot->in_use && slot->pid == pid) {
        slot->pid = 0;
        claimed = 1;
    }
    ksync_spinlock_unlock(&g_pm_apps_lock);
    if (!claimed) {
        return;
    }
    wasmos_app_stop(&slot->app);
    ksync_spinlock_lock(&g_pm_apps_lock);
    pm_slot_reset(slot);
    ksync_spinlock_unlock(&g_pm_apps_lock);
}

void pm_app_release_pid(uint32_t pid) {
    pm_app_state_t* found = 0;
    list_iter_t it;
    if (pid == 0) {
        return;
    }
    ksync_spinlock_lock(&g_pm_apps_lock);
    pm_app_state_t* slot = (pm_app_state_t*)list_first(&g_pm.apps, &it);
    while (slot) {
        if (slot->in_use && slot->pid == pid) {
            found = slot;
            break;
        }
        slot = (pm_app_state_t*)list_next(&it);
    }
    ksync_spinlock_unlock(&g_pm_apps_lock);
    if (found) {
        pm_app_release_slot(found, pid);
    }
}

uint64_t pm_app_image_bytes(uint32_t pid) {
    uint64_t bytes = 0;
    list_iter_t it;
    if (pid == 0) {
        return 0;
    }
    ksync_spinlock_lock(&g_pm_apps_lock);
    pm_app_state_t* slot = (pm_app_state_t*)list_first(&g_pm.apps, &it);
    while (slot) {
        if (slot->in_use && slot->pid == pid) {
            bytes = (uint64_t)slot->owned_blob_storage_pages * 4096u;
            break;
        }
        slot = (pm_app_state_t*)list_next(&it);
    }
    ksync_spinlock_unlock(&g_pm_apps_lock);
    return bytes;
}

/* Startup values reach the child through the spawn-info contract (see
 * wasmos_spawn_info.h and the buffer pm_app_entry builds), and service endpoints
 * through svc_lookup -- not through entry arguments.  Guest entry points
 * therefore take no arguments and argc is 0; the entry_arg* slots remain only
 * as the zero-filled storage the manifest still carries. */
static void pm_clear_entry_args(pm_app_state_t* slot) {
    slot->entry_argc = 0;
    slot->entry_arg0 = 0;
    slot->entry_arg1 = 0;
    slot->entry_arg2 = 0;
    slot->entry_arg3 = 0;
}

static process_run_result_t pm_app_entry(process_t* process, void* arg) {
    pm_app_state_t* state = (pm_app_state_t*)arg;

    if (!process || !state) {
        return PROCESS_RUN_IDLE;
    }

#if defined(WASMOS_ENABLE_PREEMPT_GUARD)
    preempt_disable();
#endif

    if (!state->started) {
        wasmos_app_desc_t desc;
        if (wasmos_app_parse(state->blob, state->blob_size, &desc) != 0) {
            klog_write("[pm] app parse failed\n");
            process_set_exit(
                process, WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE, PROC_EXIT_REASON_START_FAILED);
            pm_app_release_slot(state, process->pid);
#if defined(WASMOS_ENABLE_PREEMPT_GUARD)
            preempt_enable();
#endif
            return PROCESS_RUN_EXITED;
        }
        state->flags = desc.flags;
        /* Build the spawn-info contract buffer (child-owned): a
         * wasmos_spawn_info_t header immediately followed by the args blob. The
         * child retrieves its buffer_id via the wasmos_spawn_info_buffer()
         * hostcall (WASM) or api->spawn_info() (native) and reads proc.endpoint,
         * its controlling TTY, boot-module info, and argv from it. The buffer is
         * owned by the child context, so child exit reclaims it via
         * xfer_buffer_drop_context. */

        xfer_buffer_owner_t si_xfer = {0};
        uint32_t args_len = state->spawn_cli_args_len;
        uint32_t need = (uint32_t)sizeof(wasmos_spawn_info_t) + args_len + 1u;
        uint64_t si_phys = 0;
        uint8_t* si_buf = 0;
        wasmos_spawn_info_t* si = 0;
        uint8_t* args_dst = 0;
        int32_t si_rc =
            xfer_buffer_acquire(BUFFER_KIND_TRANSFER, process->context_id, need, &si_xfer);
        if (si_rc == WASMOS_ERR_NONE) {
            si_phys = xfer_buffer_object_phys(&si_xfer.buffer);
            if (si_phys == 0u) {
                si_rc = WASMOS_NOMEM;
            }
        }
        if (si_rc != WASMOS_ERR_NONE) {
            klog_write("[pm] spawn info alloc failed\n");
            process_set_exit(process, si_rc, PROC_EXIT_REASON_START_FAILED);
            pm_app_release_slot(state, process->pid);
#if defined(WASMOS_ENABLE_PREEMPT_GUARD)
            preempt_enable();
#endif
            return PROCESS_RUN_EXITED;
        }
        si_buf = ptr_cast(uint8_t, phys_to_virt(si_phys));
        si = (wasmos_spawn_info_t*)si_buf;
        si->magic = WASMOS_SPAWN_INFO_MAGIC;
        si->version = WASMOS_SPAWN_INFO_VERSION;
        si->header_size = (uint32_t)sizeof(wasmos_spawn_info_t);
        si->proc_endpoint = g_pm.proc_endpoint;
        if ((desc.flags & WASMOS_APP_FLAG_WANTS_TTY) == 0u) {
            si->tty = 0u;
        } else if (state->requested_tty != 0u) {
            si->tty = state->requested_tty - 1u;
        } else {
            si->tty = pm_alloc_cli_tty();
        }
        /* A wants_tty child owns its allocated slot.  Any other child keeps the
         * slot it inherited from the requester at spawn (process.c), so an app
         * run from a shell lands on that shell's slot and a service started by
         * init stays kernel log. */
        if ((desc.flags & WASMOS_APP_FLAG_WANTS_TTY) != 0u) {
            process->ctty = si->tty;
        }
        si->module_count = g_pm.module_count;
        si->module_index = g_pm.init_module_index;
        si->args_off = (uint32_t)sizeof(wasmos_spawn_info_t);
        si->args_len = args_len;
        args_dst = si_buf + sizeof(wasmos_spawn_info_t);
        for (uint32_t i = 0; i < args_len; ++i) {
            args_dst[i] = (uint8_t)state->spawn_cli_args[i];
        }
        args_dst[args_len] = '\0';
        process->spawn_info_buffer_id = si_xfer.buffer.buffer_id;

        /* Zeros: the child pulls everything from its spawn-info buffer.  See
         * pm_apply_entry_bindings. */
        uint32_t init_args[4] = {0u, 0u, 0u, 0u};

#if defined(WASMOS_ENABLE_PREEMPT_GUARD)
        /* Drain pdc to 0 before any long-running module start (native driver
         * initialisation, WARP JIT compilation, AOT loading).  Either path can
         * take seconds; holding pdc=1 through it accumulates watchdog stall ticks
         * until the 512-tick threshold fires.  The paired preempt_enable() at
         * every exit path becomes a safe no-op when pdc is already 0. */
        while (preempt_disable_depth() > 0)
            preempt_enable();
        process_clear_resched();
#endif

        uint32_t lib_count = 0;
        wasmos_app_library_t* libs = pm_link_libs_array(&state->libs, &lib_count);
        int start_rc = (lib_count != 0u && !libs) ? WASMOS_NOMEM
                                                  : wasmos_app_start(&state->app,
                                                                     &desc,
                                                                     process->context_id,
                                                                     state->requester_cap_mask,
                                                                     state->trust,
                                                                     init_args,
                                                                     state->entry_argc,
                                                                     libs,
                                                                     lib_count);
        kmem_free(libs);
        if (start_rc != 0) {
            klog_write("[pm] app start failed\n");
            /* The failure's packed code (wasmos_app_start) is the exit status
             * its spawner reads. */
            process_set_exit(process, start_rc, PROC_EXIT_REASON_START_FAILED);
            pm_app_release_slot(state, process->pid);
#if defined(WASMOS_ENABLE_PREEMPT_GUARD)
            preempt_enable();
#endif
            return PROCESS_RUN_EXITED;
        }
        state->started = 1;
    }

    /* An entry that returns (rather than calling proc_exit) ends the process
     * with what it returned: a driver whose initialize() fails returns that
     * failure's packed code, and is not mistaken for one that ended cleanly
     * (device-manager reads exit 0 before READY as "declined", #556). */
    int32_t entry_status = 0;
    int entry_rc = wasmos_app_call_entry(&state->app, &entry_status);
    if (entry_rc != 0) {
        klog_printf("[pm] app entry failed\n[pm] app entry rc=0x%016llX\n",
                    (unsigned long long)((int64_t)entry_rc));
        /* The failure's packed app_entry code is the exit status its spawner
         * reads: a trap ends the process TRAPPED, any other failure (no entry
         * export, a start that could not run) means the entry never ran. */
        process_set_exit(process,
                         entry_rc,
                         entry_rc == WASMOS_ERR_APP_ENTRY_TRAPPED ? PROC_EXIT_REASON_TRAPPED
                                                                  : PROC_EXIT_REASON_START_FAILED);
    } else {
        process_set_exit_status(process, entry_status);
    }

    pm_app_release_slot(state, process->pid);
#if defined(WASMOS_ENABLE_PREEMPT_GUARD)
    preempt_enable();
#endif
    return PROCESS_RUN_EXITED;
}

/* Marks a process this manager just created, still parked, as started from a
 * package image (see pm_requester_cap_mask). */
static void pm_mark_from_image(uint32_t pid) {
    process_t* created = process_get(pid);
    if (created) {
        created->from_image = 1;
    }
}

/* What the process asking for a spawn holds. Each spawn handler captures it on
 * entry, before any filesystem read, and the child's manifest capabilities are
 * decided against that value (capability_manifest_name_check) when the spawn
 * admits the package, before any child exists, and again when the child starts,
 * by which time the requester may have exited.
 *
 * A process this manager created from an image (process_t.from_image, set at
 * creation and kept until the slot is reused) holds what its manifest was
 * granted while it runs, and nothing once it is exiting, a zombie or reaped.
 * Any other live process is the kernel's own -- pid 0, the init process that
 * spawns the supervisor, a self-test -- and holds every capability, as context
 * 0 does. The creation mark, not the runtime tag, is the test, because only
 * this manager sets it while a subsystem broker could register a tag of its
 * choosing. A requester without a process holds nothing. */
static uint32_t pm_requester_cap_mask(uint32_t parent_pid) {
    if (parent_pid == 0u) {
        return capability_mask_of(IPC_CONTEXT_KERNEL);
    }
    process_t* requester = process_get(parent_pid);
    if (!requester) {
        return 0u;
    }
    if (!requester->from_image) {
        return capability_mask_of(IPC_CONTEXT_KERNEL);
    }
    if (__atomic_load_n(&requester->exiting, __ATOMIC_ACQUIRE) != 0u ||
        requester->context_id == IPC_CONTEXT_KERNEL) {
        return 0u;
    }
    return capability_mask_of(requester->context_id);
}

/* The process manager's pid, the origin of the cause-chain frames it
 * produces; 0 if it cannot be found. */
static uint32_t pm_origin(uint32_t pm_context_id) {
    process_t* pm = process_find_by_context(pm_context_id);
    return pm ? pm->pid : 0u;
}

void pm_log_capability_refusal(const uint8_t* name, uint32_t name_len, const uint8_t* image,
                               uint32_t image_len, int check) {
    char cap[32] = "?";
    char img[64] = "?";
    (void)str_copy_bytes(cap, sizeof(cap), name, name_len);
    (void)str_copy_bytes(img, sizeof(img), image, image_len);
    klog_printf(
        "[pm] refused %s to %s: %s\n",
        cap,
        img,
        check == CAPABILITY_GRANT_UNKNOWN    ? "it names no capability"
        : check == CAPABILITY_GRANT_UNSIGNED ? "the image is not signed with this build's key"
        : check == CAPABILITY_GRANT_SYSTEM_ONLY
            ? "only the system key grants it, and the image is a publisher's"
        : check == CAPABILITY_GRANT_OVER_LIMIT ? "it is outside the limit the spawner set"
                                               : "the requester holds neither it nor spawn.grant");
}

/* Whether every capability `desc` declares can be granted to it, as admitted
 * with `trust`, at the request of a process holding `requester_cap_mask` --
 * the decision the start makes when it grants them (wasmos_capability_grant,
 * capability_manifest_name_check). Made before the child exists, so a spawn
 * that would only die at its start is refused in the reply instead of
 * answered with a pid. Logs the first refusal. */
static int pm_spawn_caps_grantable(const wasmos_app_desc_t* desc, uint32_t trust,
                                   uint32_t requester_cap_mask) {
    wasmos_app_cap_request_t refused;
    const int check = wasmos_app_caps_grant_check(desc, trust, requester_cap_mask, &refused);
    if (check != CAPABILITY_GRANT_OK) {
        pm_log_capability_refusal(
            refused.name, refused.name_len, desc->name, desc->name_len, check);
        return 0;
    }
    return 1;
}

/* Whether every capability `desc` declares lies within the limit a watched
 * spawn set (SPAWN_WATCH_FLAG_CAP_LIMIT; a request without the flag sets none).
 * Decided on the package as read, so a package replaced after its spawner
 * looked at it cannot start with more than the spawner allowed. Logs the first
 * refusal. */
static int pm_spawn_caps_within_limit(const wasmos_app_desc_t* desc,
                                      const wasmos_spawn_watch_desc_t* req) {
    if ((req->flags & SPAWN_WATCH_FLAG_CAP_LIMIT) == 0u) {
        return 1;
    }
    wasmos_app_cap_request_t refused;
    const int check = wasmos_app_caps_limit_check(desc, req->cap_limit, &refused);
    if (check != CAPABILITY_GRANT_OK) {
        pm_log_capability_refusal(
            refused.name, refused.name_len, desc->name, desc->name_len, check);
        return 0;
    }
    return 1;
}

/* Applies the resolved subsystem to the parked child `pid`: its runtime lock
 * and its two tags (process.h). `broker_runtime_tag` is the registered
 * runtime_tag of the broker that realised the child, or NULL for a package
 * spawned as itself; the child reports it as its runtime and the package's own
 * subsystem as its host. Returns 0, or -1 when the process refuses one of the
 * settings (an unknown pid). */
static int pm_apply_subsystem(uint32_t pid, const wasmos_app_subsystem_info_t* subsystem,
                              const char* broker_runtime_tag) {
    const char* runtime_tag = broker_runtime_tag ? broker_runtime_tag : subsystem->runtime_tag;
    if (process_set_runtime_lock_required(pid, subsystem->needs_runtime_lock) != 0 ||
        process_set_runtime_tag(pid, runtime_tag) != 0 ||
        process_set_host_tag(pid, subsystem->runtime_tag) != 0) {
        return -1;
    }
    return 0;
}

/* Builds a child from boot module `module_index`, parked. Returns 0 with
 * *out_pid set, a WASMOS_ERR_PROC_SPAWN_* code for a refusal or a failed step
 * of its own, or the WASMOS_ERR_PROCESS_* code of the kernel's process
 * creation (pm_spawn_error wraps that one under the caller's head). */
static int pm_spawn_module(uint32_t parent_pid, uint32_t requester_cap_mask, uint32_t module_index,
                           uint32_t* out_pid) {
    const boot_module_t* mod = pm_module_at(module_index);
    if (!mod || mod->type != BOOT_MODULE_TYPE_WASMOS_APP || mod->base == 0 || mod->size == 0 ||
        mod->size > 0xFFFFFFFFULL) {
        klog_write("[pm] spawn_module invalid module\n");
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }

    pm_app_state_t* slot = pm_find_app_slot();
    if (!slot) {
        klog_write("[pm] spawn_module no slot\n");
        return WASMOS_ERR_PROC_SPAWN_APP_SLOT_ALLOC;
    }
    pm_slot_reset(slot);

    wasmos_app_desc_t desc;
    wasmos_app_subsystem_info_t subsystem;
    uint8_t require_explicit_ready = 0;
    if (wasmos_app_parse(ptr_cast(uint8_t, mod->base), (uint32_t)mod->size, &desc) != 0) {
        klog_write("[pm] spawn_module parse failed\n");
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }
    /* Boot-module memory is immutable, so this decision holds for the start. */
    int admit_rc = wasmos_app_admit(&desc, &slot->trust);
    if (admit_rc != 0) {
        return admit_rc;
    }
    if (!pm_spawn_caps_grantable(&desc, slot->trust, requester_cap_mask)) {
        return WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE;
    }
    int32_t imports_rc = wasmos_app_check_imports(&desc);
    if (imports_rc != 0) {
        return imports_rc;
    }
    /* A boot module's NEEDED libraries are searched for nowhere: a link set is
     * collected only for a spawn read from the filesystem (doc 41, "Loading at
     * Spawn"). One that needs no library is a link set of one module and
     * starts as any. */
    dylink_module_t payload;
    if (dylink_module_parse(desc.wasm_bytes, desc.wasm_size, &payload) == 0 && payload.has_dylink &&
        payload.needed_count != 0u) {
        klog_write("[pm] spawn_module: a boot module loads no library\n");
        return WASMOS_ERR_DL_NOT_FOUND;
    }
    if (wasmos_app_resolve_subsystem(&desc, &subsystem) != 0) {
        klog_write("[pm] spawn_module subsystem resolve failed\n");
        return WASMOS_ERR_PROC_SPAWN_NO_RUNTIME;
    }

    int ready_rc = wasmos_app_requires_explicit_ready(&desc);
    if (ready_rc < 0) {
        klog_write("[pm] spawn_module ready policy failed\n");
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }
    require_explicit_ready = ready_rc ? 1u : 0u;

    if (str_copy_bytes(slot->name, sizeof(slot->name), desc.name, desc.name_len) != 0) {
        klog_write("[pm] spawn_module name copy failed\n");
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }

    slot->blob = ptr_cast(uint8_t, mod->base);
    slot->blob_size = (uint32_t)mod->size;
    slot->started = 0;
    slot->requester_cap_mask = requester_cap_mask;
    slot->in_use = 1;
    pm_clear_entry_args(slot);

    preempt_disable();
    int spawn_rc =
        require_explicit_ready
            ? process_spawn_as_ready_gated_parked(
                  parent_pid, slot->name, pm_app_entry, slot, out_pid)
            : process_spawn_as_parked(parent_pid, slot->name, pm_app_entry, slot, out_pid);
    if (spawn_rc != 0) {
        klog_printf("[pm] spawn_module process spawn failed: %s\n", slot->name);
        preempt_enable();
        pm_slot_reset(slot);
        return spawn_rc;
    }

    slot->pid = *out_pid;
    pm_mark_from_image(*out_pid);
    if (pm_apply_subsystem(*out_pid, &subsystem, 0) != 0) {
        klog_printf("[pm] spawn_module runtime flag failed: %s\n", slot->name);
        preempt_enable();
        pm_slot_reset(slot);
        return WASMOS_ERR_PROC_SPAWN_RUNTIME_SETUP;
    }
    /* Child is still parked (not enqueued): safe to set its scheduler band. */
    (void)process_set_main_prio(*out_pid, pm_sched_prio_for_flags(desc.flags));
    preempt_enable();
    /* Process is parked: caller must call process_unpark_pid() after all
     * post-spawn setup (capabilities, CWD, etc.) is complete. */
    return 0;
}

/* Installs caps as the child's spawn profile. Each memory-mapped window is
 * mapped into the kernel first (device_window_map), since the io_region_* host
 * calls reach it through that mapping; a window that cannot be mapped refuses
 * the spawn like any other grant the kernel cannot honour, and drops the
 * windows already mapped. The profile then owns each window reference until the
 * child is reaped (capability_set_spawn_profile). */
static int pm_apply_spawn_caps(uint32_t pid, const pm_spawn_caps_t* caps) {
    process_t* proc = 0;
    capability_region_t regions[WASMOS_REGION_LIMIT];
    if (!caps || !caps->valid) {
        return 0;
    }
    proc = process_get(pid);
    if (!proc || proc->context_id == 0 || caps->region_count > WASMOS_REGION_LIMIT) {
        return PM_SPAWN_INTERNAL_ERR_BAD_PROCESS;
    }
    for (uint32_t i = 0; i < caps->region_count; ++i) {
        regions[i].kind = caps->regions[i].kind;
        regions[i].length = caps->regions[i].length;
        regions[i].base = caps->regions[i].base;
        regions[i].kva = 0;
        if (caps->regions[i].kind == WASMOS_REGION_GRANT_MMIO &&
            device_window_map(caps->regions[i].base, caps->regions[i].length, &regions[i].kva) !=
                0) {
            capability_release_region_windows(regions, i);
            return PM_SPAWN_INTERNAL_ERR_CAPS_APPLY;
        }
    }
    if (capability_set_spawn_profile(proc->context_id,
                                     caps->cap_flags,
                                     caps->region_count,
                                     regions,
                                     caps->irq_count,
                                     caps->irqs,
                                     caps->dma_direction_flags,
                                     caps->dma_max_bytes,
                                     caps->dma_window_count,
                                     caps->dma_windows) != 0) {
        return PM_SPAWN_INTERNAL_ERR_CAPS_APPLY;
    }
    if ((caps->cap_flags & DEVMGR_CAP_PCI_FUNCTION) != 0 &&
        pci_function_attach(proc->context_id, caps->pci_function) != 0) {
        return PM_SPAWN_INTERNAL_ERR_CAPS_APPLY;
    }
    return 0;
}

/* requested_tty is the PROC_SPAWN_PATH_TTY encoding: 0 leaves the controlling tty
 * to pm_alloc_cli_tty's round-robin, non-zero pins it to (requested_tty - 1).
 * A pin past the fixed vt slots is a pseudo slot, which only its master may pin
 * to (pty_registry.h); it is refused for any other requester before anything is
 * allocated.
 *
 * Returns 0 with *out_pid set and the child parked, a WASMOS_ERR_PROC_SPAWN_*
 * code for a refusal or a failed step of its own, or the WASMOS_ERR_PROCESS_*
 * code of the kernel's process creation (pm_spawn_error wraps that one under
 * the caller's head). */
/* `libs`, when not NULL, holds the libraries of the image's link set
 * (pm_link_lib_t, collected by the path job): on success the slot takes them
 * over and *libs is left empty; on failure they stay the caller's.
 *
 * `require_verified` is a watched spawn's SPAWN_WATCH_FLAG_VERIFIED: the
 * package's trust, decided by the admission on the slot's own copy, must be
 * SYSTEM or PUBLISHER, else the spawn is refused
 * WASMOS_ERR_PROC_SPAWN_NOT_VERIFIED -- before an INVALID package's
 * UNTRUSTED, since the spawner's answer to both is to ask the user again.
 *
 * `broker_runtime_tag`, when not NULL, is the registered runtime_tag of the
 * broker whose plan named this package as the host executor
 * (pm_path_job_t.broker_runtime_tag): the child reports it as its runtime and
 * the package's subsystem as its host (pm_apply_subsystem). */
static int pm_spawn_from_buffer(uint32_t parent_pid, uint32_t requester_cap_mask,
                                const uint8_t* blob, uint32_t blob_size, const char* spawn_cli_args,
                                uint32_t spawn_cli_args_len, uint32_t requested_tty, list_t* libs,
                                int require_verified, const char* broker_runtime_tag,
                                uint32_t* out_pid) {
    if (!blob || blob_size == 0 || !out_pid) {
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }
    if (requested_tty != 0u) {
        process_t* requester = parent_pid != 0u ? process_get(parent_pid) : 0;
        uint32_t requester_context = requester ? requester->context_id : 0u;
        if (!pty_registry_may_pin(requested_tty - 1u, requester_context)) {
            klog_printf("[pm] spawn refused: pid %u may not pin to slot %u\n",
                        (unsigned)parent_pid,
                        (unsigned)(requested_tty - 1u));
            return WASMOS_ERR_PROC_SPAWN_TTY_NOT_OWNED;
        }
    }
    pm_app_state_t* slot = pm_find_app_slot();
    if (!slot) {
        /* No idle slot and the kmem-backed apps list could not grow. Slots are
         * reused only once their app's process is reaped, so a list that keeps
         * growing means processes are being kept alive. */
        klog_write("[pm] app slot alloc failed; spawn refused\n");
        return WASMOS_ERR_PROC_SPAWN_APP_SLOT_ALLOC;
    }
    pm_slot_reset(slot);

    wasmos_app_desc_t desc;
    wasmos_app_subsystem_info_t subsystem;
    uint8_t require_explicit_ready = 0;
    if (wasmos_app_parse(blob, blob_size, &desc) != 0) {
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }
    if (wasmos_app_resolve_subsystem(&desc, &subsystem) != 0) {
        return WASMOS_ERR_PROC_SPAWN_NO_RUNTIME;
    }
    if ((desc.flags & (WASMOS_APP_FLAG_APP | WASMOS_APP_FLAG_SERVICE | WASMOS_APP_FLAG_DRIVER)) ==
        0) {
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }

    int ready_rc = wasmos_app_requires_explicit_ready(&desc);
    if (ready_rc < 0) {
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }
    require_explicit_ready = ready_rc ? 1u : 0u;

    if (str_copy_bytes(slot->name, sizeof(slot->name), desc.name, desc.name_len) != 0) {
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }
    if (pm_slot_alloc_owned_blob(slot, blob, blob_size) != 0) {
        klog_write("[pm] blob storage alloc failed\n");
        return WASMOS_ERR_PROC_SPAWN_PACKAGE_STORAGE;
    }
    /* Admitted on the slot's own copy, the bytes that will start, so nothing can
     * change them between this decision and the start that uses it. */
    wasmos_app_desc_t owned;
    if (wasmos_app_parse(slot->blob, slot->blob_size, &owned) != 0) {
        pm_slot_reset(slot);
        return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    }
    const int admit_rc = wasmos_app_admit(&owned, &slot->trust);
    if (require_verified && slot->trust != WASMOS_APP_TRUST_SYSTEM &&
        slot->trust != WASMOS_APP_TRUST_PUBLISHER) {
        klog_printf("[pm] spawn refused: %s was shown verified and is not (trust %u)\n",
                    slot->name,
                    (unsigned)slot->trust);
        pm_slot_reset(slot);
        return WASMOS_ERR_PROC_SPAWN_NOT_VERIFIED;
    }
    if (admit_rc != 0) {
        pm_slot_reset(slot);
        return admit_rc;
    }
    if (!pm_spawn_caps_grantable(&owned, slot->trust, requester_cap_mask)) {
        pm_slot_reset(slot);
        return WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE;
    }
    int32_t imports_rc = wasmos_app_check_imports(&owned);
    dylink_module_t payload;
    if (imports_rc == 0 && dylink_module_parse(owned.wasm_bytes, owned.wasm_size, &payload) == 0 &&
        payload.has_dylink) {
        uint32_t lib_count = 0;
        wasmos_app_library_t* lib_array = libs ? pm_link_libs_array(libs, &lib_count) : 0;
        imports_rc = (lib_count != 0u && !lib_array)
                         ? WASMOS_ERR_PROC_SPAWN_PACKAGE_STORAGE
                         : wasmos_app_check_link_set(&owned, lib_array, lib_count);
        kmem_free(lib_array);
    }
    if (imports_rc != 0) {
        pm_slot_reset(slot);
        return imports_rc;
    }
    if (libs) {
        slot->libs = *libs;
        memset(libs, 0, sizeof(*libs));
    }

    slot->started = 0;
    slot->requester_cap_mask = requester_cap_mask;
    slot->in_use = 1;
    slot->requested_tty = requested_tty;
    slot->spawn_cli_args_len = 0;
    if (spawn_cli_args && spawn_cli_args_len > 0u) {
        if (spawn_cli_args_len >= sizeof(slot->spawn_cli_args)) {
            pm_slot_reset(slot);
            return WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG;
        }
        for (uint32_t i = 0; i < spawn_cli_args_len; ++i) {
            slot->spawn_cli_args[i] = spawn_cli_args[i];
        }
        slot->spawn_cli_args[spawn_cli_args_len] = '\0';
        slot->spawn_cli_args_len = spawn_cli_args_len;
    }
    pm_clear_entry_args(slot);

    int spawn_rc =
        require_explicit_ready
            ? process_spawn_as_ready_gated_parked(
                  parent_pid, slot->name, pm_app_entry, slot, out_pid)
            : process_spawn_as_parked(parent_pid, slot->name, pm_app_entry, slot, out_pid);
    if (spawn_rc != 0) {
        pm_slot_reset(slot);
        return spawn_rc;
    }
    slot->pid = *out_pid;
    pm_mark_from_image(*out_pid);
    if (pm_apply_subsystem(*out_pid, &subsystem, broker_runtime_tag) != 0) {
        pm_slot_reset(slot);
        return WASMOS_ERR_PROC_SPAWN_RUNTIME_SETUP;
    }
    /* Child is still parked (not enqueued): safe to set its scheduler band. */
    (void)process_set_main_prio(*out_pid, pm_sched_prio_for_flags(desc.flags));
    /* Process is parked: caller must call process_unpark_pid() after all
     * post-spawn setup (capabilities, CWD, etc.) is complete. */
    return 0;
}

/* How long one step of a path read (STAT, OPEN, or one READ) may take before the
 * PM gives up on the read and fails its request.
 *
 * Generous: a cold read through a filesystem driver, a partition proxy and a
 * disk backend, on a machine still bringing itself up. It is a DEADLINE, not a
 * latency budget -- reaching it means the answer is never coming. The run loop
 * notices it within one poll interval (WASMOS_PM_POLL_INTERVAL_MS). */
#define PM_FS_REPLY_TIMEOUT_MS 15000u

static int pm_recv_reply_matching(uint32_t source_context_id, uint32_t source_endpoint,
                                  uint32_t request_id, uint32_t expected_source,
                                  ipc_message_t* out_msg) {
    ipc_message_t msg;

    for (;;) {
        int rc = ipc_recv_blocking_for(source_context_id, source_endpoint, &msg);
        if (rc == IPC_EMPTY) {
            continue;
        }
        if (rc != IPC_OK) {
            return PM_SPAWN_INTERNAL_ERR_RECV;
        }
        if (msg.request_id != request_id || msg.source != expected_source) {
            continue;
        }
        if (out_msg) {
            *out_msg = msg;
        }
        return 0;
    }
}

static int pm_exec_tail_write(uint8_t* buffer, uint32_t buffer_size, uint32_t* io_offset,
                              const void* src, uint32_t len, uint32_t* out_offset, int append_nul) {
    uint32_t offset = 0u;
    const uint8_t* src_bytes = (const uint8_t*)src;

    if (!buffer || !io_offset || (!src && len != 0u)) {
        return PM_SPAWN_INTERNAL_ERR_BAD_ARGS;
    }
    offset = *io_offset;
    if (len > 0u) {
        if (offset >= buffer_size || len > (buffer_size - offset)) {
            return PM_SPAWN_INTERNAL_ERR_BOUNDS;
        }
        for (uint32_t i = 0; i < len; ++i) {
            buffer[offset + i] = src_bytes[i];
        }
        if (out_offset) {
            *out_offset = offset;
        }
        offset += len;
    } else if (out_offset) {
        *out_offset = 0u;
    }
    if (append_nul) {
        if (offset >= buffer_size) {
            return PM_SPAWN_INTERNAL_ERR_BOUNDS;
        }
        buffer[offset++] = '\0';
    }
    *io_offset = offset;
    return 0;
}

static int pm_request_broker_spawn_plan(uint32_t pm_context_id, const xfer_buffer_owner_t* pmbuf,
                                        const wasmos_exec_handler_registry_entry_t* handler,
                                        const char* path, uint32_t path_len, const char* cli_args,
                                        uint32_t args_len, uint32_t spawn_flags, uint32_t blob_size,
                                        wasmos_exec_broker_plan_t* out_plan) {
    uint32_t broker_context_id = 0u;
    uint8_t* pm_fs_buf = 0;
    uint32_t pm_fs_buf_size = 0u;
    uint32_t request_offset = 0u;
    uint32_t request_size = sizeof(wasmos_broker_spawn_plan_request_t);
    uint32_t tail_offset = 0u;
    uint32_t handler_name_offset = 0u;
    uint32_t path_offset = 0u;
    uint32_t args_offset = 0u;
    uint32_t request_id = 0u;
    int broker_has_borrow = 0;
    xfer_buffer_borrow_t broker_borrow = {0};
    ipc_message_t req;
    ipc_message_t reply;
    wasmos_broker_spawn_plan_request_t request;
    const uint8_t* broker_fs_buf = 0;

    if (!handler || !path || path_len == 0u || !out_plan) {
        return WASMOS_ERR_PROC_SPAWN_BROKER_PLAN;
    }
    if (g_pm.broker_reply_endpoint == IPC_ENDPOINT_NONE ||
        handler->broker_endpoint == IPC_ENDPOINT_NONE ||
        ipc_endpoint_owner(handler->broker_endpoint, &broker_context_id) != IPC_OK ||
        broker_context_id == 0u) {
        return WASMOS_ERR_PROC_SPAWN_BROKER_IPC;
    }
    pm_fs_buf = pm_xfer_owner_ptr(pmbuf);
    pm_fs_buf_size = xfer_buffer_size(BUFFER_KIND_TRANSFER);
    if (!pm_fs_buf || blob_size > pm_fs_buf_size || request_size > (pm_fs_buf_size - blob_size)) {
        return WASMOS_ERR_PROC_SPAWN_BROKER_PLAN;
    }

    request_offset = blob_size;
    tail_offset = request_offset + request_size;
    if (pm_exec_tail_write(pm_fs_buf,
                           pm_fs_buf_size,
                           &tail_offset,
                           handler->handler_name,
                           (uint32_t)strlen(handler->handler_name),
                           &handler_name_offset,
                           1) != 0 ||
        pm_exec_tail_write(
            pm_fs_buf, pm_fs_buf_size, &tail_offset, path, path_len, &path_offset, 1) != 0 ||
        pm_exec_tail_write(pm_fs_buf,
                           pm_fs_buf_size,
                           &tail_offset,
                           cli_args,
                           args_len,
                           &args_offset,
                           args_len > 0u ? 1 : 0) != 0) {
        return WASMOS_ERR_PROC_SPAWN_BROKER_PLAN;
    }

    memset(&request, 0, sizeof(request));
    request.version = WASMOS_BROKER_SPAWN_PLAN_VERSION;
    request.spawn_flags = spawn_flags;
    request.blob_offset = 0u;
    request.blob_size = blob_size;
    request.path_offset = path_offset;
    request.path_len = path_len;
    request.args_offset = args_offset;
    request.args_len = args_len;
    request.handler_name_offset = handler_name_offset;
    request.handler_name_len = (uint32_t)strlen(handler->handler_name);
    memcpy(request.request_tag, handler->request_tag, sizeof(request.request_tag));
    memcpy(request.runtime_tag, handler->runtime_tag, sizeof(request.runtime_tag));
    memcpy(request.broker_name, handler->broker_name, sizeof(request.broker_name));
    memcpy(pm_fs_buf + request_offset, &request, sizeof(request));
    /* Object-model broker contract: PM defines the buffer's lifecycle (it is
     * the consumer of the plan and the only side that can know when the buffer
     * is free), so PM owns it and lends the broker one R|W borrow: READ for the
     * request payload PM staged, WRITE for the plan the broker returns into the
     * same buffer. buffer_id is carried in arg2 so the broker can resolve it.
     * PM revokes the borrow once it has read the plan. */
    if (xfer_buffer_borrow(
            pmbuf, broker_context_id, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &broker_borrow) !=
        WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_SPAWN_BROKER_IPC;
    }
    broker_has_borrow = 1;

    request_id = g_pm.fs_request_id++;
    req.type = PROC_BROKER_IPC_SPAWN_PLAN_REQ;
    req.source = g_pm.broker_reply_endpoint;
    req.destination = handler->broker_endpoint;
    req.request_id = request_id;
    req.arg0 = request_offset;
    req.arg1 = tail_offset - request_offset;
    req.arg2 = pmbuf->buffer.buffer_id;
    req.arg3 = 0u;
    if (ipc_send_from(pm_context_id, handler->broker_endpoint, &req) != IPC_OK) {
        klog_write("[dbg-pm-broker] send failed\n");
        goto broker_ipc_fail;
    }
    if (pm_recv_reply_matching(pm_context_id,
                               g_pm.broker_reply_endpoint,
                               request_id,
                               handler->broker_endpoint,
                               &reply) != 0) {
        klog_write("[dbg-pm-broker] recv failed\n");
        goto broker_ipc_fail;
    }
    if (reply.type != PROC_BROKER_IPC_SPAWN_PLAN_RESP) {
        klog_printf(
            "[dbg-pm-broker] unexpected reply type=0x%016llX arg0=0x%016llX arg1=0x%016llX\n",
            (unsigned long long)(reply.type),
            (unsigned long long)(reply.arg0),
            (unsigned long long)(reply.arg1));
    }
    if (reply.type != PROC_BROKER_IPC_SPAWN_PLAN_RESP || reply.arg1 == 0u ||
        reply.arg0 >= pm_fs_buf_size || reply.arg1 > (pm_fs_buf_size - reply.arg0)) {
        klog_write("[dbg-pm-broker] reply envelope invalid\n");
        goto broker_plan_fail;
    }
    /* The broker wrote its plan into PM's owned buffer (reply.arg0 = offset,
     * reply.arg1 = size); PM reads it back out of the buffer it owns. */
    broker_fs_buf = (const uint8_t*)pm_xfer_owner_ptr(pmbuf);
    if (!broker_fs_buf || wasmos_exec_broker_plan_validate(
                              broker_fs_buf + reply.arg0, reply.arg1, handler, out_plan) != 0) {
        klog_write("[dbg-pm-broker] plan validate failed\n");
        goto broker_plan_fail;
    }

    if (broker_has_borrow) {
        (void)xfer_buffer_unborrow(&broker_borrow);
    }
    return 0;

broker_ipc_fail:
    if (broker_has_borrow) {
        (void)xfer_buffer_unborrow(&broker_borrow);
    }
    return WASMOS_ERR_PROC_SPAWN_BROKER_IPC;

broker_plan_fail:
    if (broker_has_borrow) {
        (void)xfer_buffer_unborrow(&broker_borrow);
    }
    return WASMOS_ERR_PROC_SPAWN_BROKER_PLAN;
}

/* Names fs-manager, as g_pm.fs_endpoint and its owner now name it, to both
 * send gates; a different one than their requests went to frees their places
 * (pm_fs_send_gate_peer). */
static void pm_fs_gates_peer(void) {
    uint32_t fs_endpoint = pm_atomic_load_u32(&g_pm.fs_endpoint);
    uint32_t fs_context = 0;

    if (fs_endpoint == IPC_ENDPOINT_NONE ||
        ipc_endpoint_owner(fs_endpoint, &fs_context) != IPC_OK) {
        fs_context = 0;
    }
    pm_fs_send_gate_peer(&g_pm.fs_reply_gate, fs_endpoint, fs_context);
    pm_fs_send_gate_peer(&g_pm.fs_ctrl_gate, fs_endpoint, fs_context);
}

/* Has fs-manager copy the parent's working directory to the child before the
 * child is unparked. FSMGR_IPC_CLONE_CWD_REQ is a plain send made only when
 * g_pm.fs_ctrl_gate has a free place, never queued: from the gate's FIFO or an
 * owed list it could arrive after the child's own first request
 * (docs/architecture/33-completion-ports.md, "The Process Manager"). Without
 * it the child starts at the root.
 * TODO(#1243): any process that keeps fs-manager's endpoint full makes this
 * send fail FULL, so a child spawned meanwhile silently starts at the root
 * instead of its parent's directory. */
static int pm_inherit_child_cwd(uint32_t pm_context_id, uint32_t parent_context_id,
                                uint32_t child_pid) {
    process_t* child = 0;
    ipc_message_t req;
    uint32_t req_id = 0;

    if (g_pm.fs_endpoint == IPC_ENDPOINT_NONE || g_pm.fs_ctrl_endpoint == IPC_ENDPOINT_NONE ||
        parent_context_id == 0 || child_pid == 0) {
        return 0;
    }
    child = process_get(child_pid);
    if (!child || child->context_id == 0) {
        return PM_SPAWN_INTERNAL_ERR_BAD_PROCESS;
    }

    /* The copy makes fs-manager hold state for the child, and the child may never
     * send fs-manager anything itself -- so nothing the child does would ever owe
     * fs-manager a hangup for it. The watch is that hangup. Without it the child
     * starts at the root instead: a directory nobody can release would pin its
     * mount once the child exits. */
    if (ipc_context_watch(child->context_id, g_pm.fs_endpoint) != IPC_OK) {
        klog_printf("[pm] cwd not inherited: no hangup record for context %u\n",
                    (unsigned)child->context_id);
        return PM_SPAWN_INTERNAL_ERR_ALLOC;
    }
    req_id = g_pm.fs_request_id++;
    req.type = FSMGR_IPC_CLONE_CWD_REQ;
    req.source = g_pm.fs_ctrl_endpoint;
    req.destination = g_pm.fs_endpoint;
    req.request_id = req_id;
    req.arg0 = parent_context_id;
    req.arg1 = child->context_id;
    req.arg2 = 0;
    req.arg3 = 0;
    pm_fs_gates_peer();
    int rc = pm_fs_send_gate_try_plain(&g_pm.fs_ctrl_gate, pm_context_id, g_pm.fs_endpoint, &req);
    if (rc != 0) {
        klog_printf("[pm] cwd not inherited: clone for context %u not sent (%s)\n",
                    (unsigned)child->context_id,
                    wasmos_status_str((wasmos_status_t)rc));
        return PM_SPAWN_INTERNAL_ERR_SEND;
    }
    return 0;
}

/* ---- Deferred path reads ---------------------------------------------------
 * A request that names a package by path is answered from a pm_path_job_t
 * (process_manager_internal.h): the handler validates the request, records
 * what its answer needs and starts the read, then returns to the run loop
 * without replying. pm_path_jobs_step advances the read on each fs-manager
 * answer; once the whole file is in the job's pages, pm_path_job_read_done
 * classifies it and runs the request's own completion, which replies. */

static void pm_path_job_read_done(uint32_t pm_context_id, pm_path_job_t* job, int status);

/* The subsystem tag a job's child reports when a broker realised it
 * (pm_spawn_from_buffer's broker_runtime_tag), or NULL for a package spawned
 * as itself. */
static const char* pm_path_job_broker_tag(const pm_path_job_t* job) {
    return job->brokered ? job->broker_runtime_tag : 0;
}

/* A free record, or a new one when every record is in use; NULL only when the
 * list cannot grow. The record is zeroed and claimed. */
static pm_path_job_t* pm_path_job_new(void) {
    list_iter_t it;
    pm_path_job_t* job = (pm_path_job_t*)list_first(&g_pm.path_jobs, &it);
    while (job && job->in_use) {
        job = (pm_path_job_t*)list_next(&it);
    }
    if (!job) {
        job = (pm_path_job_t*)list_alloc(&g_pm.path_jobs);
        if (!job) {
            return 0;
        }
    }
    memset(job, 0, sizeof(*job));
    job->in_use = 1;
    job->fd = -1;
    return job;
}

static void pm_path_job_drop_data(pm_path_job_t* job) {
    if (job->data_phys != 0u && job->data_pages != 0u) {
        pfa_free_pages(job->data_phys, (uint64_t)job->data_pages);
    }
    job->data = 0;
    job->data_phys = 0u;
    job->data_pages = 0u;
    job->size = 0u;
    job->got = 0u;
}

/* Ends the read's lease on the transfer buffer: fs-manager is the borrower of
 * `grant` and never drops it, so the PM, its grantor, does. */
static void pm_path_job_end_grant(pm_path_job_t* job) {
    if (job->has_grant) {
        (void)xfer_buffer_unborrow(&job->grant);
        job->has_grant = 0;
    }
}

/* Takes a job whose step waits for a place out of g_pm.fs_reply_gate's FIFO.
 * It held no place, so none is freed; a step that was sent keeps its place
 * until fs-manager answers it (docs/architecture/33-completion-ports.md, "The
 * Process Manager"). */
static void pm_path_job_ungate(pm_path_job_t* job) {
    if (job->gated) {
        pm_fs_send_gate_leave(&g_pm.fs_reply_gate, job);
        job->gated = 0;
    }
}

/* Releases everything the job holds and frees the record. The reserved
 * lifecycle messages of a watched spawn are the caller's to post or cancel
 * before this; a reply still reserved is given up, since a job freed without
 * answering has nobody left to answer. */
static void pm_path_job_free(pm_path_job_t* job) {
    pm_path_job_ungate(job);
    pm_reply_drop(&job->reply);
    pm_path_job_end_grant(job);
    if (job->has_buf) {
        pm_xfer_release(&job->buf);
        job->has_buf = 0;
    }
    pm_path_job_drop_data(job);
    if (job->main_data_phys != 0u && job->main_data_pages != 0u) {
        pfa_free_pages(job->main_data_phys, (uint64_t)job->main_data_pages);
    }
    job->main_data = 0;
    job->main_data_phys = 0u;
    job->main_data_pages = 0u;
    pm_link_libs_release(&job->libs);
    job->in_use = 0;
}

static void pm_spawn_watched_report(uint32_t pm_context_id, const ipc_message_t* msg,
                                    const wasmos_error_t* err, int32_t code);

/* Answers the job's request with PROC_IPC_ERROR carrying `code`, the reply the
 * run loop sends for a handler that fails synchronously, and frees the job. A
 * watched spawn's cause chain goes into its descriptor first. */
static void pm_path_job_fail(uint32_t pm_context_id, pm_path_job_t* job, int code) {
    ipc_message_t resp;

    if (job->kind == PM_PATH_JOB_SPAWN_WATCHED) {
        ipc_owed_cancel(job->on_ready);
        ipc_owed_cancel(job->on_exit);
        job->on_ready = 0;
        job->on_exit = 0;
        pm_spawn_watched_report(pm_context_id, &job->msg, &job->watch_error, code);
    }
    resp.type = PROC_IPC_ERROR;
    resp.source = g_pm.proc_endpoint;
    resp.destination = job->msg.source;
    resp.request_id = job->msg.request_id;
    resp.arg0 = job->msg.type;
    resp.arg1 = (uint32_t)code;
    resp.arg2 = 0;
    resp.arg3 = 0;
    (void)pm_reply_to(pm_context_id, &job->reply, &resp);
    pm_path_job_free(job);
}

/* Sends the job's recorded step (send_type, send_args) from fs_reply_endpoint
 * under a fresh request id, so a late answer to an earlier step is never taken
 * for this one. The step goes through g_pm.fs_reply_gate as an owed message,
 * which a full fs-manager queue never refuses: at once when the gate has a
 * place and no step waits, otherwise it waits in the gate's FIFO (job->gated)
 * until pm_path_jobs_release sends it. `released` says the gate released the
 * job into a place kept for it. The deadline restarts when the step is sent.
 * Returns 0 when sent or waiting; on a refusal the job's step is IDLE. */
static int pm_path_job_send_step(pm_path_job_t* job, int released) {
    ipc_message_t req;
    int rc;

    req.type = job->send_type;
    req.source = g_pm.fs_reply_endpoint;
    req.destination = g_pm.fs_endpoint;
    req.request_id = g_pm.fs_request_id++;
    req.arg0 = job->send_args[0];
    req.arg1 = job->send_args[1];
    req.arg2 = job->send_args[2];
    req.arg3 = job->send_args[3];
    if (released) {
        rc = pm_fs_send_gate_send_released(&g_pm.fs_reply_gate, g_pm.fs_endpoint, &req);
    } else {
        pm_fs_gates_peer();
        rc = pm_fs_send_gate_request(&g_pm.fs_reply_gate, job, g_pm.fs_endpoint, &req);
    }
    if (rc == PM_FS_SEND_GATE_WAITING) {
        job->gated = 1;
        return 0;
    }
    job->gated = 0;
    if (rc != 0) {
        job->step = PM_PATH_READ_IDLE;
        return PM_SPAWN_INTERNAL_ERR_SEND;
    }
    job->request_id = req.request_id;
    job->deadline = timer_ticks() + timer_ms_to_ticks(PM_FS_REPLY_TIMEOUT_MS);
    return 0;
}

/* Records one step of the read and sends it (pm_path_job_send_step). The
 * deadline covers a wait for a place as well as the answer: a gate that
 * frees no place in time fails the step as an unanswered one does. */
static int pm_path_job_send(pm_path_job_t* job, uint8_t step, uint32_t type, uint32_t arg0,
                            uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    job->step = step;
    job->send_type = type;
    job->send_args[0] = arg0;
    job->send_args[1] = arg1;
    job->send_args[2] = arg2;
    job->send_args[3] = arg3;
    job->deadline = timer_ticks() + timer_ms_to_ticks(PM_FS_REPLY_TIMEOUT_MS);
    return pm_path_job_send_step(job, 0);
}

/* Sends every CLOSE g_pm.fs_orphans still owes while g_pm.fs_reply_gate has a
 * place and no path job's step waits for one; the rest wait for a later pass
 * of pm_path_jobs_step, which runs after every drain that frees a place. A
 * CLOSE is an owed message and is sent once: a refusal (fs-manager gone, no
 * memory for the record) ends its orphan. */
static void pm_fs_orphans_pump(void) {
    uint32_t fs_endpoint = pm_atomic_load_u32(&g_pm.fs_endpoint);
    pm_fs_orphan_t* orphan = 0;
    ipc_message_t req;

    while ((orphan = pm_fs_orphan_next_unsent(&g_pm.fs_orphans, fs_endpoint)) != 0) {
        req.type = FS_IPC_CLOSE_REQ;
        req.source = g_pm.fs_reply_endpoint;
        req.destination = fs_endpoint;
        req.request_id = g_pm.fs_request_id++;
        req.arg0 = (uint32_t)orphan->fd;
        req.arg1 = 0;
        req.arg2 = 0;
        req.arg3 = 0;
        int rc = pm_fs_send_gate_try_owed(&g_pm.fs_reply_gate, fs_endpoint, &req);
        if (rc == WASMOS_FULL) {
            return;
        }
        if (rc != 0) {
            /* TODO(#1139): a CLOSE refused for want of memory leaves the descriptor
             * open in fs-manager, holding one of the PM's slots there until
             * fs-manager ends. */
            klog_printf("[pm] fs close of fd %d not sent (%s)\n",
                        (int)orphan->fd,
                        wasmos_status_str((wasmos_status_t)rc));
            pm_fs_orphan_send_refused(orphan);
            continue;
        }
        pm_fs_orphan_sent(orphan, req.request_id);
    }
}

/* Hands fs-manager's fd to g_pm.fs_orphans, which closes it without the job
 * waiting: nothing the job does next depends on the answer. The descriptor
 * belongs to the PM's own context, so one never closed holds one of the PM's
 * slots in fs-manager for good. */
static void pm_path_job_close_fd(pm_path_job_t* job) {
    if (job->fd < 0) {
        return;
    }
    /* TODO(#1139): a failed record allocation leaves the descriptor open in
     * fs-manager; the PM has no other place to remember it. */
    (void)pm_fs_orphan_close(&g_pm.fs_orphans, pm_atomic_load_u32(&g_pm.fs_endpoint), job->fd);
    job->fd = -1;
    pm_fs_orphans_pump();
}

/* Writes the job's path into its transfer buffer, where STAT and OPEN read it.
 * Rewritten before each, since the buffer is lent R|W in between. */
static int pm_path_job_stage_path(pm_path_job_t* job) {
    uint8_t* buf = pm_xfer_owner_ptr(&job->buf);
    if (!buf || job->path_len == 0u || job->path_len >= xfer_buffer_size(BUFFER_KIND_TRANSFER)) {
        return PM_SPAWN_INTERNAL_ERR_BOUNDS;
    }
    memcpy(buf, job->path, job->path_len);
    return 0;
}

/* Starts reading job->path: STAT, then OPEN and READs as each answer arrives.
 * Returns 0 once the STAT is sent; the job then completes through
 * pm_path_job_read_done. On failure nothing is outstanding and the job still
 * belongs to the caller. */
static int pm_path_job_start_read(uint32_t pm_context_id, pm_path_job_t* job) {
    uint32_t fsmgr_ctx = 0;

    if (g_pm.fs_endpoint == IPC_ENDPOINT_NONE) {
        return PM_SPAWN_INTERNAL_ERR_SEND;
    }
    if (!job->has_buf) {
        if (pm_xfer_acquire(pm_context_id, xfer_buffer_size(BUFFER_KIND_TRANSFER), &job->buf) !=
            WASMOS_ERR_NONE) {
            return PM_SPAWN_INTERNAL_ERR_ALLOC;
        }
        job->has_buf = 1;
    }
    if (pm_path_job_stage_path(job) != 0) {
        return PM_SPAWN_INTERNAL_ERR_BOUNDS;
    }
    /* Owner-push (docs/architecture/12-dma-transfers.md): the PM is the client
     * and owns the buffer; one R|W grant to fs-manager serves every step of this
     * read and is ended when the read is. */
    if (ipc_endpoint_owner(g_pm.fs_endpoint, &fsmgr_ctx) != IPC_OK || fsmgr_ctx == 0 ||
        xfer_buffer_borrow(
            &job->buf, fsmgr_ctx, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &job->grant) !=
            WASMOS_ERR_NONE) {
        return PM_SPAWN_INTERNAL_ERR_SEND;
    }
    job->has_grant = 1;
    pm_path_job_drop_data(job);
    int rc = pm_path_job_send(job,
                              PM_PATH_READ_STAT,
                              FS_IPC_STAT_REQ,
                              job->path_len,
                              0,
                              job->buf.buffer.buffer_id,
                              job->grant.borrow_id);
    if (rc != 0) {
        pm_path_job_end_grant(job);
    }
    return rc;
}

/* Ends the read with `status` (0 = the whole file is in `data`) and hands the
 * job to its completion. */
static void pm_path_job_finish_read(uint32_t pm_context_id, pm_path_job_t* job, int status) {
    pm_path_job_close_fd(job);
    pm_path_job_ungate(job);
    job->step = PM_PATH_READ_IDLE;
    pm_path_job_end_grant(job);
    pm_path_job_read_done(pm_context_id, job, status);
}

/* The request a path job serves, as its log lines name it. */
static const char* pm_path_job_label(const pm_path_job_t* job) {
    if (job->collecting) {
        return "link_set";
    }
    if (job->kind == PM_PATH_JOB_META_FILE) {
        return "module_meta_file";
    }
    if (job->kind == PM_PATH_JOB_APP_VERIFY) {
        return "app_verify";
    }
    if (job->kind == PM_PATH_JOB_SIGNED_FILE) {
        return "signed_file";
    }
    return "spawn_path";
}

/* Whether fs-manager's answer `result` to a link-set library's STAT says the
 * path does not exist, the one answer that sends the library search on to its
 * next directory (docs/architecture/41-dynamic-libraries.md, "Naming and
 * Search"). */
static int pm_path_job_lib_absent(const pm_path_job_t* job, int32_t result) {
    return job->collecting && job->step == PM_PATH_READ_STAT &&
           (result == WASMOS_ERR_FS_NOT_FOUND || result == WASMOS_NOENT);
}

/* Logs why a read stopped: the caller's reply carries only a packed code, and a
 * spawn that cannot be read is otherwise anonymous. */
static void pm_path_job_log_failure(const pm_path_job_t* job, const char* why, int32_t code) {
    /* A library absent from one search directory is looked for in the next;
     * only its absence from all of them is a failure, logged then. */
    if (pm_path_job_lib_absent(job, code)) {
        return;
    }
    klog_printf("[pm] %s fs read failed: %s (%s", pm_path_job_label(job), job->path, why);
    if (code < 0) {
        klog_printf(": %s", wasmos_strerror((wasmos_error_code_t)code));
    }
    klog_write(")\n");
}

static void pm_path_job_send_read(uint32_t pm_context_id, pm_path_job_t* job) {
    uint32_t cap = xfer_buffer_size(BUFFER_KIND_TRANSFER);
    uint32_t want = job->size - job->got;
    if (want > cap) {
        want = cap;
    }
    if (pm_path_job_send(job,
                         PM_PATH_READ_READ,
                         FS_IPC_READ_REQ,
                         (uint32_t)job->fd,
                         want,
                         job->buf.buffer.buffer_id,
                         job->grant.borrow_id) != 0) {
        pm_path_job_log_failure(job, "send", 0);
        pm_path_job_finish_read(pm_context_id, job, PM_SPAWN_INTERNAL_ERR_SEND);
    }
}

/* Advances the job on fs-manager's answer to its outstanding step. */
static void pm_path_job_on_reply(uint32_t pm_context_id, pm_path_job_t* job,
                                 const ipc_message_t* reply) {
    int32_t result = (int32_t)reply->arg0;

    if (reply->type != FS_IPC_RESP || result < 0) {
        pm_path_job_log_failure(job,
                                job->step == PM_PATH_READ_STAT   ? "stat"
                                : job->step == PM_PATH_READ_OPEN ? "open"
                                                                 : "read",
                                result);
        pm_path_job_finish_read(pm_context_id,
                                job,
                                pm_path_job_lib_absent(job, result)
                                    ? PM_SPAWN_INTERNAL_ERR_LIB_ABSENT
                                    : PM_SPAWN_INTERNAL_ERR_BAD_REPLY);
        return;
    }
    switch (job->step) {
    case PM_PATH_READ_STAT: {
        /* arg1 is the POSIX mode; only a regular file is a package. */
        if (result == 0 || ((uint32_t)reply->arg1 & 0xF000u) == 0x4000u) {
            pm_path_job_log_failure(job, "not a regular file, or empty", 0);
            pm_path_job_finish_read(pm_context_id, job, PM_SPAWN_INTERNAL_ERR_BAD_REPLY);
            return;
        }
        uint64_t pages = ((uint64_t)(uint32_t)result + 4095u) / 4096u;
        uint64_t phys = pfa_alloc_pages(pages);
        if (phys == 0u) {
            klog_printf("[pm] %s fs read failed: %s (%u bytes: no memory for the package)\n",
                        pm_path_job_label(job),
                        job->path,
                        (unsigned)result);
            pm_path_job_finish_read(pm_context_id, job, PM_SPAWN_INTERNAL_ERR_ALLOC);
            return;
        }
        job->data_phys = phys;
        job->data_pages = (uint32_t)pages;
        job->data = ptr_cast(uint8_t, phys_to_virt(phys));
        job->size = (uint32_t)result;
        job->got = 0u;
        if (pm_path_job_stage_path(job) != 0 || pm_path_job_send(job,
                                                                 PM_PATH_READ_OPEN,
                                                                 FS_IPC_OPEN_REQ,
                                                                 job->path_len,
                                                                 0 /* O_RDONLY */,
                                                                 job->buf.buffer.buffer_id,
                                                                 job->grant.borrow_id) != 0) {
            pm_path_job_log_failure(job, "send", 0);
            pm_path_job_finish_read(pm_context_id, job, PM_SPAWN_INTERNAL_ERR_SEND);
        }
        return;
    }
    case PM_PATH_READ_OPEN:
        job->fd = result;
        pm_path_job_send_read(pm_context_id, job);
        return;
    case PM_PATH_READ_READ: {
        uint32_t asked = job->size - job->got;
        uint32_t cap = xfer_buffer_size(BUFFER_KIND_TRANSFER);
        const uint8_t* buf = pm_xfer_owner_ptr(&job->buf);
        if (asked > cap) {
            asked = cap;
        }
        /* A short file -- one that shrank since its STAT -- ends with a zero
         * read before `size`; the package would be incomplete. */
        if (result == 0 || (uint32_t)result > asked || !buf) {
            pm_path_job_log_failure(job, "short read", 0);
            pm_path_job_finish_read(pm_context_id, job, PM_SPAWN_INTERNAL_ERR_BAD_REPLY);
            return;
        }
        memcpy(job->data + job->got, buf, (uint32_t)result);
        job->got += (uint32_t)result;
        if (job->got < job->size) {
            pm_path_job_send_read(pm_context_id, job);
            return;
        }
        pm_path_job_finish_read(pm_context_id, job, 0);
        return;
    }
    default:
        return;
    }
}

/* Sends the steps g_pm.fs_reply_gate releases, oldest first, one into each
 * free place. Places free only as this run loop drains answers (or fs-manager
 * ends), so every pass of pm_path_jobs_step calls it after its drain and no
 * released step waits for a later wake. A released step the send refuses
 * fails its read, which gives the place back to the next waiter. */
static void pm_path_jobs_release(uint32_t pm_context_id) {
    pm_path_job_t* job = 0;
    while ((job = (pm_path_job_t*)pm_fs_send_gate_next(&g_pm.fs_reply_gate)) != 0) {
        job->gated = 0;
        if (pm_path_job_send_step(job, 1) != 0) {
            pm_path_job_log_failure(job, "send", 0);
            pm_path_job_finish_read(pm_context_id, job, PM_SPAWN_INTERNAL_ERR_SEND);
        }
    }
}

void pm_path_jobs_step(uint32_t pm_context_id) {
    uint32_t fs_reply_endpoint = pm_atomic_load_u32(&g_pm.fs_reply_endpoint);
    ipc_message_t reply;
    list_iter_t it;
    pm_path_job_t* job = 0;

    if (fs_reply_endpoint == IPC_ENDPOINT_NONE) {
        return;
    }
    pm_fs_gates_peer();
    while (ipc_recv_for(pm_context_id, fs_reply_endpoint, &reply) == IPC_OK) {
        /* Only fs-manager answers here: a message from any other source is
         * dropped, so a stranger can neither free a place nor end a job's
         * step (pm_fs_send_gate_from_peer).
         * TODO(#1151): a stranger's messages still take ring slots until this
         * drain, so a flood while the PM is parked elsewhere makes
         * fs-manager's bounded retry give up and lose an answer, which keeps
         * its place. */
        if (!pm_fs_send_gate_from_peer(&g_pm.fs_reply_gate, &reply)) {
            continue;
        }
        /* Every message is offered to the gate first: an answer frees its
         * request's place by id whoever still awaits it, a late one included,
         * and fs-manager's hangup frees every place. */
        (void)pm_fs_send_gate_received(&g_pm.fs_reply_gate, &reply);
        if (reply.type == WASMOS_IPC_HANGUP) {
            continue;
        }
        /* An answer no job awaits is to an orphan's CLOSE or abandoned OPEN
         * (g_pm.fs_orphans), or to a step of a job that has already given up
         * on it. */
        for (job = (pm_path_job_t*)list_first(&g_pm.path_jobs, &it); job;
             job = (pm_path_job_t*)list_next(&it)) {
            if (job->in_use && job->step != PM_PATH_READ_IDLE && !job->gated &&
                job->request_id == reply.request_id) {
                pm_path_job_on_reply(pm_context_id, job, &reply);
                break;
            }
        }
        if (!job) {
            (void)pm_fs_orphan_reply(
                &g_pm.fs_orphans, reply.request_id, reply.type, (int32_t)reply.arg0);
        }
    }
    pm_path_jobs_release(pm_context_id);
    /* A deadline covers one step, so a large file is bounded per chunk rather
     * than as a whole. A filesystem that stops answering fails the request
     * instead of leaving it, and its caller, waiting forever. The step's place
     * stays held until fs-manager answers it, which fs-manager does within its
     * own deadline (docs/architecture/33-completion-ports.md, "The Process
     * Manager"); a step still waiting for a place held none. */
    uint64_t now = timer_ticks();
    for (job = (pm_path_job_t*)list_first(&g_pm.path_jobs, &it); job;
         job = (pm_path_job_t*)list_next(&it)) {
        if (job->in_use && job->step != PM_PATH_READ_IDLE && now >= job->deadline) {
            klog_printf("[pm] %s fs read failed: %s (%s)\n",
                        pm_path_job_label(job),
                        job->path,
                        job->gated ? "no place at fs-manager freed in time"
                                   : "the filesystem never answered");
            /* An OPEN that answers later still opens a descriptor for the PM. */
            if (job->step == PM_PATH_READ_OPEN && !job->gated) {
                (void)pm_fs_orphan_open_abandoned(
                    &g_pm.fs_orphans, pm_atomic_load_u32(&g_pm.fs_endpoint), job->request_id);
            }
            pm_path_job_finish_read(pm_context_id, job, PM_SPAWN_INTERNAL_ERR_RECV);
        }
    }
    pm_fs_orphans_pump();
}

void pm_fs_ctrl_drain(uint32_t pm_context_id) {
    uint32_t fs_ctrl_endpoint = pm_atomic_load_u32(&g_pm.fs_ctrl_endpoint);
    ipc_message_t msg;

    if (fs_ctrl_endpoint == IPC_ENDPOINT_NONE) {
        return;
    }
    pm_fs_gates_peer();
    while (ipc_recv_for(pm_context_id, fs_ctrl_endpoint, &msg) == IPC_OK) {
        (void)pm_fs_send_gate_received(&g_pm.fs_ctrl_gate, &msg);
    }
}

/* ---- Spawn request handlers ----------------------------------------------
 * Every pm_handle_* below shares one convention: 0 means the handler has ALREADY
 * sent its own reply (or, for the *_sync forms, has armed g_pm.spawn so the
 * reply is sent later when the child reports ready).  A non-zero return is a
 * packed WASMOS_ERR_* code that the PM run loop converts into a PROC_IPC_ERROR
 * reply carrying it in arg1 — so a handler must never both return non-zero and
 * send a reply itself.  `msg` is borrowed for the call.
 *
 * The identity of the caller is always established the same way: resolve
 * msg->source's owning context, then the process behind that context.  That
 * process becomes the child's parent, which is what makes the child waitable and
 * killable by its spawner and nobody else.
 *
 * The *_sync forms complete on the child's READY rather than immediately.  Only
 * ONE such spawn can be in flight, because g_pm.spawn is a single slot; a second
 * is refused with WASMOS_ERR_PROC_PM_BUSY.  They arm the slot and then unpark
 * the child LAST, so the child cannot report ready before the slot describes who
 * to answer.
 */

/* Spawn by boot-module index (PROC_IPC_SPAWN_SYNC), replying when the child is
 * ready.  arg0 = module index, arg1 = timeout in ms (0 = wait indefinitely). */
int pm_handle_spawn_sync(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    process_t* caller = 0;
    uint32_t parent_pid = 0;
    uint32_t child_pid = 0;

    if (g_pm.spawn.in_use) {
        return WASMOS_ERR_PROC_PM_BUSY;
    }
    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    caller = process_find_by_context(owner_context);
    if (!caller) {
        return WASMOS_ERR_PROC_PM_NO_CALLER;
    }
    parent_pid = caller->pid;
    uint32_t requester_cap_mask = pm_requester_cap_mask(parent_pid);

    int spawn_rc = pm_spawn_module(parent_pid, requester_cap_mask, (uint32_t)msg->arg0, &child_pid);
    if (spawn_rc != 0) {
        klog_printf("[pm] spawn_module failed rc=%d\n", spawn_rc);
        return pm_spawn_refusal(spawn_rc, WASMOS_ERR_PROC_PM_SPAWN_FAILED);
    }
    (void)pm_inherit_child_cwd(pm_context_id, owner_context, child_pid);

    uint32_t timeout_ms = (uint32_t)msg->arg1;
    g_pm.spawn.in_use = 1;
    g_pm.spawn.is_sync = 1;
    g_pm.spawn.reply_endpoint = msg->source;
    g_pm.spawn.request_id = msg->request_id;
    g_pm.spawn.reply = pm_reply_take();
    g_pm.spawn.parent_pid = parent_pid;
    g_pm.spawn.parent_context_id = owner_context;
    g_pm.spawn.sync_child_pid = child_pid;
    g_pm.spawn.app_flags = 0;
    g_pm.spawn.sync_timeout_ticks =
        (timeout_ms > 0) ? (timer_ticks() + timer_ms_to_ticks(timeout_ms)) : 0;
    process_unpark_pid(child_pid);
    return 0;
}

/* Spawn from a filesystem path (PROC_IPC_SPAWN_PATH_SYNC), replying when the
 * child is ready.  arg0 = PROC_SPAWN_PATH_FLAG_* request flags,
 * arg1 = (caller_buffer_id << 12) | path_len, arg2 = args_len, arg3 = timeout
 * in ms.  The path bytes live at offset 0 of the caller's transfer buffer named
 * by that id and, when args_len is not 0, args_len bytes of command-line
 * arguments right after them. PM copies both out of the buffer with the
 * caller's authority, within the buffer's size (pm_client_buffer_read; a range
 * that leaves the buffer is CALLER_FSBUF), and requires path_len < 256 and
 * args_len < 256.
 *
 * The package is read by a deferred path job (pm_path_job_t) into pages the PM
 * owns, and the child is built from that copy, so the caller cannot mutate the
 * image after PM has validated it. Returns 0 once the read has started (the job
 * then answers, see pm_spawn_path_sync_complete), or a packed code when the
 * request is refused before any read. */
int pm_handle_spawn_path_sync(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    process_t* caller = 0;
    uint32_t parent_pid = 0;
    uint32_t spawn_req_flags = (uint32_t)msg->arg0;
    uint32_t path_len = (uint32_t)msg->arg1 & 0xFFFu;
    uint32_t caller_buffer_id = (uint32_t)msg->arg1 >> 12;
    uint32_t args_len = (uint32_t)msg->arg2;
    uint32_t timeout_ms = (uint32_t)msg->arg3;
    char path[256];
    char args[256];
    pm_path_job_t* job = 0;

    if (g_pm.spawn.in_use) {
        return WASMOS_ERR_PROC_PM_BUSY;
    }
    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    caller = process_find_by_context(owner_context);
    if (!caller) {
        return WASMOS_ERR_PROC_PM_NO_CALLER;
    }
    parent_pid = caller->pid;
    uint32_t requester_cap_mask = pm_requester_cap_mask(parent_pid);
    if (g_pm.fs_endpoint == IPC_ENDPOINT_NONE || path_len == 0 || path_len >= sizeof(path) ||
        args_len >= sizeof(args)) {
        return WASMOS_ERR_PROC_PM_BAD_PATH;
    }
    /* The path and, right after it, the arguments, copied out of the caller's
     * buffer (pm_client_buffer_read). */
    if (pm_client_buffer_read(owner_context, caller_buffer_id, 0u, path_len, path) !=
            WASMOS_ERR_NONE ||
        pm_client_buffer_read(owner_context, caller_buffer_id, path_len, args_len, args) !=
            WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    path[path_len] = '\0';
    args[args_len] = '\0';
    job = pm_path_job_new();
    if (!job) {
        return WASMOS_ERR_PROC_PM_NO_PM_FSBUF;
    }
    job->kind = PM_PATH_JOB_SPAWN_SYNC;
    job->msg = *msg;
    job->owner_context = owner_context;
    job->parent_pid = parent_pid;
    job->requester_cap_mask = requester_cap_mask;
    job->spawn_flags = spawn_req_flags;
    job->timeout_ms = timeout_ms;
    memcpy(job->path, path, path_len + 1u);
    job->path_len = path_len;
    memcpy(job->args, args, args_len + 1u);
    job->args_len = args_len;
    if (pm_path_job_start_read(pm_context_id, job) != 0) {
        pm_path_job_free(job);
        return WASMOS_ERR_PROC_PM_PATH_RESOLVE;
    }
    job->reply = pm_reply_take();
    return 0;
}

/* Completes a PROC_IPC_SPAWN_PATH_SYNC once its package is in job->data: spawns
 * the child and arms g_pm.spawn so the reply goes out when the child is ready.
 * Returns 0 with the reply armed, or the packed code to answer with. */
static int pm_spawn_path_sync_complete(uint32_t pm_context_id, pm_path_job_t* job) {
    uint32_t child_pid = 0;

    /* Requests are served while the package is read, so the slot may have been
     * taken since this one was accepted. */
    if (g_pm.spawn.in_use) {
        return WASMOS_ERR_PROC_PM_BUSY;
    }
    int spawn_rc = pm_spawn_from_buffer(job->parent_pid,
                                        job->requester_cap_mask,
                                        job->data,
                                        job->size,
                                        job->args_len > 0u ? job->args : 0,
                                        job->args_len,
                                        PROC_SPAWN_PATH_TTY_OF(job->spawn_flags),
                                        &job->libs,
                                        0,
                                        pm_path_job_broker_tag(job),
                                        &child_pid);
    if (spawn_rc != 0) {
        /* The internal reason, which the packed code cannot carry: several
         * distinct failures collapse into SPAWN_FAILED, and discarding which
         * one happened leaves a caller guessing. */
        klog_printf("[pm] spawn failed rc=%d\n", spawn_rc);
        return pm_spawn_refusal(spawn_rc, WASMOS_ERR_PROC_PM_SPAWN_FAILED);
    }
    (void)pm_inherit_child_cwd(pm_context_id, job->owner_context, child_pid);
    /* Sync spawns complete on the child's READY, not its exit; a one-shot child
     * (e.g. pci-bus/acpi-bus enumerators) exits afterwards.  If the caller asked
     * to auto-reap (PROC_SPAWN_PATH_FLAG_AUTOREAP in arg0), free its slot on that
     * exit — reaping fires post-exit so it cannot race the ready reply. */
    if ((job->spawn_flags & PROC_SPAWN_PATH_FLAG_AUTOREAP) != 0) {
        (void)process_set_auto_reap(child_pid, 1);
    }

    g_pm.spawn.in_use = 1;
    g_pm.spawn.is_sync = 1;
    g_pm.spawn.reply_endpoint = job->msg.source;
    g_pm.spawn.request_id = job->msg.request_id;
    g_pm.spawn.reply = job->reply;
    job->reply = 0;
    g_pm.spawn.parent_pid = job->parent_pid;
    g_pm.spawn.parent_context_id = job->owner_context;
    g_pm.spawn.sync_child_pid = child_pid;
    g_pm.spawn.app_flags = 0;
    g_pm.spawn.sync_timeout_ticks =
        (job->timeout_ms > 0) ? (timer_ticks() + timer_ms_to_ticks(job->timeout_ms)) : 0;
    process_unpark_pid(child_pid);
    return 0;
}

/* Answers the spawn armed in g_pm.spawn once its child has settled, judging in
 * this order (doc 09 "Spawn Variants"):
 *
 *  1. the child latched READY: PROC_IPC_RESP, arg0 = pid, arg1 = app flags --
 *     also when it has ended since, so a child that reported ready and exited
 *     before this poll is not called dead before READY. READY latched without
 *     IPC (the proc_notify_ready host call, process_manager_on_child_ready, an
 *     app's first receive) is seen only here;
 *  2. the child is gone, a zombie or exiting: PROC_IPC_ERROR, arg1 =
 *     WASMOS_ERR_PROC_SPAWN_DIED_BEFORE_READY. A child already reaped has no
 *     record left to say whether it latched READY first, and is answered this
 *     way too;
 *  3. the deadline has passed: PROC_IPC_ERROR, arg1 =
 *     WASMOS_ERR_PROC_SPAWN_READY_TIMEOUT; the child is left running.
 *
 * Either error carries arg0 = PROC_IPC_SPAWN_SYNC, whichever spawn request
 * armed the slot, and arg2 = the child's pid, which the spawner may wait on or
 * kill. Otherwise the slot stays armed for the next poll. */
static void pm_poll_sync_spawn(uint32_t pm_context_id) {
    const uint32_t pid = g_pm.spawn.sync_child_pid;
    process_t* child = process_get(pid);
    ipc_message_t resp;

    resp.source = g_pm.proc_endpoint;
    resp.destination = g_pm.spawn.reply_endpoint;
    resp.request_id = g_pm.spawn.request_id;
    resp.arg3 = 0;
    if (child && child->ready) {
        resp.type = PROC_IPC_RESP;
        resp.arg0 = pid;
        resp.arg1 = g_pm.spawn.app_flags;
        resp.arg2 = 0;
    } else if (!child || child->state == PROCESS_STATE_ZOMBIE ||
               __atomic_load_n(&child->exiting, __ATOMIC_ACQUIRE)) {
        klog_printf("[pm] spawn child-dead pid=0x%016llX state=0x%016llX\n",
                    (unsigned long long)pid,
                    child ? (unsigned long long)(child->state) : 0xFFFFFFFFull);
        resp.type = PROC_IPC_ERROR;
        resp.arg0 = PROC_IPC_SPAWN_SYNC;
        resp.arg1 = (uint32_t)WASMOS_ERR_PROC_SPAWN_DIED_BEFORE_READY;
        resp.arg2 = pid;
    } else if (g_pm.spawn.sync_timeout_ticks > 0 &&
               timer_ticks() >= g_pm.spawn.sync_timeout_ticks) {
        klog_printf("[pm] spawn timeout ticks=0x%016llX deadline=0x%016llX pid=0x%016llX\n",
                    (unsigned long long)(timer_ticks()),
                    (unsigned long long)(g_pm.spawn.sync_timeout_ticks),
                    (unsigned long long)pid);
        resp.type = PROC_IPC_ERROR;
        resp.arg0 = PROC_IPC_SPAWN_SYNC;
        resp.arg1 = (uint32_t)WASMOS_ERR_PROC_SPAWN_READY_TIMEOUT;
        resp.arg2 = pid;
    } else {
        return;
    }
    g_pm.spawn.in_use = 0;
    (void)pm_reply_to(pm_context_id, &g_pm.spawn.reply, &resp);
}

/* Poll for completion of an in-flight spawn request; called once per PM dispatch
 * from the run loop.  in_use == 0 means nothing is pending.  Only one spawn can
 * be in flight at a time (g_pm.spawn is a single slot; handlers refuse with
 * WASMOS_ERR_PROC_PM_BUSY while it is taken), and every in-flight spawn is a
 * synchronous one awaiting the child's READY, so pm_poll_sync_spawn is the only
 * driver.  The blob read itself is not in flight here: the path handlers read it
 * inline into a PM-owned per-operation buffer before the child is spawned. */
void pm_poll_spawn(uint32_t pm_context_id) {
    if (!g_pm.spawn.in_use) {
        return;
    }
    pm_poll_sync_spawn(pm_context_id);
}

/* A child announcing itself (PROC_IPC_NOTIFY_READY).  Records the liveness
 * endpoint it names (PROC_READY_FLAG_LIVENESS), latches the sender's ready flag,
 * completes an in-flight sync spawn if the sender IS that spawn's child, then
 * acks the sender so its blocking wasmos_sys_notify_ready() returns.  Returns 0,
 * or a packed WASMOS_ERR_PROC_PM_* code.
 *
 * A liveness endpoint the sender does not own is not recorded -- a probe there
 * would ask some other process -- and the ack carries
 * WASMOS_ERR_PROC_PM_BAD_ENDPOINT in arg0; READY is latched regardless.
 *
 * The sender identifies itself implicitly, by the context owning msg->source —
 * there is no pid argument, so one process cannot report another as ready.  The
 * ack is sent LAST, after the parent's spawn reply, so the child cannot resume
 * and tear down its endpoint before that reply has been built.  A notify from a
 * process that is not the pending spawn's child is still latched and acked; it
 * simply does not complete the spawn. */
int pm_handle_notify_ready(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    process_t* sender = 0;
    int32_t ack_code = 0;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    sender = process_find_by_context(owner_context);
    if (!sender) {
        return WASMOS_ERR_PROC_PM_NO_CALLER;
    }
    if (((uint32_t)msg->arg1 & PROC_READY_FLAG_LIVENESS) != 0u) {
        uint32_t live_owner = 0;
        if (ipc_endpoint_owner((uint32_t)msg->arg0, &live_owner) == IPC_OK &&
            live_owner == owner_context) {
            sender->live_endpoint = (uint32_t)msg->arg0;
        } else {
            ack_code = WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
        }
    }
    process_notify_ready(sender);

    if (g_pm.spawn.in_use && g_pm.spawn.is_sync && g_pm.spawn.sync_child_pid == sender->pid) {
        ipc_message_t resp;
        resp.type = PROC_IPC_RESP;
        resp.source = g_pm.proc_endpoint;
        resp.destination = g_pm.spawn.reply_endpoint;
        resp.request_id = g_pm.spawn.request_id;
        resp.arg0 = g_pm.spawn.sync_child_pid;
        resp.arg1 = g_pm.spawn.app_flags;
        resp.arg2 = 0;
        resp.arg3 = 0;
        g_pm.spawn.in_use = 0;
        if (pm_reply_to(pm_context_id, &g_pm.spawn.reply, &resp) != 0) {
            /* Only an unreserved spawn reply can be refused. That fails the
             * spawner, not this sender, whose ack still goes. */
            klog_printf("[pm] sync spawn reply refused pid=%u endpoint=%u\n",
                        (unsigned)sender->pid,
                        (unsigned)g_pm.spawn.reply_endpoint);
        }
    }

    /* Ack the sender so wasmos_sys_notify_ready() can unblock.  This must
     * happen after the sync-spawn response above to avoid a window where the
     * child resumes and destroys its endpoint before the parent is unblocked. */
    ipc_message_t ack;
    ack.type = PROC_IPC_RESP;
    ack.source = g_pm.proc_endpoint;
    ack.destination = msg->source;
    ack.request_id = msg->request_id;
    ack.arg0 = (uint32_t)ack_code;
    ack.arg1 = 0;
    ack.arg2 = 0;
    ack.arg3 = 0;
    return pm_reply(pm_context_id, &ack);
}

/* Sweeps the PROC_IPC_WAIT list once, replying for every waiter whose target has
 * exited and reaping that target afterwards.  Called once per PM dispatch — no
 * IPC wakes PM for a child's exit, so this poll is what makes waits complete.
 *
 * A waiter whose reply endpoint no longer resolves, or now belongs to a
 * different context than when the wait was registered, is DROPPED without a
 * reply: the endpoint id may have been recycled to another process, and sending
 * there would deliver one process's exit status to another.  A waiter whose
 * target has not exited is simply left for the next sweep, so a wait on a pid
 * that never exits occupies its slot indefinitely. */
void pm_check_waits(uint32_t pm_context_id) {
    list_iter_t it;
    pm_wait_state_t* waiter = (pm_wait_state_t*)list_first(&g_pm.waits, &it);
    while (waiter) {
        uint32_t reply_owner_context = 0;
        if (!waiter->in_use) {
            waiter = (pm_wait_state_t*)list_next(&it);
            continue;
        }
        if (ipc_endpoint_owner(waiter->reply_endpoint, &reply_owner_context) != IPC_OK ||
            reply_owner_context != waiter->owner_context_id) {
            if (!g_pm_wait_owner_deny_logged) {
                g_pm_wait_owner_deny_logged = 1;
                klog_write("[test] pm wait reply owner deny ok\n");
            }
            waiter->in_use = 0;
            pm_reply_drop(&waiter->reply);
            waiter = (pm_wait_state_t*)list_next(&it);
            continue;
        }
        int32_t exit_status = 0;
        uint32_t exit_reason = 0;
        int rc = process_get_exit_info(waiter->pid, &exit_status, &exit_reason);
        if (rc != 0) {
            waiter = (pm_wait_state_t*)list_next(&it);
            continue;
        }

        ipc_message_t resp;
        resp.type = PROC_IPC_RESP;
        resp.source = g_pm.proc_endpoint;
        resp.destination = waiter->reply_endpoint;
        resp.request_id = waiter->request_id;
        resp.arg0 = waiter->pid;
        resp.arg1 = (uint32_t)exit_status;
        resp.arg2 = exit_reason;
        resp.arg3 = 0;
        (void)pm_reply_to(pm_context_id, &waiter->reply, &resp);
        waiter->in_use = 0;
        /* Status delivered — reap the zombie so its process slot is freed. */
        process_reap_zombie_pid(waiter->pid);
        waiter = (pm_wait_state_t*)list_next(&it);
    }
}

/* Collects PM's own exited children once per dispatch by reaping them: the reap
 * releases the child's app (pm_app_release_pid), so this owes no teardown of its
 * own.  `owner` is PM's own process_t, needed because process_wait enforces the
 * parent check -- so this only reaps children PM itself spawned, never a CLI's,
 * whose reap comes from their own parent's wait.
 *
 * Deliberately non-blocking: process_get_exit_status is tested first, so
 * process_wait is only ever reached on an already-exited child and cannot park
 * PM.  A still-running app is skipped and retried next dispatch.  The walk drops
 * g_pm_apps_lock around the wait, because the reap takes it; the array-chunk list
 * keeps the iterator valid across slots released meanwhile. */
void pm_reap_apps(process_t* owner) {
    if (!owner) {
        return;
    }
    list_iter_t it;
    ksync_spinlock_lock(&g_pm_apps_lock);
    pm_app_state_t* app = (pm_app_state_t*)list_first(&g_pm.apps, &it);
    while (app) {
        uint32_t pid = app->in_use ? app->pid : 0;
        ksync_spinlock_unlock(&g_pm_apps_lock);
        int32_t exit_status = 0;
        if (pid != 0 && process_get_exit_status(pid, &exit_status) == 0) {
            (void)process_wait(owner, pid, &exit_status);
        }
        ksync_spinlock_lock(&g_pm_apps_lock);
        app = (pm_app_state_t*)list_next(&it);
    }
    ksync_spinlock_unlock(&g_pm_apps_lock);
}

/* Spawn by boot-module index, replying IMMEDIATELY (PROC_IPC_SPAWN).  arg0 =
 * module index, arg1 = PROC_SPAWN_PATH_FLAG_* (only AUTOREAP is honoured here).
 * The reply carries the new pid in arg0 and is sent as soon as the child is
 * unparked, so a successful reply means "spawned", not "ready" — use the _SYNC
 * form when readiness matters.  Not gated on g_pm.spawn, so any number of these
 * can be issued back to back. */
int pm_handle_spawn(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    process_t* caller = 0;
    uint32_t parent_pid = 0;
    uint32_t pid = 0;
    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    caller = process_find_by_context(owner_context);
    if (!caller) {
        if (!g_pm_spawn_owner_deny_logged) {
            g_pm_spawn_owner_deny_logged = 1;
            klog_write("[test] pm spawn owner deny ok\n");
        }
        return WASMOS_ERR_PROC_PM_NO_CALLER;
    }
    parent_pid = caller->pid;
    uint32_t requester_cap_mask = pm_requester_cap_mask(parent_pid);

    int spawn_rc = pm_spawn_module(parent_pid, requester_cap_mask, msg->arg0, &pid);
    if (spawn_rc != 0) {
        return pm_spawn_refusal(spawn_rc, WASMOS_ERR_PROC_PM_INVALID_MODULE);
    }
    (void)pm_inherit_child_cwd(pm_context_id, owner_context, pid);
    process_unpark_pid(pid);

    /* Fire-and-forget one-shots carry PROC_SPAWN_PATH_FLAG_AUTOREAP in arg1 for
     * this index-based spawn; auto-reap them on exit so they don't linger as
     * zombies.  Only fires post-exit, and this path has no PROC_IPC_WAIT waiter. */
    if (((uint32_t)msg->arg1 & PROC_SPAWN_PATH_FLAG_AUTOREAP) != 0) {
        (void)process_set_auto_reap(pid, 1);
    }

    ipc_message_t resp;
    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = pid;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return pm_reply(pm_context_id, &resp);
}

/* Spawn by boot-module index with a full capability DESCRIPTOR
 * (PROC_IPC_SPAWN_CAPS_V2).  arg0 = module index, arg1 = the caller's
 * transfer-buffer id holding a wasmos_spawn_caps_v2_t followed by its region,
 * DMA-window and interrupt tails, arg2 = the payload's byte length,
 * arg3 = timeout in ms.
 *
 * With arg3 == 0 the reply is sent as soon as the child is unparked. With a
 * timeout it waits for the child's READY, like the other _SYNC spawns, and the
 * child is auto-reaped on exit: the device manager spawns its one-shot bus
 * enumerators (pci-bus, acpi-bus) this way and reads their inventory only once
 * they are ready.
 *
 * Validation is strict on purpose, since this grants device authority:
 * unknown cap_flags bits, a malformed or over-long grant list (see
 * pm_caps_from_v2), a DMA request with no direction, zero max_bytes or too many
 * windows, and a payload whose length does not match what the counts imply are
 * each refused with WASMOS_ERR_PROC_PM_BAD_CAPS before any process is created;
 * then a requester without spawn.grant with WASMOS_ERR_PROC_PM_GRANT_NOT_AUTHORIZED,
 * and a grant of a window or interrupt the kernel owns with
 * WASMOS_ERR_PROC_PM_KERNEL_OWNED_DEVICE (pm_caps_refusal). */
int pm_handle_spawn_caps_v2(uint32_t pm_context_id, const ipc_message_t* msg) {
    pm_spawn_caps_t caps = {0};
    uint32_t owner_context = 0;
    process_t* caller = 0;
    uint32_t parent_pid = 0;
    uint32_t pid = 0;
    uint32_t timeout_ms = (uint32_t)msg->arg3;

    if (timeout_ms > 0 && g_pm.spawn.in_use) {
        return WASMOS_ERR_PROC_PM_BUSY;
    }
    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    caller = process_find_by_context(owner_context);
    if (!caller) {
        return WASMOS_ERR_PROC_PM_NO_CALLER;
    }
    parent_pid = caller->pid;
    uint32_t requester_cap_mask = pm_requester_cap_mask(parent_pid);
    /* arg1 names a transfer buffer, not a raw user pointer: the payload is
     * copied out of it with the caller's authority
     * (pm_client_buffer_read_caps_v2). A user-VA resolve would not see WARP's
     * linear memory -- reserved-VA linmem slots are no MEM_REGION_WASM_LINEAR
     * region -- and would read the offset as an absolute user VA. */
    if (msg->arg1 == 0) {
        return WASMOS_ERR_PROC_PM_BAD_CAPS;
    }
    int caps_rc = pm_client_buffer_read_caps_v2(
        owner_context, (uint32_t)msg->arg1, (uint32_t)msg->arg2, &caps);
    if (caps_rc != 0) {
        return caps_rc;
    }
    pm_caps_refusal_t caps_refusal = pm_caps_refusal(owner_context, &caps);
    if (caps_refusal == PM_CAPS_NOT_AUTHORIZED) {
        return WASMOS_ERR_PROC_PM_GRANT_NOT_AUTHORIZED;
    }
    if (caps_refusal == PM_CAPS_KERNEL_OWNED) {
        return WASMOS_ERR_PROC_PM_KERNEL_OWNED_DEVICE;
    }

    int spawn_rc = pm_spawn_module(parent_pid, requester_cap_mask, msg->arg0, &pid);
    if (spawn_rc != 0) {
        return pm_spawn_refusal(spawn_rc, WASMOS_ERR_PROC_PM_INVALID_MODULE);
    }
    (void)pm_inherit_child_cwd(pm_context_id, owner_context, pid);
    if (pm_apply_spawn_caps(pid, &caps) != 0) {
        (void)process_kill(pid, WASMOS_ERR_PROC_PM_CAPS_APPLY);
        return WASMOS_ERR_PROC_PM_CAPS_APPLY;
    }
    if (timeout_ms > 0) {
        (void)process_set_auto_reap(pid, 1);
        g_pm.spawn.in_use = 1;
        g_pm.spawn.is_sync = 1;
        g_pm.spawn.reply_endpoint = msg->source;
        g_pm.spawn.request_id = msg->request_id;
        g_pm.spawn.reply = pm_reply_take();
        g_pm.spawn.parent_pid = parent_pid;
        g_pm.spawn.parent_context_id = owner_context;
        g_pm.spawn.sync_child_pid = pid;
        g_pm.spawn.app_flags = 0;
        g_pm.spawn.sync_timeout_ticks = timer_ticks() + timer_ms_to_ticks(timeout_ms);
        process_unpark_pid(pid);
        return 0;
    }
    process_unpark_pid(pid);
    ipc_message_t resp;
    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = pid;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return pm_reply(pm_context_id, &resp);
}

/* Spawn from a filesystem path (PROC_IPC_SPAWN_PATH).  arg0 =
 * PROC_SPAWN_PATH_FLAG_*, arg1 = (caller_buffer_id << 12) | path_len,
 * arg2 = CLI argument byte length.  The caller's transfer buffer holds the path
 * at offset 0 and, when args_len is non-zero, the arguments at path_len + 1.
 * PM copies both out with the caller's authority (pm_client_buffer_read): a
 * path it cannot read is SPAWN_CALLER_FSBUF, arguments of 256 bytes or more or
 * reaching past the buffer's end are SPAWN_ARGS_TOOBIG, and any other refusal
 * of the arguments' copy is SPAWN_CALLER_FSBUF.
 *
 * The only handler whose reply timing depends on the IMAGE rather than the
 * opcode: if the parsed app declares that it must announce readiness, and the
 * request did not ask to DETACH, this behaves like the _SYNC forms — it takes
 * the single g_pm.spawn slot (refusing with WASMOS_ERR_PROC_PM_BUSY if taken)
 * and defers the reply.  Otherwise it replies as soon as the child is unparked,
 * with the app's flags in arg1.  A parse failure is not fatal: it just means no
 * flags and no ready gating, so a non-WASMOS-APP image still spawns.
 *
 * The package is read by a deferred path job; the reply comes from
 * pm_spawn_path_complete. Returns 0 once the read has started, or a packed code
 * when the request is refused before any read. */
int pm_handle_spawn_path(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    process_t* caller = 0;
    uint32_t parent_pid = 0;
    uint32_t path_len = (uint32_t)msg->arg1 & 0xFFFu;
    uint32_t caller_buffer_id = (uint32_t)msg->arg1 >> 12;
    uint32_t args_len = (uint32_t)msg->arg2;
    char path[256];
    char cli_args[256];
    uint32_t spawn_req_flags = (uint32_t)msg->arg0;
    pm_path_job_t* job = 0;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_SPAWN_BAD_ENDPOINT;
    }
    caller = process_find_by_context(owner_context);
    if (!caller) {
        return WASMOS_ERR_PROC_SPAWN_NO_CALLER;
    }
    parent_pid = caller->pid;
    uint32_t requester_cap_mask = pm_requester_cap_mask(parent_pid);
    if (g_pm.fs_endpoint == IPC_ENDPOINT_NONE || path_len == 0 || path_len >= sizeof(path)) {
        return WASMOS_ERR_PROC_SPAWN_BAD_PATH;
    }
    /* The path, and the arguments one byte past its end, copied out of the
     * caller's buffer (pm_client_buffer_read). */
    if (pm_client_buffer_read(owner_context, caller_buffer_id, 0u, path_len, path) !=
        WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_SPAWN_CALLER_FSBUF;
    }
    path[path_len] = '\0';
    if (args_len >= sizeof(cli_args)) {
        return WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG;
    }
    int args_rc =
        pm_client_buffer_read(owner_context, caller_buffer_id, path_len + 1u, args_len, cli_args);
    if (args_rc == WASMOS_ERR_XFER_BUFFER_RANGE) {
        return WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG;
    }
    if (args_rc != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_SPAWN_CALLER_FSBUF;
    }
    cli_args[args_len] = '\0';
    job = pm_path_job_new();
    if (!job) {
        return WASMOS_ERR_PROC_SPAWN_NO_PM_FSBUF;
    }
    job->kind = PM_PATH_JOB_SPAWN;
    job->msg = *msg;
    job->owner_context = owner_context;
    job->parent_pid = parent_pid;
    job->requester_cap_mask = requester_cap_mask;
    job->spawn_flags = spawn_req_flags;
    memcpy(job->path, path, path_len + 1u);
    job->path_len = path_len;
    memcpy(job->args, cli_args, args_len + 1u);
    job->args_len = args_len;
    if (pm_path_job_start_read(pm_context_id, job) != 0) {
        pm_path_job_free(job);
        return WASMOS_ERR_PROC_SPAWN_FS_READ;
    }
    job->reply = pm_reply_take();
    return 0;
}

/* Completes a PROC_IPC_SPAWN_PATH once its package is in job->data. Returns 0
 * once the reply is sent or armed in g_pm.spawn, or the packed code to answer
 * with. */
static int pm_spawn_path_complete(uint32_t pm_context_id, pm_path_job_t* job) {
    uint32_t pid = 0;
    uint32_t spawn_req_flags = job->spawn_flags;
    wasmos_app_desc_t desc;
    uint32_t app_flags = 0;
    int parse_rc = wasmos_app_parse(job->data, job->size, &desc);
    if (parse_rc == 0) {
        app_flags = desc.flags;
    }
    int ready_policy = 0;
    if (parse_rc == 0) {
        ready_policy = wasmos_app_requires_explicit_ready(&desc);
        if (ready_policy < 0) {
            return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
        }
    }
    int needs_ready = ready_policy != 0 && !(spawn_req_flags & PROC_SPAWN_PATH_FLAG_DETACH);
    if (needs_ready && g_pm.spawn.in_use) {
        return WASMOS_ERR_PROC_PM_BUSY;
    }
    int sfb_rc = pm_spawn_from_buffer(job->parent_pid,
                                      job->requester_cap_mask,
                                      job->data,
                                      job->size,
                                      job->args_len > 0u ? job->args : 0,
                                      job->args_len,
                                      PROC_SPAWN_PATH_TTY_OF(spawn_req_flags),
                                      &job->libs,
                                      0,
                                      pm_path_job_broker_tag(job),
                                      &pid);
    if (sfb_rc != 0) {
        /* This reply carries one code, the head: SPAWN_FAILED stands for the
         * kernel's process creation, whose own code is logged here because
         * there is no cause chain to carry it. The arena figures tell an
         * APP_SLOT_ALLOC or PACKAGE_STORAGE caused by kmem exhaustion apart. */
        klog_printf("[pm] spawn_path: create failed: %s kmem_arena=%u/%u n=%u max=%u\n",
                    wasmos_strerror(sfb_rc),
                    (unsigned)kmem_early_arena_used(),
                    (unsigned)kmem_early_arena_bytes(),
                    (unsigned)kmem_early_arena_count(),
                    (unsigned)kmem_early_arena_max_request());
        return pm_spawn_refusal(sfb_rc, WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED);
    }
    (void)pm_inherit_child_cwd(pm_context_id, job->owner_context, pid);

    /* Auto-reap fire-and-forget one-shots on exit so their process table slot is
     * freed (PROC_SPAWN_PATH_FLAG_AUTOREAP); DETACH implies the same (no waiter).
     * Reaping only fires post-exit, so this is orthogonal to the ready-gating
     * below and applies to both the ready-gated and immediate-reply paths.  NOT
     * for apps the caller will PROC_IPC_WAIT on — process_try_auto_reap cannot
     * see PM IPC waiters and would race the status reply. */
    if ((spawn_req_flags & (PROC_SPAWN_PATH_FLAG_DETACH | PROC_SPAWN_PATH_FLAG_AUTOREAP)) != 0) {
        (void)process_set_auto_reap(pid, 1);
    }

    if (needs_ready) {
        g_pm.spawn.in_use = 1;
        g_pm.spawn.is_sync = 1;
        g_pm.spawn.reply_endpoint = job->msg.source;
        g_pm.spawn.request_id = job->msg.request_id;
        g_pm.spawn.reply = job->reply;
        job->reply = 0;
        g_pm.spawn.parent_pid = job->parent_pid;
        g_pm.spawn.parent_context_id = job->owner_context;
        g_pm.spawn.sync_child_pid = pid;
        g_pm.spawn.app_flags = app_flags;
        g_pm.spawn.sync_timeout_ticks = 0;
        process_unpark_pid(pid);
        return 0;
    }

    process_unpark_pid(pid);
    ipc_message_t resp;
    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = job->msg.source;
    resp.request_id = job->msg.request_id;
    resp.arg0 = pid;
    resp.arg1 = app_flags;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return pm_reply_to(pm_context_id, &job->reply, &resp);
}

/* The reply carries every record a package can declare, each name with its NUL,
 * so copying needs no truncation. */
_Static_assert(WASMOS_APP_MAX_DEPS == SPAWN_WATCH_DEPS_MAX,
               "a watched spawn reports the whole .wap dependency table");
_Static_assert(WASMOS_APP_DEP_NAME_MAX < SPAWN_WATCH_DEP_NAME_MAX,
               "a dependency name and its NUL fit wasmos_spawn_watch_dep_t.name");

/* Copies the child's [deps] into a watched spawn's reply fields. */
static void pm_watch_desc_fill_deps(wasmos_spawn_watch_desc_t* out, const wasmos_app_desc_t* desc) {
    __builtin_memset(out->deps, 0, sizeof(out->deps));
    for (uint32_t i = 0; i < desc->dep_count; ++i) {
        const wasmos_app_dep_t* dep = &desc->deps[i];
        wasmos_spawn_watch_dep_t* d = &out->deps[i];
        d->strength = dep->strength;
        d->kind = dep->kind;
        d->name_len = (uint8_t)dep->name_len;
        __builtin_memcpy(d->name, dep->name, dep->name_len);
    }
    out->dep_count = desc->dep_count;
}

/* The part of a watched spawn after the child exists, parked: grant its
 * capabilities, attach the two lifecycle messages, write the reply fields into
 * the caller's region and reply through *reply (the request's reservation, or
 * NULL for an ordinary send). Consumes `on_ready`/`on_exit` on every path, and
 * kills the child on any failure -- of a reply, only an unreserved one can
 * fail. The region is pinned again from the
 * request rather than kept: when the package was read first, the caller may
 * have released its buffer in the meantime. */
static int pm_spawn_watched_finish(uint32_t pm_context_id, const ipc_message_t* msg,
                                   ipc_owed_t** reply, uint32_t owner_context,
                                   wasmos_spawn_watch_desc_t* req, const pm_spawn_caps_t* caps,
                                   ipc_owed_t* on_ready, ipc_owed_t* on_exit,
                                   const wasmos_app_desc_t* desc, uint32_t pid) {
    pm_lent_region_t region;

    if ((uint32_t)msg->arg2 < sizeof(*req) ||
        pm_lent_region_pin(pm_context_id,
                           owner_context,
                           (uint32_t)msg->arg0,
                           BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                           (uint32_t)msg->arg1,
                           (uint32_t)msg->arg2,
                           &region) != WASMOS_ERR_NONE) {
        ipc_owed_cancel(on_ready);
        ipc_owed_cancel(on_exit);
        (void)process_kill(pid, WASMOS_ERR_PROC_SPAWN_BAD_DESC);
        (void)process_set_auto_reap(pid, 1);
        return WASMOS_ERR_PROC_SPAWN_BAD_DESC;
    }
    if (pm_apply_spawn_caps(pid, caps) != 0) {
        pm_lent_region_unpin(&region);
        ipc_owed_cancel(on_ready);
        ipc_owed_cancel(on_exit);
        (void)process_kill(pid, WASMOS_ERR_PROC_SPAWN_CAPS_APPLY);
        (void)process_set_auto_reap(pid, 1);
        return WASMOS_ERR_PROC_SPAWN_CAPS_APPLY;
    }

    /* The reply fields, while desc still points into the package. An empty
     * cause chain is the success the reply reports. */
    req->pid = pid;
    req->app_flags = desc->flags;
    pm_watch_desc_fill_deps(req, desc);
    req->error_flags = 0;
    __builtin_memset(req->error_chain, 0, sizeof(req->error_chain));

    if (process_set_watch(pid, on_ready, on_exit) != 0) {
        pm_lent_region_unpin(&region);
        ipc_owed_cancel(on_ready);
        ipc_owed_cancel(on_exit);
        (void)process_kill(pid, WASMOS_ERR_PROC_SPAWN_WATCH_ATTACH);
        (void)process_set_auto_reap(pid, 1);
        return WASMOS_ERR_PROC_SPAWN_WATCH_ATTACH;
    }
    (void)process_set_auto_reap(pid, 1);
    (void)pm_inherit_child_cwd(pm_context_id, owner_context, pid);
    __builtin_memcpy(region.ptr + __builtin_offsetof(wasmos_spawn_watch_desc_t, pid),
                     &req->pid,
                     sizeof(*req) - __builtin_offsetof(wasmos_spawn_watch_desc_t, pid));
    pm_lent_region_unpin(&region);

    ipc_message_t resp;
    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = pid;
    resp.arg1 = desc->flags;
    resp.arg2 = 0;
    resp.arg3 = 0;
    if (pm_reply_to(pm_context_id, reply, &resp) != 0) {
        (void)process_kill(pid, WASMOS_ERR_PROC_PM_REPLY_SEND);
        return WASMOS_ERR_PROC_PM_REPLY_SEND;
    }
    process_unpark_pid(pid);
    return 0;
}

/* Spawn from a path with the spawner watching (PROC_IPC_SPAWN_WATCHED):
 * arg0 = buffer_id of a transfer buffer the caller owns, arg1 = offset of the
 * wasmos_spawn_watch_desc_t in it, arg2 = size of the region the PM may use.
 * With SPAWN_WATCH_FLAG_MODULE the path is a boot module's app name and the
 * child is built from the module image, which needs no filesystem.
 *
 * Both lifecycle messages are reserved before the child exists and attached
 * before it first runs, so neither can be lost: no reservation, no child
 * (WATCH_NO_SPACE). The child is auto-reaped, which is what delivers
 * CHILD_EXITED as soon as it exits. Never ready-gates and never touches the
 * single g_pm.spawn slot.
 *
 * The reply is sent while the child is still parked, so on any endpoint it
 * precedes the child's CHILD_READY. A reply that cannot be sent kills the
 * parked child with exit status WASMOS_ERR_PROC_PM_REPLY_SEND; the spawner then
 * sees only its CHILD_EXITED, KILLED, carrying that status.
 *
 * A path is read by a deferred path job, and the reply then comes from
 * pm_spawn_watched_complete; a boot module is spawned and answered here. With
 * SPAWN_WATCH_FLAG_VERIFIED, which only a path spawn takes, the package read
 * must verify as SYSTEM or PUBLISHER (pm_spawn_from_buffer, NOT_VERIFIED).
 *
 * Returns 0 once the reply is sent or the read has started, or a packed
 * WASMOS_ERR_PROC_SPAWN_* code with no child left behind; a failure with a
 * cause beneath that code leaves the chain in `err`. */
static int pm_spawn_watched_start(uint32_t pm_context_id, const ipc_message_t* msg,
                                  wasmos_error_t* err) {
    uint32_t owner_context = 0;
    uint32_t notify_owner = 0;
    uint32_t region_off = (uint32_t)msg->arg1;
    uint32_t region_size = (uint32_t)msg->arg2;
    process_t* caller = 0;
    pm_lent_region_t region;
    wasmos_spawn_watch_desc_t req;
    char path[SPAWN_WATCH_PATH_MAX + 1];
    char cli_args[SPAWN_WATCH_ARGS_MAX + 1];
    uint8_t caps_bytes[WASMOS_SPAWN_CAPS_V2_SIZE(
        WASMOS_REGION_LIMIT, PM_DMA_WINDOW_LIMIT, WASMOS_IRQ_GRANT_LIMIT)];
    pm_spawn_caps_t caps = {0};
    ipc_owed_t* on_ready = 0;
    ipc_owed_t* on_exit = 0;
    wasmos_app_desc_t desc;
    uint32_t pid = 0;
    uint8_t from_module = 0;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_SPAWN_BAD_ENDPOINT;
    }
    caller = process_find_by_context(owner_context);
    if (!caller) {
        return WASMOS_ERR_PROC_SPAWN_NO_CALLER;
    }
    uint32_t requester_cap_mask = pm_requester_cap_mask(caller->pid);
    /* The descriptor is the caller's, lent READ|WRITE (opcodes.yaml); it is
     * pinned only while the request is copied out of it. */
    if (region_size < sizeof(req) || pm_lent_region_pin(pm_context_id,
                                                        owner_context,
                                                        (uint32_t)msg->arg0,
                                                        BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                                                        region_off,
                                                        region_size,
                                                        &region) != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_SPAWN_BAD_DESC;
    }
    /* One copy of the request: the caller can write its buffer at any time, so
     * every check below is made on bytes it can no longer change. */
    __builtin_memcpy(&req, region.ptr, sizeof(req));
    if (req.version != SPAWN_WATCH_DESC_VERSION || req.path_len == 0 ||
        req.path_len > SPAWN_WATCH_PATH_MAX || req.args_len > SPAWN_WATCH_ARGS_MAX ||
        (uint64_t)req.path_off + req.path_len > region_size ||
        (uint64_t)req.args_off + req.args_len > region_size || req.caps_len > sizeof(caps_bytes) ||
        (uint64_t)req.caps_off + req.caps_len > region_size ||
        (req.flags & ~(uint32_t)(SPAWN_WATCH_FLAG_MODULE | SPAWN_WATCH_FLAG_CAP_LIMIT |
                                 SPAWN_WATCH_FLAG_VERIFIED)) != 0u ||
        ((req.flags & SPAWN_WATCH_FLAG_CAP_LIMIT) == 0u && req.cap_limit != 0u)) {
        pm_lent_region_unpin(&region);
        return WASMOS_ERR_PROC_SPAWN_BAD_DESC;
    }
    if (req.caps_len > 0u) {
        __builtin_memcpy(caps_bytes, region.ptr + req.caps_off, req.caps_len);
    }
    __builtin_memcpy(path, region.ptr + req.path_off, req.path_len);
    path[req.path_len] = '\0';
    __builtin_memcpy(cli_args, region.ptr + req.args_off, req.args_len);
    cli_args[req.args_len] = '\0';
    pm_lent_region_unpin(&region);

    /* A boot module is spawned from its in-memory image, so it needs no
     * filesystem: this is how the services the filesystem itself depends on are
     * started. pm_spawn_module takes neither arguments nor a tty pin. */
    from_module = (req.flags & SPAWN_WATCH_FLAG_MODULE) != 0u;
    /* VERIFIED guards a package read from a file that may have changed since
     * it was shown; a boot module is the boot image's and was shown nothing. */
    if (from_module &&
        (req.args_len != 0u || req.tty != 0u || (req.flags & SPAWN_WATCH_FLAG_VERIFIED) != 0u)) {
        return WASMOS_ERR_PROC_SPAWN_BAD_DESC;
    }
    if (!from_module && g_pm.fs_endpoint == IPC_ENDPOINT_NONE) {
        return WASMOS_ERR_PROC_SPAWN_BAD_PATH;
    }
    if (req.caps_len > 0u && pm_caps_from_v2(caps_bytes, req.caps_len, &caps) != 0) {
        return WASMOS_ERR_PROC_SPAWN_BAD_CAPS;
    }
    pm_caps_refusal_t caps_refusal = pm_caps_refusal(owner_context, &caps);
    if (caps_refusal == PM_CAPS_NOT_AUTHORIZED) {
        return WASMOS_ERR_PROC_SPAWN_GRANT_NOT_AUTHORIZED;
    }
    if (caps_refusal == PM_CAPS_KERNEL_OWNED) {
        return WASMOS_ERR_PROC_SPAWN_KERNEL_OWNED_DEVICE;
    }

    if (ipc_endpoint_owner(req.notify_endpoint, &notify_owner) != IPC_OK ||
        notify_owner != owner_context) {
        return WASMOS_ERR_PROC_SPAWN_NOTIFY_NOT_OWNED;
    }
    if (ipc_owed_reserve(
            req.notify_endpoint, g_pm.proc_endpoint, PROC_IPC_CHILD_READY, &on_ready) != IPC_OK ||
        ipc_owed_reserve(
            req.notify_endpoint, g_pm.proc_endpoint, PROC_IPC_CHILD_EXITED, &on_exit) != IPC_OK) {
        ipc_owed_cancel(on_ready);
        return WASMOS_ERR_PROC_SPAWN_WATCH_NO_SPACE;
    }

    if (from_module) {
        uint32_t index = wasmos_app_boot_module_index(g_pm.boot_info, path, req.path_len);
        const boot_module_t* mod = pm_module_at(index);
        if (!mod) {
            ipc_owed_cancel(on_ready);
            ipc_owed_cancel(on_exit);
            return WASMOS_ERR_PROC_SPAWN_NO_MODULE;
        }
        /* desc points into the module image, which lives as long as the kernel. */
        if (wasmos_app_parse((const uint8_t*)(uintptr_t)mod->base, (uint32_t)mod->size, &desc) !=
            0) {
            ipc_owed_cancel(on_ready);
            ipc_owed_cancel(on_exit);
            return WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
        }
        if (!pm_spawn_caps_within_limit(&desc, &req)) {
            ipc_owed_cancel(on_ready);
            ipc_owed_cancel(on_exit);
            return WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE;
        }
        int spawn_rc = pm_spawn_module(caller->pid, requester_cap_mask, index, &pid);
        if (spawn_rc != 0) {
            ipc_owed_cancel(on_ready);
            ipc_owed_cancel(on_exit);
            return pm_spawn_error(
                err, spawn_rc, WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED, pm_origin(pm_context_id));
        }
    } else {
        pm_path_job_t* job = pm_path_job_new();
        if (!job) {
            ipc_owed_cancel(on_ready);
            ipc_owed_cancel(on_exit);
            return WASMOS_ERR_PROC_SPAWN_NO_PM_FSBUF;
        }
        job->kind = PM_PATH_JOB_SPAWN_WATCHED;
        job->msg = *msg;
        job->owner_context = owner_context;
        job->parent_pid = caller->pid;
        job->requester_cap_mask = requester_cap_mask;
        memcpy(job->path, path, req.path_len + 1u);
        job->path_len = req.path_len;
        memcpy(job->args, cli_args, req.args_len + 1u);
        job->args_len = req.args_len;
        job->watch = req;
        job->caps = caps;
        job->on_ready = on_ready;
        job->on_exit = on_exit;
        if (pm_path_job_start_read(pm_context_id, job) != 0) {
            ipc_owed_cancel(on_ready);
            ipc_owed_cancel(on_exit);
            job->on_ready = 0;
            job->on_exit = 0;
            pm_path_job_free(job);
            return WASMOS_ERR_PROC_SPAWN_FS_READ;
        }
        job->reply = pm_reply_take();
        return 0;
    }
    return pm_spawn_watched_finish(
        pm_context_id, msg, &g_pm.reply, owner_context, &req, &caps, on_ready, on_exit, &desc, pid);
}

/* Writes a failed watched spawn's cause chain into the caller's descriptor, so
 * the PROC_IPC_ERROR that follows has more than its one code to say
 * (wasmos_spawn_watch_desc_t.error_flags/error_chain; doc 34, Result
 * representation). `err` names the cause when the step had one; otherwise the
 * chain is `code` alone. Written into any descriptor of the current version in
 * a region the caller still lends PM READ|WRITE (pm_lent_region_pin), whatever
 * step refused it; any other keeps its bytes, and the caller reads its empty
 * chain as "arg1 is all there is". */
static void pm_spawn_watched_report(uint32_t pm_context_id, const ipc_message_t* msg,
                                    const wasmos_error_t* err, int32_t code) {
    uint32_t owner_context = 0;
    uint32_t version = 0;
    pm_lent_region_t region;
    wasmos_error_t chain;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK ||
        (uint32_t)msg->arg2 < sizeof(wasmos_spawn_watch_desc_t) ||
        pm_lent_region_pin(pm_context_id,
                           owner_context,
                           (uint32_t)msg->arg0,
                           BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                           (uint32_t)msg->arg1,
                           (uint32_t)msg->arg2,
                           &region) != WASMOS_ERR_NONE) {
        return;
    }
    __builtin_memcpy(&version, region.ptr, sizeof(version));
    if (version != SPAWN_WATCH_DESC_VERSION) {
        pm_lent_region_unpin(&region);
        return;
    }
    if (err && err->chain[0].domain != 0) {
        chain = *err;
    } else {
        wasmos_error_set(
            &chain, WASMOS_ERR_DOMAIN_OF(code), WASMOS_ERR_CODE_OF(code), pm_origin(pm_context_id));
    }
    __builtin_memcpy(region.ptr + __builtin_offsetof(wasmos_spawn_watch_desc_t, error_flags),
                     &chain.flags,
                     sizeof(chain.flags));
    __builtin_memcpy(region.ptr + __builtin_offsetof(wasmos_spawn_watch_desc_t, error_chain),
                     chain.chain,
                     sizeof(chain.chain));
    pm_lent_region_unpin(&region);
}

int pm_handle_spawn_watched(uint32_t pm_context_id, const ipc_message_t* msg) {
    wasmos_error_t err;
    wasmos_error_init(&err);
    int rc = pm_spawn_watched_start(pm_context_id, msg, &err);
    if (rc != 0) {
        pm_spawn_watched_report(pm_context_id, msg, &err, rc);
    }
    return rc;
}

/* Completes a path-named PROC_IPC_SPAWN_WATCHED once its package is in
 * job->data. The reserved lifecycle messages pass to pm_spawn_watched_finish,
 * which disposes of them on every path. */
static int pm_spawn_watched_complete(uint32_t pm_context_id, pm_path_job_t* job) {
    wasmos_app_desc_t desc;
    uint32_t pid = 0;
    int sfb_rc = WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE;
    ipc_owed_t* on_ready = job->on_ready;
    ipc_owed_t* on_exit = job->on_exit;

    job->on_ready = 0;
    job->on_exit = 0;
    if (wasmos_app_parse(job->data, job->size, &desc) == 0) {
        sfb_rc = pm_spawn_caps_within_limit(&desc, &job->watch)
                     ? 0
                     : WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE;
    }
    if (sfb_rc == 0) {
        sfb_rc = pm_spawn_from_buffer(job->parent_pid,
                                      job->requester_cap_mask,
                                      job->data,
                                      job->size,
                                      job->args_len > 0u ? job->args : 0,
                                      job->args_len,
                                      job->watch.tty,
                                      &job->libs,
                                      (job->watch.flags & SPAWN_WATCH_FLAG_VERIFIED) != 0u,
                                      pm_path_job_broker_tag(job),
                                      &pid);
    }
    if (sfb_rc != 0) {
        ipc_owed_cancel(on_ready);
        ipc_owed_cancel(on_exit);
        return pm_spawn_error(&job->watch_error,
                              sfb_rc,
                              WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED,
                              pm_origin(pm_context_id));
    }
    /* desc points into job->data, which the job keeps until it is freed. */
    return pm_spawn_watched_finish(pm_context_id,
                                   &job->msg,
                                   &job->reply,
                                   job->owner_context,
                                   &job->watch,
                                   &job->caps,
                                   on_ready,
                                   on_exit,
                                   &desc,
                                   pid);
}

/* What a boot module declares about itself: its capability flags, its declared
 * register windows, and whether the early storage path depends on it
 * (PROC_IPC_MODULE_META_DESC).  arg0 = module index.
 *
 * The answer is written into a transfer buffer the caller owns (arg2 = its
 * buffer_id, arg3 = the offset to write at), because the declared region list is
 * variable-length and does not fit in four reply words.
 *
 * Returns 0 once the PROC_IPC_RESP is sent, or a packed WASMOS_ERR_PROC_PM_*
 * code -- META_LOOKUP for an unknown module index, META_NOT_DRIVER for a module
 * without the driver flag, CALLER_FSBUF for a buffer that cannot hold the
 * descriptor at the requested offset. */
/* What a driver package declares about itself, as both metadata requests report
 * it: its DEVMGR capability bits, storage-bootstrap flag, register windows and
 * DMA budget (the dma.buffer capability's flags, in pages). */
static void pm_module_meta_fill(const wasmos_app_desc_t* desc, wasmos_module_meta_desc_t* out) {
    __builtin_memset(out, 0, sizeof(*out));
    out->version = WASMOS_MODULE_META_DESC_VERSION;
    out->storage_bootstrap = ((desc->flags & WASMOS_APP_FLAG_STORAGE_BOOTSTRAP) != 0) ? 1u : 0u;
    out->cap_flags = wasmos_app_driver_cap_flags(desc);
    out->region_count = desc->region_count;
    for (uint32_t i = 0; i < desc->region_count && i < WASMOS_MODULE_META_MAX_REGIONS; ++i) {
        out->regions[i].kind = desc->regions[i].kind;
        out->regions[i].bar_index = desc->regions[i].bar_index;
        out->regions[i].first = desc->regions[i].first;
        out->regions[i].last = desc->regions[i].last;
    }
    out->dma_budget_pages = wasmos_app_dma_budget_pages(desc);
}

int pm_handle_module_meta_desc(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    process_t* caller = 0;
    wasmos_app_desc_t desc;
    wasmos_module_meta_desc_t out;
    uint32_t offset = (uint32_t)msg->arg3;
    ipc_message_t resp;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    caller = process_find_by_context(owner_context);
    if (!caller) {
        return WASMOS_ERR_PROC_PM_NO_CALLER;
    }
    if (wasmos_app_module_desc(g_pm.boot_info, (uint32_t)msg->arg0, &desc) != 0) {
        return WASMOS_ERR_PROC_PM_META_LOOKUP;
    }
    if ((desc.flags & WASMOS_APP_FLAG_DRIVER) == 0) {
        return WASMOS_ERR_PROC_PM_META_NOT_DRIVER;
    }

    pm_module_meta_fill(&desc, &out);
    /* The caller's buffer (arg2) receives the record at `offset`; the caller
     * must own it or hold WRITE on it (pm_client_buffer_write). */
    if (pm_client_buffer_write(
            owner_context, (uint32_t)msg->arg2, offset, (uint32_t)sizeof(out), &out) !=
        WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }

    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = (int32_t)sizeof(out);
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return pm_reply(pm_context_id, &resp);
}

/* Resolves a module by initfs PATH rather than index (PROC_IPC_MODULE_META_PATH)
 * and replies with arg0 = module index, arg1 = app flags, arg2 = driver cap
 * flags.  arg0 = a raw user VA for the path (0 to use a transfer buffer
 * instead), arg1 = (caller_buffer_id << 12) | path_len, arg2 = the source.
 *
 * Only PROC_MODULE_SOURCE_INITFS is implemented; PROC_MODULE_SOURCE_FS and any
 * other value are both refused with WASMOS_ERR_PROC_PM_META_BAD_SOURCE.  Unlike
 * the other meta handlers this does NOT require the module to be a driver — it
 * is the lookup that tells a caller what a path contains.  path_len must be
 * under 96. */
int pm_handle_module_meta_path(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    process_t* caller = 0;
    char path[96];
    uint32_t path_ptr = (uint32_t)msg->arg0;
    uint32_t path_len = (uint32_t)msg->arg1 & 0xFFFu;
    uint32_t caller_buffer_id = (uint32_t)msg->arg1 >> 12;
    uint32_t source = (uint32_t)msg->arg2;
    wasmos_app_desc_t desc;
    uint32_t module_index = 0xFFFFFFFFu;
    uint32_t cap_flags = 0;
    ipc_message_t resp;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    caller = process_find_by_context(owner_context);
    if (!caller) {
        return WASMOS_ERR_PROC_PM_NO_CALLER;
    }
    if (path_len == 0 || path_len >= sizeof(path)) {
        return WASMOS_ERR_PROC_PM_BAD_PATH;
    }
    if (path_ptr == 0) {
        if (pm_client_buffer_read(owner_context, caller_buffer_id, 0u, path_len, path) !=
            WASMOS_ERR_NONE) {
            return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
        }
    } else {
        if (mm_user_read(owner_context, path, (uint64_t)path_ptr, path_len) != 0) {
            return WASMOS_ERR_PROC_PM_USER_COPY;
        }
    }
    path[path_len] = '\0';
    if (source == PROC_MODULE_SOURCE_INITFS) {
        if (wasmos_app_module_desc_by_initfs_path(g_pm.boot_info, path, &module_index, &desc) !=
            0) {
            return WASMOS_ERR_PROC_PM_META_LOOKUP;
        }
    } else if (source == PROC_MODULE_SOURCE_FS) {
        return WASMOS_ERR_PROC_PM_META_BAD_SOURCE;
    } else {
        return WASMOS_ERR_PROC_PM_META_BAD_SOURCE;
    }

    cap_flags = wasmos_app_driver_cap_flags(&desc);
    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = module_index;
    resp.arg1 = desc.flags;
    resp.arg2 = cap_flags;
    resp.arg3 = 0;
    return pm_reply(pm_context_id, &resp);
}

/* The request fields every path query's descriptor starts with
 * (wasmos_module_meta_file_desc_t, wasmos_app_verify_desc_t,
 * wasmos_signed_file_desc_t, whose fourth word is the kind it expects). */
typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t path_off;
    uint32_t path_len;
    uint32_t reserved0;
} pm_path_query_head_t;

_Static_assert(__builtin_offsetof(wasmos_module_meta_file_desc_t, version) == 0u &&
                   __builtin_offsetof(wasmos_module_meta_file_desc_t, path_off) == 4u &&
                   __builtin_offsetof(wasmos_module_meta_file_desc_t, path_len) == 8u &&
                   __builtin_offsetof(wasmos_module_meta_file_desc_t, reserved0) == 12u,
               "wasmos_module_meta_file_desc_t starts with pm_path_query_head_t");
_Static_assert(__builtin_offsetof(wasmos_app_verify_desc_t, version) == 0u &&
                   __builtin_offsetof(wasmos_app_verify_desc_t, path_off) == 4u &&
                   __builtin_offsetof(wasmos_app_verify_desc_t, path_len) == 8u &&
                   __builtin_offsetof(wasmos_app_verify_desc_t, reserved0) == 12u,
               "wasmos_app_verify_desc_t starts with pm_path_query_head_t");
_Static_assert(__builtin_offsetof(wasmos_signed_file_desc_t, version) == 0u &&
                   __builtin_offsetof(wasmos_signed_file_desc_t, path_off) == 4u &&
                   __builtin_offsetof(wasmos_signed_file_desc_t, path_len) == 8u &&
                   __builtin_offsetof(wasmos_signed_file_desc_t, kind) == 12u,
               "wasmos_signed_file_desc_t starts with pm_path_query_head_t");

/* Starts a path query: a request whose answer is about the file at a path
 * (META_FILE, APP_VERIFY, SIGNED_FILE), read through fs-manager as a path
 * spawn reads it. Its descriptor of `desc_size` bytes, starting with a
 * pm_path_query_head_t of version `version`, and its path live in the caller's
 * region, which the caller owns and has lent READ|WRITE. The descriptor is
 * copied out once, validated, and that copy is what the job keeps (job->meta,
 * job->verify or job->signed_file, by `kind`), so the client cannot change it
 * after the check. Returns 0 once the read is under way, or the code to refuse
 * the request with: `bad_desc` for a descriptor of another version, a path
 * that is empty, too long or outside the region, or a SIGNED_FILE data area
 * that overlaps the descriptor or runs outside the region. */
static int pm_path_query_start(uint32_t pm_context_id, const ipc_message_t* msg, uint8_t kind,
                               uint32_t version, uint32_t desc_size, int bad_desc,
                               int read_failed) {
    uint32_t owner_context = 0;
    uint32_t region_off = (uint32_t)msg->arg1;
    uint32_t region_size = (uint32_t)msg->arg2;
    pm_lent_region_t region;
    union {
        pm_path_query_head_t head;
        wasmos_module_meta_file_desc_t meta;
        wasmos_app_verify_desc_t verify;
        wasmos_signed_file_desc_t signed_file;
    } req;
    pm_path_job_t* job = 0;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK ||
        !process_find_by_context(owner_context)) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (pm_lent_region_pin(pm_context_id,
                           owner_context,
                           (uint32_t)msg->arg0,
                           BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                           region_off,
                           region_size,
                           &region) != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    if (desc_size > sizeof(req) || region_size < desc_size) {
        pm_lent_region_unpin(&region);
        return bad_desc;
    }
    __builtin_memcpy(&req, region.ptr, desc_size);
    const pm_path_query_head_t head = req.head;
    if (head.version != version || head.path_len == 0u || head.path_len > SPAWN_WATCH_PATH_MAX ||
        head.path_off < desc_size ||
        (uint64_t)head.path_off + head.path_len > (uint64_t)region_size) {
        pm_lent_region_unpin(&region);
        return bad_desc;
    }
    if (kind == PM_PATH_JOB_SIGNED_FILE &&
        (req.signed_file.data_off < desc_size ||
         (uint64_t)req.signed_file.data_off + req.signed_file.data_cap > (uint64_t)region_size)) {
        pm_lent_region_unpin(&region);
        return bad_desc;
    }
    if (g_pm.fs_endpoint == IPC_ENDPOINT_NONE) {
        pm_lent_region_unpin(&region);
        return WASMOS_ERR_PROC_PM_FS_UNAVAILABLE;
    }
    job = pm_path_job_new();
    if (!job) {
        pm_lent_region_unpin(&region);
        return WASMOS_ERR_PROC_PM_NO_PM_FSBUF;
    }
    job->kind = kind;
    job->msg = *msg;
    job->owner_context = owner_context;
    if (kind == PM_PATH_JOB_META_FILE) {
        job->meta = req.meta;
    } else if (kind == PM_PATH_JOB_SIGNED_FILE) {
        job->signed_file = req.signed_file;
    } else {
        job->verify = req.verify;
    }
    __builtin_memcpy(job->path, region.ptr + head.path_off, head.path_len);
    pm_lent_region_unpin(&region);
    job->path[head.path_len] = '\0';
    job->path_len = head.path_len;
    if (pm_path_job_start_read(pm_context_id, job) != 0) {
        pm_path_job_free(job);
        return read_failed;
    }
    job->reply = pm_reply_take();
    return 0;
}

/* What the package at a filesystem path declares about itself
 * (PROC_IPC_MODULE_META_FILE): read through fs-manager as a path spawn reads
 * it, parsed by the same package parser, and reported as the
 * wasmos_module_meta_desc_t PROC_IPC_MODULE_META_DESC gives for a boot module.
 * device-manager needs it to resolve the windows a driver on /wasmos declares,
 * which it cannot do from the boot image. The descriptor and its path live in
 * the caller's buffer, which the caller owns and has lent READ|WRITE. */
int pm_handle_module_meta_file(uint32_t pm_context_id, const ipc_message_t* msg) {
    return pm_path_query_start(pm_context_id,
                               msg,
                               PM_PATH_JOB_META_FILE,
                               MODULE_META_FILE_DESC_VERSION,
                               (uint32_t)sizeof(wasmos_module_meta_file_desc_t),
                               WASMOS_ERR_PROC_PM_META_BAD_DESC,
                               WASMOS_ERR_PROC_PM_META_LOOKUP);
}

/* How far the kernel trusts the package at a filesystem path
 * (PROC_IPC_APP_VERIFY): read through fs-manager as a path spawn reads it and
 * judged by wasmos_app_trust, the check every start makes, without starting it
 * or logging the refusal a start of an altered package logs. Any process may ask about any path:
 * the answer is what a spawn of that path would decide, which the caller could learn by spawning
 * it. The descriptor and its path live in the caller's buffer, which the caller owns and has lent
 * READ|WRITE. */
int pm_handle_app_verify(uint32_t pm_context_id, const ipc_message_t* msg) {
    return pm_path_query_start(pm_context_id,
                               msg,
                               PM_PATH_JOB_APP_VERIFY,
                               APP_VERIFY_DESC_VERSION,
                               (uint32_t)sizeof(wasmos_app_verify_desc_t),
                               WASMOS_ERR_PROC_PM_VERIFY_BAD_DESC,
                               WASMOS_ERR_PROC_PM_VERIFY_READ);
}

/* The payload of the signed file at a filesystem path
 * (PROC_IPC_SIGNED_FILE_READ): read through fs-manager as a path spawn reads
 * it, checked and verified by wasmos_signed_file_verify with the keys packages
 * are checked with, and copied into the caller's data area, so what the caller
 * uses is exactly what was verified. Any process may ask about any path: the
 * file is as readable through fs-manager as the answer says. The descriptor,
 * its path and its data area live in the caller's buffer, which the caller
 * owns and has lent READ|WRITE. */
int pm_handle_signed_file_read(uint32_t pm_context_id, const ipc_message_t* msg) {
    return pm_path_query_start(pm_context_id,
                               msg,
                               PM_PATH_JOB_SIGNED_FILE,
                               SIGNED_FILE_DESC_VERSION,
                               (uint32_t)sizeof(wasmos_signed_file_desc_t),
                               WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_DESC,
                               WASMOS_ERR_PROC_PM_SIGNED_FILE_READ);
}

/* An asset of a running process's package (PROC_IPC_APP_ASSET), copied into
 * the caller's region verbatim: the process manager never decodes it, since it
 * runs in ring 0 and the package may be unsigned. The package is the blob the
 * process's slot keeps for its whole life: a boot module, valid for the life of
 * the kernel, or frames PM owns until the reap. The reap may release the slot
 * from another CPU, so the slot is looked up under g_pm_apps_lock and an owned
 * blob's frames are pinned there (a frame reference outlives the slot's free);
 * the parse and the copy run outside the lock. The caller's region is pinned
 * for the same reason (pm_lent_region_pin), and only a buffer the caller lent
 * PM READ|WRITE is written. */
int pm_handle_app_asset(uint32_t pm_context_id, const ipc_message_t* msg) {
    uint32_t owner_context = 0;
    const uint32_t region_off = (uint32_t)msg->arg1;
    const uint32_t region_size = (uint32_t)msg->arg2;
    pm_lent_region_t region;
    wasmos_app_asset_desc_t req;
    char name[WASMOS_APP_ASSET_NAME_MAX];
    const uint8_t* blob = 0;
    uint32_t blob_size = 0;
    uint64_t blob_phys = 0;
    uint64_t blob_pages = 0;
    wasmos_app_desc_t desc;
    wasmos_app_asset_view_t view;
    int rc = 0;
    list_iter_t it;

    if (ipc_endpoint_owner(msg->source, &owner_context) != IPC_OK ||
        !process_find_by_context(owner_context)) {
        return WASMOS_ERR_PROC_PM_BAD_ENDPOINT;
    }
    if (pm_lent_region_pin(pm_context_id,
                           owner_context,
                           (uint32_t)msg->arg0,
                           BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                           region_off,
                           region_size,
                           &region) != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    if (region_size < sizeof(req)) {
        pm_lent_region_unpin(&region);
        return WASMOS_ERR_PROC_PM_ASSET_BAD_DESC;
    }
    /* Read once: the caller can change its buffer at any time, so only these
     * copies are checked and used. */
    __builtin_memcpy(&req, region.ptr, sizeof(req));
    if (req.version != WASMOS_APP_ASSET_DESC_VERSION || req.name_len == 0u ||
        req.name_len > WASMOS_APP_ASSET_NAME_MAX ||
        (uint64_t)req.name_off + req.name_len > (uint64_t)region_size ||
        (uint64_t)req.data_off + req.data_cap > (uint64_t)region_size) {
        pm_lent_region_unpin(&region);
        return WASMOS_ERR_PROC_PM_ASSET_BAD_DESC;
    }
    __builtin_memcpy(name, region.ptr + req.name_off, req.name_len);

    /* pid 0 is a slot being released (pm_app_release_slot clears it first). */
    ksync_spinlock_lock(&g_pm_apps_lock);
    for (pm_app_state_t* slot = (pm_app_state_t*)list_first(&g_pm.apps, &it); slot && req.pid != 0u;
         slot = (pm_app_state_t*)list_next(&it)) {
        if (!slot->in_use || slot->pid != req.pid || !slot->blob) {
            continue;
        }
        blob = slot->blob;
        blob_size = slot->blob_size;
        if (slot->owned_blob_storage_phys != 0u && slot->owned_blob_storage_pages != 0u) {
            blob_phys = slot->owned_blob_storage_phys;
            blob_pages = slot->owned_blob_storage_pages;
            pfa_pin_pages(blob_phys, blob_pages);
        }
        break;
    }
    ksync_spinlock_unlock(&g_pm_apps_lock);

    if (!blob || wasmos_app_parse(blob, blob_size, &desc) != 0) {
        rc = WASMOS_ERR_PROC_PM_ASSET_NO_PACKAGE;
    } else if (wasmos_app_asset_find(&desc, name, req.name_len, &view) != 0) {
        rc = WASMOS_ERR_PROC_PM_ASSET_NOT_FOUND;
    } else {
        req.size = view.size;
        if (view.size > req.data_cap) {
            rc = WASMOS_ERR_PROC_PM_ASSET_TOO_LARGE;
        } else {
            req.format = view.format;
            __builtin_memcpy(region.ptr + req.data_off, view.data, view.size);
        }
    }
    if (blob_pages != 0u) {
        pfa_free_pages(blob_phys, blob_pages);
    }
    if (rc == 0 || rc == WASMOS_ERR_PROC_PM_ASSET_TOO_LARGE) {
        __builtin_memcpy(region.ptr, &req, sizeof(req));
    }
    pm_lent_region_unpin(&region);
    if (rc != 0) {
        return rc;
    }

    ipc_message_t resp;
    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = msg->source;
    resp.request_id = msg->request_id;
    resp.arg0 = (int32_t)req.size;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return pm_reply(pm_context_id, &resp);
}

/* Completes a PROC_IPC_MODULE_META_FILE once the package is in job->data:
 * writes the descriptor back into the caller's region, looked up again because
 * the caller may have released it while the package was read, and replies. */
static int pm_module_meta_file_complete(uint32_t pm_context_id, pm_path_job_t* job) {
    uint32_t region_off = (uint32_t)job->msg.arg1;
    uint32_t region_size = (uint32_t)job->msg.arg2;
    wasmos_app_desc_t desc;
    ipc_message_t resp;
    pm_lent_region_t region;

    if (wasmos_app_parse(job->data, job->size, &desc) != 0) {
        return WASMOS_ERR_PROC_PM_META_LOOKUP;
    }
    if ((desc.flags & WASMOS_APP_FLAG_DRIVER) == 0) {
        return WASMOS_ERR_PROC_PM_META_NOT_DRIVER;
    }
    if (region_size < sizeof(job->meta) ||
        pm_lent_region_pin(pm_context_id,
                           job->owner_context,
                           (uint32_t)job->msg.arg0,
                           BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                           region_off,
                           region_size,
                           &region) != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    /* desc points into job->data, so fill before the job is freed. */
    pm_module_meta_fill(&desc, &job->meta.meta);
    __builtin_memcpy(region.ptr, &job->meta, sizeof(job->meta));
    pm_lent_region_unpin(&region);

    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = job->msg.source;
    resp.request_id = job->msg.request_id;
    resp.arg0 = (int32_t)sizeof(job->meta.meta);
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return pm_reply_to(pm_context_id, &job->reply, &resp);
}

/* Completes a PROC_IPC_APP_VERIFY once the package is in job->data: judges it
 * with wasmos_app_trust, writes the reply fields into the caller's region,
 * looked up again because the caller may have released it while the package
 * was read, and replies with the trust level. */
static int pm_app_verify_complete(uint32_t pm_context_id, pm_path_job_t* job) {
    wasmos_app_desc_t desc;
    ipc_message_t resp;
    pm_lent_region_t region;

    if (wasmos_app_parse(job->data, job->size, &desc) != 0) {
        return WASMOS_ERR_PROC_PM_VERIFY_NOT_PACKAGE;
    }
    job->verify.trust = wasmos_app_trust(&desc);
    job->verify.size = job->size;
    __builtin_memset(job->verify.key_id, 0, sizeof(job->verify.key_id));
    if (job->verify.trust != WASMOS_APP_TRUST_UNSIGNED) {
        __builtin_memcpy(job->verify.key_id, desc.signature_key_id, sizeof(job->verify.key_id));
    }
    if ((uint32_t)job->msg.arg2 < sizeof(job->verify) ||
        pm_lent_region_pin(pm_context_id,
                           job->owner_context,
                           (uint32_t)job->msg.arg0,
                           BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                           (uint32_t)job->msg.arg1,
                           (uint32_t)job->msg.arg2,
                           &region) != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    __builtin_memcpy(region.ptr, &job->verify, sizeof(job->verify));
    pm_lent_region_unpin(&region);

    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = job->msg.source;
    resp.request_id = job->msg.request_id;
    resp.arg0 = (int32_t)job->verify.trust;
    resp.arg1 = 0;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return pm_reply_to(pm_context_id, &job->reply, &resp);
}

/* Completes a PROC_IPC_SIGNED_FILE_READ once the file is in job->data:
 * checks and verifies it (wasmos_signed_file_verify), then, in the caller's
 * region, looked up again because the caller may have released it while the
 * file was read, copies the verified payload into the data area and the reply
 * fields into the descriptor, and replies with the trust level and the
 * payload's size. A payload larger than the data area fills payload_size
 * alone and fails SIGNED_FILE_TOO_LARGE. */
static int pm_signed_file_complete(uint32_t pm_context_id, pm_path_job_t* job) {
    wasmos_signed_file_view_t view;
    ipc_message_t resp;
    pm_lent_region_t region;
    wasmos_signed_file_desc_t* d = &job->signed_file;

    int rc = wasmos_signed_file_verify(job->data, job->size, d->kind, &view);
    if (rc != 0) {
        return rc;
    }
    if ((uint32_t)job->msg.arg2 < sizeof(*d) ||
        pm_lent_region_pin(pm_context_id,
                           job->owner_context,
                           (uint32_t)job->msg.arg0,
                           BUFFER_BORROW_READ | BUFFER_BORROW_WRITE,
                           (uint32_t)job->msg.arg1,
                           (uint32_t)job->msg.arg2,
                           &region) != WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    d->payload_size = view.payload_size;
    if (view.payload_size > d->data_cap) {
        rc = WASMOS_ERR_PROC_PM_SIGNED_FILE_TOO_LARGE;
    } else {
        d->trust = view.trust;
        __builtin_memcpy(d->key_id, view.key_id, sizeof(d->key_id));
        /* data_off and data_cap were checked against the region when the
         * request arrived (pm_path_query_start). */
        __builtin_memcpy(region.ptr + d->data_off, view.payload, view.payload_size);
    }
    __builtin_memcpy(region.ptr, d, sizeof(*d));
    pm_lent_region_unpin(&region);
    if (rc != 0) {
        return rc;
    }

    resp.type = PROC_IPC_RESP;
    resp.source = g_pm.proc_endpoint;
    resp.destination = job->msg.source;
    resp.request_id = job->msg.request_id;
    resp.arg0 = (int32_t)d->trust;
    resp.arg1 = (int32_t)d->payload_size;
    resp.arg2 = 0;
    resp.arg3 = 0;
    return pm_reply_to(pm_context_id, &job->reply, &resp);
}

/* 1 for a job that answers a question about a file (META_FILE, APP_VERIFY,
 * SIGNED_FILE) rather than spawning it: any live process may ask, and the
 * file is never classified as an executable format. */
static int pm_path_job_is_query(const pm_path_job_t* job) {
    return job->kind == PM_PATH_JOB_META_FILE || job->kind == PM_PATH_JOB_APP_VERIFY ||
           job->kind == PM_PATH_JOB_SIGNED_FILE;
}

/* The code a failed path resolution answers with: what each request reported
 * when it resolved its path synchronously. PROC_IPC_SPAWN_PATH_SYNC reports
 * every resolution failure as PATH_RESOLVE; META_FILE as META_LOOKUP. */
static int pm_path_job_resolve_code(const pm_path_job_t* job, int code) {
    if (job->kind == PM_PATH_JOB_SPAWN_SYNC) {
        return WASMOS_ERR_PROC_PM_PATH_RESOLVE;
    }
    if (job->kind == PM_PATH_JOB_META_FILE) {
        return WASMOS_ERR_PROC_PM_META_LOOKUP;
    }
    if (job->kind == PM_PATH_JOB_APP_VERIFY) {
        return WASMOS_ERR_PROC_PM_VERIFY_READ;
    }
    if (job->kind == PM_PATH_JOB_SIGNED_FILE) {
        return WASMOS_ERR_PROC_PM_SIGNED_FILE_READ;
    }
    return code;
}

/* A `#!` script names its interpreter through a broker plan: the broker reads
 * the script from the PM's transfer buffer and answers with the host executor's
 * path and arguments, which replace the job's and are read in turn.
 * TODO(#1152): the plan request blocks the PM until the broker answers
 * (pm_request_broker_spawn_plan), so the PM drains nothing meanwhile; it
 * belongs on the run loop like the read. */
static int pm_path_job_start_broker(uint32_t pm_context_id, pm_path_job_t* job,
                                    const wasmos_exec_format_match_t* match) {
    wasmos_exec_broker_plan_t plan;
    uint8_t* buf = pm_xfer_owner_ptr(&job->buf);

    if (job->brokered || !buf || job->size > xfer_buffer_size(BUFFER_KIND_TRANSFER)) {
        return WASMOS_ERR_PROC_SPAWN_BROKER_PLAN;
    }
    memcpy(buf, job->data, job->size);
    int rc = pm_request_broker_spawn_plan(pm_context_id,
                                          &job->buf,
                                          &match->handler,
                                          job->path,
                                          job->path_len,
                                          job->args_len > 0u ? job->args : 0,
                                          job->args_len,
                                          job->spawn_flags,
                                          job->size,
                                          &plan);
    if (rc != 0) {
        return rc;
    }
    if (!plan.host_path || plan.host_path_len == 0u || plan.host_path_len >= sizeof(job->path) ||
        plan.host_args_len >= sizeof(job->args)) {
        return WASMOS_ERR_PROC_SPAWN_BROKER_PLAN;
    }
    memset(job->path, 0, sizeof(job->path));
    memcpy(job->path, plan.host_path, plan.host_path_len);
    job->path_len = plan.host_path_len;
    /* The plan describes the final host invocation: its arguments REPLACE the
     * guest's; the PM never concatenates the two. */
    memset(job->args, 0, sizeof(job->args));
    if (plan.host_args_len > 0u) {
        memcpy(job->args, plan.host_args, plan.host_args_len);
    }
    job->args_len = plan.host_args_len;
    job->brokered = 1;
    memcpy(job->broker_runtime_tag, match->handler.runtime_tag, sizeof(job->broker_runtime_tag));
    return pm_path_job_start_read(pm_context_id, job) == 0 ? 0 : WASMOS_ERR_PROC_SPAWN_BROKER_PLAN;
}

/* Answers the request of a job whose package (and link set) is read, and frees
 * the job or fails it with the completion's code. */
static void pm_path_job_complete(uint32_t pm_context_id, pm_path_job_t* job) {
    int rc = 0;
    switch (job->kind) {
    case PM_PATH_JOB_SPAWN:
        rc = pm_spawn_path_complete(pm_context_id, job);
        break;
    case PM_PATH_JOB_SPAWN_SYNC:
        rc = pm_spawn_path_sync_complete(pm_context_id, job);
        break;
    case PM_PATH_JOB_SPAWN_WATCHED:
        rc = pm_spawn_watched_complete(pm_context_id, job);
        break;
    case PM_PATH_JOB_META_FILE:
        rc = pm_module_meta_file_complete(pm_context_id, job);
        break;
    case PM_PATH_JOB_APP_VERIFY:
        rc = pm_app_verify_complete(pm_context_id, job);
        break;
    case PM_PATH_JOB_SIGNED_FILE:
        rc = pm_signed_file_complete(pm_context_id, job);
        break;
    default:
        rc = WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED;
        break;
    }
    if (rc != 0) {
        pm_path_job_fail(pm_context_id, job, rc);
        return;
    }
    pm_path_job_free(job);
}

/* The library search directories before the requester's own (doc 41, "Naming
 * and Search"): the system's first, so an installed library cannot replace a
 * system library of the same soname. */
static const char* const k_pm_lib_dirs[] = {"/wasmos/system/lib", "/user/lib"};
#define PM_LIB_SEARCH_STEPS 3u

/* The directory part of `path` (path_len bytes) into *dir: the bytes before its
 * last '/', so a package at the root has the empty directory. Returns 1, or 0
 * when the path names no directory or the directory does not fit. */
static int pm_link_dir_of(const char* path, uint32_t path_len, char* dir, uint32_t dir_cap,
                          uint32_t* dir_len) {
    uint32_t slash = path_len;
    for (uint32_t i = 0; i < path_len; ++i) {
        if (path[i] == '/') {
            slash = i;
        }
    }
    if (slash == path_len || slash >= dir_cap) {
        return 0;
    }
    memcpy(dir, path, slash);
    dir[slash] = '\0';
    *dir_len = slash;
    return 1;
}

/* Queues each NEEDED name of `m` that no record of the link set carries yet,
 * in order, after the records already queued; each is searched last in the
 * directory of `requester_path`. Returns 0, WASMOS_ERR_DL_NOT_FOUND for an
 * empty name, one containing '/' or one longer than a record holds, or
 * WASMOS_ERR_PROC_SPAWN_PACKAGE_STORAGE when a record cannot be allocated. */
static int pm_link_queue_needed(pm_path_job_t* job, const dylink_module_t* m,
                                const char* requester_path, uint32_t requester_path_len) {
    dylink_iter_t it;
    dylink_str_t name;
    uint32_t count = pm_link_lib_count(&job->libs);
    memset(&it, 0, sizeof(it));
    while (dylink_needed_next(m, &it, &name)) {
        int bad = name.len == 0u || name.len >= sizeof(((pm_link_lib_t*)0)->soname);
        for (uint32_t i = 0; i < name.len && !bad; ++i) {
            bad = name.bytes[i] == '/' || name.bytes[i] == '\0';
        }
        if (bad) {
            klog_write("[pm] link set: a NEEDED name is empty, too long or has a '/'\n");
            return WASMOS_ERR_DL_NOT_FOUND;
        }
        int queued = 0;
        list_iter_t lit;
        for (pm_link_lib_t* lib = (pm_link_lib_t*)list_first(&job->libs, &lit); lib && !queued;
             lib = (pm_link_lib_t*)list_next(&lit)) {
            queued = lib->soname_len == name.len && memcmp(lib->soname, name.bytes, name.len) == 0;
        }
        if (queued) {
            continue;
        }
        pm_link_lib_t* lib = (pm_link_lib_t*)list_alloc(&job->libs);
        if (!lib) {
            return WASMOS_ERR_PROC_SPAWN_PACKAGE_STORAGE;
        }
        lib->index = count++;
        memcpy(lib->soname, name.bytes, name.len);
        lib->soname[name.len] = '\0';
        lib->soname_len = name.len;
        lib->trust = WASMOS_APP_TRUST_INVALID;
        lib->dir_known = (uint8_t)pm_link_dir_of(
            requester_path, requester_path_len, lib->dir, sizeof(lib->dir), &lib->dir_len);
    }
    return 0;
}

/* Starts the read of the next library still to be found, from the search
 * directory the job is at. Returns 1 with the read outstanding, 0 when every
 * queued library is read, or a packed code. */
static int pm_link_read_next(uint32_t pm_context_id, pm_path_job_t* job) {
    for (;;) {
        pm_link_lib_t* lib = pm_link_lib_at(&job->libs, job->lib_next);
        if (!lib) {
            return 0;
        }
        if (job->search_step >= PM_LIB_SEARCH_STEPS) {
            klog_printf("[pm] link set: library %s is in no search directory\n", lib->soname);
            return WASMOS_ERR_DL_NOT_FOUND;
        }
        const char* dir = job->search_step < 2u ? k_pm_lib_dirs[job->search_step] : lib->dir;
        uint32_t dir_len = job->search_step < 2u ? (uint32_t)strlen(dir) : lib->dir_len;
        if (job->search_step == 2u && !lib->dir_known) {
            job->search_step++;
            continue;
        }
        if (dir_len + 1u + lib->soname_len >= sizeof(job->path)) {
            job->search_step++;
            continue;
        }
        memcpy(job->path, dir, dir_len);
        job->path[dir_len] = '/';
        memcpy(job->path + dir_len + 1u, lib->soname, lib->soname_len);
        job->path_len = dir_len + 1u + lib->soname_len;
        job->path[job->path_len] = '\0';
        job->collecting = 1;
        if (pm_path_job_start_read(pm_context_id, job) != 0) {
            return WASMOS_ERR_PROC_SPAWN_FS_READ;
        }
        return 1;
    }
}

/* Takes the package just read for the library being looked for: it must parse,
 * be a library package, be admitted, and carry a module within the link-set
 * profile; its NEEDED names are queued. The record takes the package pages
 * over. Returns 0 or a packed code. */
static int pm_link_take_library(pm_path_job_t* job, pm_link_lib_t* lib) {
    wasmos_app_desc_t desc;
    dylink_module_t m;
    if (wasmos_app_parse(job->data, job->size, &desc) != 0) {
        klog_printf("[pm] link set: %s is not a package\n", job->path);
        return WASMOS_ERR_DL_BAD_FORMAT;
    }
    if ((desc.flags & WASMOS_APP_FLAG_LIBRARY) == 0u) {
        klog_printf("[pm] link set: %s is not a library package\n", job->path);
        return WASMOS_ERR_DL_NOT_LIBRARY;
    }
    int admit_rc = wasmos_app_admit(&desc, &lib->trust);
    if (admit_rc != 0) {
        return admit_rc;
    }
    int32_t rc = dylink_module_parse(desc.wasm_bytes, desc.wasm_size, &m);
    if (rc != 0) {
        klog_printf("[pm] link set: %s: %s\n", job->path, wasmos_strerror((wasmos_error_code_t)rc));
        return rc;
    }
    lib->data = job->data;
    lib->data_phys = job->data_phys;
    lib->data_pages = job->data_pages;
    lib->size = job->size;
    job->data = 0;
    job->data_phys = 0u;
    job->data_pages = 0u;
    job->size = 0u;
    job->got = 0u;
    return pm_link_queue_needed(job, &m, job->path, job->path_len);
}

/* Puts the main package back where the completions read it. */
static void pm_link_collect_end(pm_path_job_t* job) {
    pm_path_job_drop_data(job);
    job->data = job->main_data;
    job->data_phys = job->main_data_phys;
    job->data_pages = job->main_data_pages;
    job->size = job->main_size;
    job->got = job->main_size;
    job->main_data = 0;
    job->main_data_phys = 0u;
    job->main_data_pages = 0u;
    memcpy(job->path, job->main_path, sizeof(job->path));
    job->path_len = job->main_path_len;
    job->collecting = 0;
}

/* Starts collecting the link set of the spawn whose package is in the job
 * (doc 41, "Loading at Spawn"). Returns 0 when the module needs no library,
 * 1 with the first library read outstanding, or a packed code. */
static int pm_link_collect_start(uint32_t pm_context_id, pm_path_job_t* job) {
    wasmos_app_desc_t desc;
    dylink_module_t m;
    if (wasmos_app_parse(job->data, job->size, &desc) != 0 ||
        dylink_module_parse(desc.wasm_bytes, desc.wasm_size, &m) != 0 || !m.has_dylink ||
        m.needed_count == 0u) {
        return 0;
    }
    if (list_init(&job->libs, sizeof(pm_link_lib_t), LIST_IMPL_LINKED, 0) != 0) {
        return WASMOS_ERR_PROC_SPAWN_PACKAGE_STORAGE;
    }
    memcpy(job->main_path, job->path, sizeof(job->main_path));
    job->main_path_len = job->path_len;
    job->main_data = job->data;
    job->main_data_phys = job->data_phys;
    job->main_data_pages = job->data_pages;
    job->main_size = job->size;
    job->data = 0;
    job->data_phys = 0u;
    job->data_pages = 0u;
    job->size = 0u;
    job->got = 0u;
    job->lib_next = 0;
    job->search_step = 0;
    int rc = pm_link_queue_needed(job, &m, job->main_path, job->main_path_len);
    return rc != 0 ? rc : pm_link_read_next(pm_context_id, job);
}

/* Advances the link-set collection on the end of one library read. */
static void pm_link_on_read(uint32_t pm_context_id, pm_path_job_t* job, int status) {
    int rc = 0;
    if (status == PM_SPAWN_INTERNAL_ERR_LIB_ABSENT) {
        /* Not in this directory: the next one. Any other failure ends the
         * search, so a library in a later directory never stands in for one
         * an earlier directory holds but could not be read
         * (docs/architecture/41-dynamic-libraries.md, "Naming and Search"). */
        pm_path_job_drop_data(job);
        job->search_step++;
        rc = pm_link_read_next(pm_context_id, job);
    } else if (status != 0) {
        pm_path_job_drop_data(job);
        klog_printf("[pm] link set: %s could not be read\n", job->path);
        rc = WASMOS_ERR_PROC_SPAWN_FS_READ;
    } else {
        pm_link_lib_t* lib = pm_link_lib_at(&job->libs, job->lib_next);
        rc = lib ? pm_link_take_library(job, lib) : WASMOS_ERR_DL_NOT_FOUND;
        if (rc == 0) {
            job->lib_next++;
            job->search_step = 0;
            rc = pm_link_read_next(pm_context_id, job);
        }
    }
    if (rc == 1) {
        return;
    }
    pm_link_collect_end(job);
    if (rc != 0) {
        pm_path_job_fail(pm_context_id, job, rc);
        return;
    }
    pm_path_job_complete(pm_context_id, job);
}

static void pm_path_job_read_done(uint32_t pm_context_id, pm_path_job_t* job, int status) {
    wasmos_exec_format_match_t match;
    int rc = 0;

    /* The requester may have exited while its package was read; there is then
     * nobody to spawn for or to answer. process_find_by_context still finds an
     * exiting process and an unreaped zombie, so the pid alone does not show
     * the requester is alive. */
    process_t* caller = process_find_by_context(job->owner_context);
    if (!caller || caller->state == PROCESS_STATE_ZOMBIE ||
        __atomic_load_n(&caller->exiting, __ATOMIC_ACQUIRE) != 0u ||
        (!pm_path_job_is_query(job) && caller->pid != job->parent_pid)) {
        if (job->kind == PM_PATH_JOB_SPAWN_WATCHED) {
            ipc_owed_cancel(job->on_ready);
            ipc_owed_cancel(job->on_exit);
            job->on_ready = 0;
            job->on_exit = 0;
        }
        pm_path_job_free(job);
        return;
    }
    if (job->collecting) {
        pm_link_on_read(pm_context_id, job, status);
        return;
    }
    if (status != 0) {
        pm_path_job_fail(pm_context_id,
                         job,
                         pm_path_job_resolve_code(job,
                                                  job->brokered ? WASMOS_ERR_PROC_SPAWN_BROKER_PLAN
                                                                : WASMOS_ERR_PROC_SPAWN_FS_READ));
        return;
    }
    if (!pm_path_job_is_query(job)) {
        if (wasmos_exec_format_classify(job->path, job->data, job->size, &match) != 0) {
            pm_path_job_fail(pm_context_id,
                             job,
                             pm_path_job_resolve_code(job,
                                                      job->brokered
                                                          ? WASMOS_ERR_PROC_SPAWN_BROKER_PLAN
                                                          : WASMOS_ERR_PROC_SPAWN_BAD_PACKAGE));
            return;
        }
        if (match.kind == WASMOS_EXEC_FORMAT_BROKER) {
            rc = pm_path_job_start_broker(pm_context_id, job, &match);
            if (rc != 0) {
                pm_path_job_fail(pm_context_id, job, pm_path_job_resolve_code(job, rc));
            }
            return;
        }
        if (job->brokered && match.kind != WASMOS_EXEC_FORMAT_WAP) {
            pm_path_job_fail(pm_context_id,
                             job,
                             pm_path_job_resolve_code(job, WASMOS_ERR_PROC_SPAWN_BROKER_PLAN));
            return;
        }
        rc = pm_link_collect_start(pm_context_id, job);
        if (rc == 1) {
            return;
        }
        if (rc != 0) {
            pm_path_job_fail(pm_context_id, job, rc);
            return;
        }
    }
    pm_path_job_complete(pm_context_id, job);
}

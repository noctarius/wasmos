/* pty_registry.c - see pty_registry.h. */

#include "pty_registry.h"

#include "list.h"
#include "sync/spinlock.h"
#include "wasmos_driver_abi.h"
#include "wasmos_status.h"

typedef struct {
    uint32_t slot;
    uint32_t owner_context;
    uint32_t registrar_context;
} pty_entry_t;

static list_t g_entries;
static uint8_t g_inited;
static ksync_spinlock_t g_lock;

/* Callers hold g_lock. */
static void pty_ensure_init(void) {
    if (!g_inited) {
        list_init(&g_entries, (uint32_t)sizeof(pty_entry_t), LIST_IMPL_LINKED, 0);
        g_inited = 1;
    }
}

/* The entry for `slot`, or NULL. Callers hold g_lock. */
static pty_entry_t* pty_find(uint32_t slot) {
    list_iter_t it;
    for (pty_entry_t* e = (pty_entry_t*)list_first(&g_entries, &it); e;
         e = (pty_entry_t*)list_next(&it)) {
        if (e->slot == slot) {
            return e;
        }
    }
    return 0;
}

int32_t pty_registry_set(uint32_t registrar_context, uint32_t slot, uint32_t owner_context) {
    if (slot < VT_CONSOLE_FIXED_SLOTS) {
        return WASMOS_ERR_KERNEL_PTY_FIXED_SLOT;
    }
    int32_t rc = 0;
    ksync_spinlock_lock(&g_lock);
    pty_ensure_init();
    pty_entry_t* e = pty_find(slot);
    if (owner_context == 0u) {
        if (e) {
            list_remove(&g_entries, e);
        }
    } else {
        if (!e) {
            e = (pty_entry_t*)list_alloc(&g_entries);
        }
        if (e) {
            e->slot = slot;
            e->owner_context = owner_context;
            e->registrar_context = registrar_context;
        } else {
            rc = WASMOS_NOMEM;
        }
    }
    ksync_spinlock_unlock(&g_lock);
    return rc;
}

int pty_registry_may_pin(uint32_t slot, uint32_t requester_context) {
    if (slot < VT_CONSOLE_FIXED_SLOTS) {
        return 1;
    }
    int allowed = 0;
    ksync_spinlock_lock(&g_lock);
    pty_ensure_init();
    pty_entry_t* e = pty_find(slot);
    allowed = e && requester_context != 0u && e->owner_context == requester_context;
    ksync_spinlock_unlock(&g_lock);
    return allowed;
}

void pty_registry_release(uint32_t registrar_context) {
    ksync_spinlock_lock(&g_lock);
    pty_ensure_init();
    /* A linked list's walk does not survive a removal (list.h), so each one
     * restarts it. */
    for (;;) {
        list_iter_t it;
        pty_entry_t* e = (pty_entry_t*)list_first(&g_entries, &it);
        while (e && e->registrar_context != registrar_context) {
            e = (pty_entry_t*)list_next(&it);
        }
        if (!e) {
            break;
        }
        list_remove(&g_entries, e);
    }
    ksync_spinlock_unlock(&g_lock);
}

void pty_registry_reset(void) {
    ksync_spinlock_lock(&g_lock);
    pty_ensure_init();
    list_iter_t it;
    pty_entry_t* e;
    while ((e = (pty_entry_t*)list_first(&g_entries, &it)) != 0) {
        list_remove(&g_entries, e);
    }
    ksync_spinlock_unlock(&g_lock);
}

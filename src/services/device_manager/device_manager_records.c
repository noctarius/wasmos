/* device_manager_records.c - the record table. Contract in
 * device_manager_records.h. */
#include "device_manager_records.h"

#include "string.h"

/* Records per container_alloc chunk: one chunk holds a typical machine's PCI
 * and ACPI devices. */
#define DM_RECORD_CHUNK 16u

/* Driver entries per chunk: one per PCI or ACPI device driven. */
#define DM_DRIVER_CHUNK 16u

static idtable_t g_records;
static idtable_t g_drivers;
static int g_records_ready;

int dm_records_init(void) {
    if (g_records_ready) {
        idtable_destroy(&g_records);
        idtable_destroy(&g_drivers);
        g_records_ready = 0;
    }
    if (idtable_init(&g_records, (uint32_t)sizeof(dm_record_t), DM_RECORD_CHUNK, 0u) != WASMOS_OK) {
        return WASMOS_NOMEM;
    }
    if (idtable_init(&g_drivers, (uint32_t)sizeof(dm_driver_t), DM_DRIVER_CHUNK, 0u) != WASMOS_OK) {
        idtable_destroy(&g_records);
        return WASMOS_NOMEM;
    }
    g_records_ready = 1;
    return WASMOS_OK;
}

static int identity_usable(const char* identity) {
    if (!identity || identity[0] == '\0') {
        return 0;
    }
    return strnlen(identity, DEVMGR_IDENTITY_MAX) < DEVMGR_IDENTITY_MAX;
}

dm_record_t* dm_record_find(uint32_t kind, const char* identity) {
    list_iter_t it;
    if (!g_records_ready || !identity_usable(identity)) {
        return 0;
    }
    for (dm_record_t* rec = idtable_first(&g_records, &it); rec; rec = idtable_next(&it)) {
        if (rec->kind == kind && strcmp(rec->identity, identity) == 0) {
            return rec;
        }
    }
    return 0;
}

dm_record_t* dm_record_get(uint32_t generation) {
    if (!g_records_ready) {
        return 0;
    }
    return idtable_get(&g_records, generation);
}

dm_record_t* dm_record_publish(uint32_t kind, const char* identity, uint32_t publisher,
                               int* created, int32_t* status) {
    dm_record_t* rec;
    int alloc_status = WASMOS_OK;
    *created = 0;
    if (!identity_usable(identity)) {
        *status = WASMOS_ERR_DEVMGR_BAD_RECORD_ID;
        return 0;
    }
    if (!g_records_ready) {
        *status = WASMOS_NOMEM;
        return 0;
    }
    rec = dm_record_find(kind, identity);
    if (rec) {
        if (rec->header.owner_context_id != publisher && !rec->orphaned) {
            *status = WASMOS_ERR_DEVMGR_IDENTITY_TAKEN;
            return 0;
        }
        rec->header.owner_context_id = publisher;
        rec->orphaned = 0;
        rec->orphan_deadline = 0;
        *status = WASMOS_OK;
        return rec;
    }
    rec = idtable_alloc(&g_records, publisher, &alloc_status);
    if (!rec) {
        *status = alloc_status;
        return 0;
    }
    rec->kind = kind;
    memcpy(rec->identity, identity, strlen(identity) + 1u);
    *created = 1;
    *status = WASMOS_OK;
    return rec;
}

void dm_record_drop(dm_record_t* rec) {
    if (!g_records_ready || !rec) {
        return;
    }
    const uint32_t generation = rec->header.id;
    for (dm_driver_t* drv = dm_driver_next(generation, DM_DRIVER_LIVE, 0u); drv;
         drv = dm_driver_next(generation, DM_DRIVER_LIVE, 0u)) {
        dm_driver_forget(drv);
    }
    (void)idtable_free(&g_records, generation);
}

dm_record_t* dm_record_next(uint32_t kind_mask, uint32_t after) {
    list_iter_t it;
    dm_record_t* best = 0;
    if (!g_records_ready) {
        return 0;
    }
    for (dm_record_t* rec = idtable_first(&g_records, &it); rec; rec = idtable_next(&it)) {
        if ((rec->kind & kind_mask) == 0u || rec->header.id <= after) {
            continue;
        }
        if (!best || rec->header.id < best->header.id) {
            best = rec;
        }
    }
    return best;
}

uint32_t dm_record_count(uint32_t kind_mask) {
    list_iter_t it;
    uint32_t n = 0;
    if (!g_records_ready) {
        return 0;
    }
    for (dm_record_t* rec = idtable_first(&g_records, &it); rec; rec = idtable_next(&it)) {
        if ((rec->kind & kind_mask) != 0u) {
            n++;
        }
    }
    return n;
}

void dm_records_clear_rule_state(int pci, int acpi) {
    list_iter_t it;
    if (!g_records_ready) {
        return;
    }
    for (dm_record_t* rec = idtable_first(&g_records, &it); rec; rec = idtable_next(&it)) {
        if (pci) {
            rec->pci_rules_spawned = 0;
            rec->pci_rules_given_up = 0;
        }
        if (acpi) {
            rec->acpi_rules_spawned = 0;
            rec->acpi_rules_given_up = 0;
        }
    }
}

uint32_t dm_records_orphan(uint32_t publisher, uint32_t deadline) {
    list_iter_t it;
    uint32_t n = 0;
    if (!g_records_ready) {
        return 0;
    }
    for (dm_record_t* rec = idtable_first(&g_records, &it); rec; rec = idtable_next(&it)) {
        if (rec->header.owner_context_id == publisher && !rec->orphaned) {
            rec->orphaned = 1;
            rec->orphan_deadline = deadline;
            n++;
        }
    }
    return n;
}

/* How deep a record sits in the storage stack: what it depends on is removed
 * after it. */
static uint32_t record_depth(const dm_record_t* rec) {
    if (rec->kind == DEVMGR_RECORD_KIND_VOLUME) {
        return 3u;
    }
    if (rec->kind == DEVMGR_RECORD_KIND_BLOCK) {
        return rec->u.block.desc.partition != 0u ? 2u : 1u;
    }
    return 0u;
}

dm_record_t* dm_record_next_due_orphan(uint32_t now) {
    list_iter_t it;
    dm_record_t* best = 0;
    if (!g_records_ready) {
        return 0;
    }
    for (dm_record_t* rec = idtable_first(&g_records, &it); rec; rec = idtable_next(&it)) {
        if (!rec->orphaned || (int32_t)(now - rec->orphan_deadline) < 0) {
            continue;
        }
        if (!best || record_depth(rec) > record_depth(best) ||
            (record_depth(rec) == record_depth(best) && rec->header.id < best->header.id)) {
            best = rec;
        }
    }
    return best;
}

int dm_records_orphan_deadline(uint32_t* deadline) {
    list_iter_t it;
    int any = 0;
    if (!g_records_ready) {
        return 0;
    }
    for (dm_record_t* rec = idtable_first(&g_records, &it); rec; rec = idtable_next(&it)) {
        if (rec->orphaned && (!any || (int32_t)(rec->orphan_deadline - *deadline) < 0)) {
            *deadline = rec->orphan_deadline;
            any = 1;
        }
    }
    return any;
}

int dm_driver_add(uint32_t generation, uint32_t pid, const char* unit) {
    int status = WASMOS_OK;
    const int has_unit = unit && unit[0] != '\0';
    if (!g_records_ready) {
        return WASMOS_NOMEM;
    }
    if ((pid == 0u) == !has_unit ||
        (has_unit && strnlen(unit, SUPERVISOR_UNIT_NAME_MAX + 1u) > SUPERVISOR_UNIT_NAME_MAX)) {
        return WASMOS_INVAL;
    }
    dm_driver_t* drv = idtable_alloc(&g_drivers, 0u, &status);
    if (!drv) {
        return status;
    }
    drv->generation = generation;
    drv->pid = pid;
    drv->state = DM_DRIVER_LIVE;
    drv->stop_bid = -1;
    drv->abandoned = 0;
    if (has_unit) {
        memcpy(drv->unit, unit, strlen(unit) + 1u);
    }
    return WASMOS_OK;
}

dm_driver_t* dm_driver_get(uint32_t id) {
    return g_records_ready ? idtable_get(&g_drivers, id) : 0;
}

dm_driver_t* dm_driver_next(uint32_t generation, uint32_t state, uint32_t after) {
    list_iter_t it;
    dm_driver_t* best = 0;
    if (!g_records_ready) {
        return 0;
    }
    for (dm_driver_t* drv = idtable_first(&g_drivers, &it); drv; drv = idtable_next(&it)) {
        if (drv->state != state || drv->header.id <= after ||
            (generation != 0u && drv->generation != generation)) {
            continue;
        }
        if (!best || drv->header.id < best->header.id) {
            best = drv;
        }
    }
    return best;
}

void dm_driver_forget(dm_driver_t* drv) {
    if (g_records_ready && drv) {
        (void)idtable_free(&g_drivers, drv->header.id);
    }
}

void dm_driver_forget_pid(uint32_t pid) {
    list_iter_t it;
    if (!g_records_ready || pid == 0u) {
        return;
    }
    for (dm_driver_t* drv = idtable_first(&g_drivers, &it); drv; drv = idtable_next(&it)) {
        if (drv->pid == pid && drv->state != DM_DRIVER_STOP_SENT) {
            (void)idtable_free(&g_drivers, drv->header.id);
            return;
        }
    }
}

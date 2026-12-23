/* device_manager_records.c - the record table. Contract in
 * device_manager_records.h. */
#include "device_manager_records.h"

#include "string.h"

/* Records per container_alloc chunk: one chunk holds a typical machine's PCI
 * and ACPI devices. */
#define DM_RECORD_CHUNK 16u

static idtable_t g_records;
static int g_records_ready;

int dm_records_init(void) {
    if (g_records_ready) {
        idtable_destroy(&g_records);
        g_records_ready = 0;
    }
    int rc = idtable_init(&g_records, (uint32_t)sizeof(dm_record_t), DM_RECORD_CHUNK, 0u);
    if (rc != WASMOS_OK) {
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
        rec->header.owner_context_id = publisher;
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
    if (g_records_ready && rec) {
        (void)idtable_free(&g_records, rec->header.id);
    }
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

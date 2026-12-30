/* fs_manager_pending.c - the FS manager's table of requests in flight to backends.
 * See fs_manager_pending.h for the contract. */
#include "fs_manager_pending.h"

#include <string.h>

#include "wasmos_driver_abi.h"

uint32_t fsmgr_pending_init(fsmgr_pending_table_t* table) {
    memset(table, 0, sizeof(*table));
    for (uint32_t i = 0; i < FSMGR_PENDING_PM_RESERVE; ++i) {
        fsmgr_pending_t* entry = (fsmgr_pending_t*)fsmgr_pending_mem_alloc(sizeof(*entry));
        if (!entry) {
            break;
        }
        memset(entry, 0, sizeof(*entry));
        entry->from_reserve = 1;
        entry->next = table->reserve;
        table->reserve = entry;
        table->reserve_free++;
    }
    return table->reserve_free;
}

int32_t fsmgr_pending_ipc_admit(int32_t type, int from_process_manager) {
    const int fs_request = type >= FS_IPC_OPEN_REQ && type < FSMGR_IPC_BACKEND_INFO_REQ;
    if (fs_request && !from_process_manager) {
        return WASMOS_ERR_FS_NOT_AUTHORIZED;
    }
    return 0;
}

int32_t fsmgr_pending_admit(const fsmgr_pending_table_t* table, int32_t context,
                            fsmgr_count_t count) {
    uint32_t n = 0;
    if (count == FSMGR_COUNT_NONE) {
        return 0;
    }
    for (const fsmgr_pending_t* e = table->live; e; e = e->next) {
        if (e->context == context && e->count == (uint8_t)count) {
            n++;
        }
    }
    if (count == FSMGR_COUNT_RESOLVE) {
        return n < FSMGR_CLIENT_RESOLVES ? 0 : WASMOS_ERR_FS_MOUNT_PENDING;
    }
    return n < FSMGR_CLIENT_STREAM_READS ? 0 : WASMOS_ERR_FS_STREAM_LIMIT;
}

fsmgr_pending_t* fsmgr_pending_alloc(fsmgr_pending_table_t* table, fsmgr_step_t step,
                                     int32_t backend, int pm) {
    fsmgr_pending_t* entry = 0;
    uint8_t reserved = 0;

    if (pm && table->reserve) {
        entry = table->reserve;
        table->reserve = entry->next;
        table->reserve_free--;
        reserved = 1;
    } else {
        entry = (fsmgr_pending_t*)fsmgr_pending_mem_alloc(sizeof(*entry));
        if (!entry) {
            return 0;
        }
    }
    memset(entry, 0, sizeof(*entry));
    entry->from_reserve = reserved;
    entry->in_use = 1;
    entry->step = (uint8_t)step;
    entry->backend = backend;
    entry->sink = fsmgr_sink_none();
    entry->context = -1;
    entry->dispatch.fd = -1;
    entry->client_fd = -1;
    entry->client_buffer = -1;
    entry->fd = -1;
    entry->client_grant = -1;
    entry->publish_ep = -1;
    entry->next = table->live;
    table->live = entry;
    table->count++;
    return entry;
}

void fsmgr_pending_serve(fsmgr_pending_table_t* table, const fsmgr_req_ident_t* ident) {
    table->serving = *ident;
}

/* Give `entry` the identity `ident` and the client context `context`. */
static void pending_stamp(fsmgr_pending_t* entry, const fsmgr_req_ident_t* ident, int32_t context) {
    entry->context = context;
    entry->count = ident->count;
    entry->chan_kind = ident->kind;
    entry->pm = ident->pm;
    entry->deadline_ms = ident->pm ? ident->deadline_ms : 0u;
}

fsmgr_pending_t* fsmgr_pending_claim(fsmgr_pending_table_t* table, fsmgr_step_t step,
                                     int32_t backend, int32_t context, fsmgr_pending_t* held) {
    fsmgr_pending_t* entry = held;
    if (entry) {
        entry->step = (uint8_t)step;
        entry->backend = backend;
    } else {
        entry = fsmgr_pending_alloc(table, step, backend, table->serving.pm);
        if (!entry) {
            return 0;
        }
    }
    pending_stamp(entry, &table->serving, context);
    return entry;
}

fsmgr_pending_t* fsmgr_pending_follow(fsmgr_pending_table_t* table, fsmgr_pending_t* from,
                                      fsmgr_step_t step, int32_t backend, fsmgr_count_t count) {
    const fsmgr_req_ident_t ident = {from->pm, (uint8_t)count, from->chan_kind, from->deadline_ms};
    fsmgr_pending_t* entry;
    entry = fsmgr_pending_alloc(table, step, backend, ident.pm);
    if (!entry) {
        return 0;
    }
    pending_stamp(entry, &ident, from->context);
    entry->sink = from->sink;
    from->sink = fsmgr_sink_none();
    return entry;
}

fsmgr_pending_t* fsmgr_pending_next_idle_for_backend(fsmgr_pending_table_t* table,
                                                     int32_t backend) {
    for (fsmgr_pending_t* e = table->live; e; e = e->next) {
        if (e->backend == backend && !e->sub) {
            return e;
        }
    }
    return 0;
}

uint32_t fsmgr_pending_orphan_client(fsmgr_pending_table_t* table, int32_t endpoint) {
    uint32_t n = 0;
    if (endpoint < 0) {
        return 0;
    }
    for (fsmgr_pending_t* e = table->live; e; e = e->next) {
        if (e->sink.kind == FSMGR_SINK_IPC && e->sink.endpoint == endpoint && !e->sink.orphaned) {
            e->sink.orphaned = 1;
            e->context = -1;
            n++;
        }
    }
    return n;
}

uint32_t fsmgr_pending_orphan_context(fsmgr_pending_table_t* table, int32_t context) {
    uint32_t n = 0;
    if (context <= 0) {
        return 0;
    }
    for (fsmgr_pending_t* e = table->live; e; e = e->next) {
        if (e->sink.kind != FSMGR_SINK_NONE && e->sink.context == context && !e->sink.orphaned) {
            e->sink.orphaned = 1;
            e->context = -1;
            n++;
        }
    }
    return n;
}

uint32_t fsmgr_pending_count(const fsmgr_pending_table_t* table) {
    return table->count;
}

fsmgr_pending_t* fsmgr_pending_next_overdue(fsmgr_pending_table_t* table, uint32_t now_ms) {
    for (fsmgr_pending_t* e = table->live; e; e = e->next) {
        if (e->pm && !e->answered && (int32_t)(now_ms - e->deadline_ms) >= 0) {
            return e;
        }
    }
    return 0;
}

int fsmgr_pending_next_deadline(const fsmgr_pending_table_t* table, uint32_t now_ms,
                                uint32_t* out_ms) {
    int found = 0;
    uint32_t earliest = 0;
    for (const fsmgr_pending_t* e = table->live; e; e = e->next) {
        if (!e->pm || e->answered) {
            continue;
        }
        if (!found || (int32_t)(e->deadline_ms - now_ms) < (int32_t)(earliest - now_ms)) {
            earliest = e->deadline_ms;
            found = 1;
        }
    }
    if (found) {
        *out_ms = earliest;
    }
    return found;
}

void fsmgr_pending_answered(fsmgr_pending_table_t* table, fsmgr_pending_t* entry) {
    entry->answered = 1;
    if (entry->from_reserve) {
        fsmgr_pending_t* fresh = (fsmgr_pending_t*)fsmgr_pending_mem_alloc(sizeof(*fresh));
        if (fresh) {
            memset(fresh, 0, sizeof(*fresh));
            fresh->from_reserve = 1;
            fresh->next = table->reserve;
            table->reserve = fresh;
            table->reserve_free++;
            entry->from_reserve = 0;
        }
    }
}

void fsmgr_pending_free(fsmgr_pending_table_t* table, fsmgr_pending_t* entry) {
    if (!entry || !entry->in_use) {
        return;
    }
    for (fsmgr_pending_t** p = &table->live; *p; p = &(*p)->next) {
        if (*p == entry) {
            *p = entry->next;
            table->count--;
            break;
        }
    }
    entry->in_use = 0;
    if (entry->from_reserve) {
        entry->next = table->reserve;
        table->reserve = entry;
        table->reserve_free++;
        return;
    }
    fsmgr_pending_mem_free(entry);
}

/* fs_manager_clients.c - the FS manager's per-client state table.
 * See fs_manager_clients.h for the contract. */
#include "fs_manager_clients.h"

#include <string.h>

/* Reset a slot to the VFS root. A client with no working directory would
 * otherwise have every relative name routed by guesswork; the root is the one
 * directory that needs no backend to name. */
static void client_slot_claim(fs_client_state_t* slot, int32_t context_id) {
    slot->in_use = 1;
    slot->releasing = 0;
    slot->context_id = context_id;
    slot->mount = FS_MOUNT_ROOT;
    slot->backend_endpoint = -1;
    slot->cwd[0] = '/';
    slot->cwd[1] = '\0';
    fsmgr_client_reset_fds(slot);
}

static void client_slot_free(fs_client_state_t* slot) {
    fsmgr_client_reset_fds(slot);
    slot->in_use = 0;
    slot->releasing = 0;
    slot->context_id = -1;
    slot->backend_endpoint = -1;
}

static int client_slot_has_open_fds(const fs_client_state_t* slot) {
    for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
        if (slot->fds[f].in_use) {
            return 1;
        }
    }
    return 0;
}

void fsmgr_client_reset_fds(fs_client_state_t* state) {
    if (!state) {
        return;
    }
    for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
        char* path = state->fds[f].path;
        memset(&state->fds[f], 0, sizeof(state->fds[f]));
        state->fds[f].path = path;
        if (path) {
            path[0] = '\0';
        }
    }
}

int fsmgr_client_fd_open(fs_client_state_t* state, int32_t backend_endpoint, int32_t backend_fd,
                         const char* path, int32_t* out_fd) {
    if (!state || !out_fd || backend_endpoint < 0 || backend_fd < 0) {
        return -1;
    }
    for (int32_t i = 0; i < FSMGR_CLIENT_FD_CAP; ++i) {
        fsmgr_client_fd_t* fd = &state->fds[i];
        if (fd->in_use) {
            continue;
        }
        fd->in_use = 1;
        fd->closing = 0;
        fd->backend_endpoint = backend_endpoint;
        fd->backend_fd = backend_fd;
        if (!fd->path) {
            fd->path = (char*)fsmgr_clients_alloc_chunk(FSMGR_PATH_MAX);
        }
        if (fd->path) {
            uint32_t n = 0;
            while (path && path[n] && n + 1u < FSMGR_PATH_MAX) {
                fd->path[n] = path[n];
                n++;
            }
            fd->path[n] = '\0';
        }
        *out_fd = i + 3;
        return 0;
    }
    return -1;
}

fsmgr_client_fd_t* fsmgr_client_fd(fs_client_state_t* state, int32_t fd) {
    int32_t index = fd - 3;
    if (!state || index < 0 || index >= FSMGR_CLIENT_FD_CAP || !state->fds[index].in_use) {
        return 0;
    }
    return &state->fds[index];
}

void fsmgr_client_fd_close(fs_client_state_t* state, int32_t fd) {
    fsmgr_client_fd_t* entry = fsmgr_client_fd(state, fd);
    if (!entry) {
        return;
    }
    entry->in_use = 0;
    entry->backend_endpoint = -1;
    entry->backend_fd = -1;
    if (entry->path) {
        entry->path[0] = '\0';
    }
}

int fsmgr_clients_list_open(fs_client_table_t* table, int32_t context_id, int any, uint32_t cursor,
                            uint8_t* out, uint32_t cap, uint32_t* out_written,
                            uint32_t* out_records, uint32_t* out_next) {
    uint32_t written = 0;
    uint32_t records = 0;
    uint32_t base = 0;

    *out_written = 0;
    *out_records = 0;
    *out_next = 0;
    for (fs_client_chunk_t* chunk = table->chunks; chunk;
         chunk = chunk->next, base += FS_CLIENT_CHUNK_CAP * FSMGR_CLIENT_FD_CAP) {
        for (uint32_t i = 0; i < chunk->used; ++i) {
            const fs_client_state_t* slot = &chunk->slots[i];
            if (!slot->in_use || slot->releasing || (!any && slot->context_id != context_id)) {
                continue;
            }
            for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
                uint32_t position = base + i * FSMGR_CLIENT_FD_CAP + f;
                const fsmgr_client_fd_t* fd = &slot->fds[f];
                if (position < cursor || !fd->in_use) {
                    continue;
                }
                uint32_t path_len = fd->path ? (uint32_t)strlen(fd->path) : 0u;
                uint32_t size = ((uint32_t)sizeof(fsmgr_open_file_t) + path_len + 3u) & ~3u;
                if (written + size > cap) {
                    if (records == 0) {
                        /* Not even this one record fits: an empty answer would
                         * read as "done", or as a cursor that never moves. */
                        return -1;
                    }
                    *out_written = written;
                    *out_records = records;
                    *out_next = position;
                    return 0;
                }
                fsmgr_open_file_t rec;
                rec.context_id = (uint32_t)slot->context_id;
                rec.fd = (int32_t)(f + 3u);
                rec.path_len = path_len;
                memcpy(out + written, &rec, sizeof(rec));
                if (path_len) {
                    memcpy(out + written + sizeof(rec), fd->path, path_len);
                }
                memset(out + written + sizeof(rec) + path_len,
                       0,
                       size - (uint32_t)sizeof(rec) - path_len);
                written += size;
                records++;
            }
        }
    }
    *out_written = written;
    *out_records = records;
    return 0;
}

fs_client_state_t* fsmgr_client_lookup(fs_client_table_t* table, int32_t context_id) {
    fs_client_chunk_t* chunk = table->chunks;
    while (chunk) {
        for (uint32_t i = 0; i < chunk->used; ++i) {
            fs_client_state_t* slot = &chunk->slots[i];
            if (slot->in_use && !slot->releasing && slot->context_id == context_id) {
                return slot;
            }
        }
        chunk = chunk->next;
    }
    return 0;
}

fs_client_state_t* fsmgr_client_get(fs_client_table_t* table, int32_t context_id) {
    fs_client_state_t* state = fsmgr_client_lookup(table, context_id);
    fs_client_chunk_t* chunk = table->chunks;
    fs_client_chunk_t* last = 0;
    if (state) {
        return state;
    }
    /* A released slot first: claiming past the high-water mark while one is free
     * would cost a slot of the bump heap per process that ever touched the
     * filesystem, since nothing on that heap is ever freed. */
    for (chunk = table->chunks; chunk; chunk = chunk->next) {
        for (uint32_t i = 0; i < chunk->used; ++i) {
            if (!chunk->slots[i].in_use) {
                client_slot_claim(&chunk->slots[i], context_id);
                return &chunk->slots[i];
            }
        }
    }
    chunk = table->chunks;
    while (chunk) {
        if (chunk->used < FS_CLIENT_CHUNK_CAP) {
            fs_client_state_t* slot = &chunk->slots[chunk->used++];
            client_slot_claim(slot, context_id);
            return slot;
        }
        last = chunk;
        chunk = chunk->next;
    }
    chunk = (fs_client_chunk_t*)fsmgr_clients_alloc_chunk((uint32_t)sizeof(fs_client_chunk_t));
    if (!chunk) {
        return 0;
    }
    memset(chunk, 0, sizeof(*chunk));
    if (last) {
        last->next = chunk;
    } else {
        table->chunks = chunk;
    }
    chunk->used = 1;
    client_slot_claim(&chunk->slots[0], context_id);
    return &chunk->slots[0];
}

void fsmgr_client_release(fs_client_table_t* table, int32_t context_id) {
    fs_client_state_t* state = fsmgr_client_lookup(table, context_id);
    if (!state) {
        return;
    }
    if (!client_slot_has_open_fds(state)) {
        client_slot_free(state);
        return;
    }
    state->releasing = 1;
    state->context_id = -1;
    state->mount = FS_MOUNT_ROOT;
    state->backend_endpoint = -1;
    state->cwd[0] = '\0';
}

fsmgr_client_fd_t* fsmgr_client_next_orphan(fs_client_table_t* table) {
    for (fs_client_chunk_t* chunk = table->chunks; chunk; chunk = chunk->next) {
        for (uint32_t i = 0; i < chunk->used; ++i) {
            fs_client_state_t* slot = &chunk->slots[i];
            if (!slot->in_use || !slot->releasing) {
                continue;
            }
            if (!client_slot_has_open_fds(slot)) {
                /* Every file confirmed closed, or forgotten with a backend that
                 * went away (fsmgr_forget_backend_in_clients). */
                client_slot_free(slot);
                continue;
            }
            for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
                fsmgr_client_fd_t* fd = &slot->fds[f];
                if (fd->in_use && !fd->closing) {
                    return fd;
                }
            }
        }
    }
    return 0;
}

void fsmgr_client_orphan_sent(fsmgr_client_fd_t* fd, int32_t request_id) {
    fd->closing = 1;
    fd->close_request_id = request_id;
}

int fsmgr_client_orphan_closed(fs_client_table_t* table, int32_t request_id, int retry) {
    for (fs_client_chunk_t* chunk = table->chunks; chunk; chunk = chunk->next) {
        for (uint32_t i = 0; i < chunk->used; ++i) {
            fs_client_state_t* slot = &chunk->slots[i];
            if (!slot->in_use || !slot->releasing) {
                continue;
            }
            for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
                fsmgr_client_fd_t* fd = &slot->fds[f];
                if (!fd->in_use || !fd->closing || fd->close_request_id != request_id) {
                    continue;
                }
                fd->closing = 0;
                if (!retry) {
                    fd->in_use = 0;
                    fd->backend_endpoint = -1;
                    fd->backend_fd = -1;
                    if (fd->path) {
                        fd->path[0] = '\0';
                    }
                    if (!client_slot_has_open_fds(slot)) {
                        client_slot_free(slot);
                    }
                }
                return 1;
            }
        }
    }
    return 0;
}

uint32_t fsmgr_client_orphans_in_flight(const fs_client_table_t* table) {
    uint32_t n = 0;
    for (const fs_client_chunk_t* chunk = table->chunks; chunk; chunk = chunk->next) {
        for (uint32_t i = 0; i < chunk->used; ++i) {
            const fs_client_state_t* slot = &chunk->slots[i];
            if (!slot->in_use || !slot->releasing) {
                continue;
            }
            for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
                n += (slot->fds[f].in_use && slot->fds[f].closing) ? 1u : 0u;
            }
        }
    }
    return n;
}

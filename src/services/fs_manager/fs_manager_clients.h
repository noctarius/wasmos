/* fs_manager_clients.h - the FS manager's per-client state table
 *
 * One fs_client_state_t per client CONTEXT: its working directory and its open
 * files. Split out of fs_manager.c, which cannot be linked without IPC and
 * transfer-buffer stubs, so the table's lifecycle is testable on its own.
 * tests/unit/test_fs_manager_clients.c links this translation unit alone.
 */
#ifndef WASMOS_FS_MANAGER_CLIENTS_H
#define WASMOS_FS_MANAGER_CLIENTS_H

#include <stdint.h>

#include "fs_manager_types.h"

typedef struct fs_client_chunk {
    struct fs_client_chunk* next;
    /* Slots ever claimed in this chunk; slots[used..] have never held a client. */
    uint32_t used;
    fs_client_state_t slots[FS_CLIENT_CHUNK_CAP];
} fs_client_chunk_t;

/* The table is a list of fixed-size chunks that only grows: a chunk is never
 * freed, and a released state's slot is claimed again by the next client
 * (fsmgr_client_get), so a state's address stays valid while fs-manager runs. */
typedef struct {
    fs_client_chunk_t* chunks;
} fs_client_table_t;

/* Memory for one chunk, or NULL when the heap is exhausted. Provided by the
 * linking unit: malloc in the service (fs_manager.c), and malloc behind a call
 * counter in the host test. The table zeroes what it receives. */
void* fsmgr_clients_alloc_chunk(uint32_t size);

/* The state held for `context_id`, or NULL when it has none. */
fs_client_state_t* fsmgr_client_lookup(fs_client_table_t* table, int32_t context_id);

/* The state held for `context_id`, created at the VFS root with no open files
 * when it has none. Returns NULL only when a new chunk was needed and the heap
 * is exhausted. */
fs_client_state_t* fsmgr_client_get(fs_client_table_t* table, int32_t context_id);

/* Hands one open file of a released client to the caller, which closes it at
 * its backend (fs_manager_link.h, fsmgr_link_close_fd). */
typedef void (*fsmgr_client_close_fn)(void* user, int32_t backend_endpoint, int32_t backend_fd);

/* Release the state held for `context_id`, whose process has ended. Releasing a
 * context with no state is a no-op.
 *
 * Every open file is handed to `close_fd` once, and the slot is free at once:
 * the files' closes are the backends' induced CLOSEs from then on, queued per
 * backend until sent (docs/architecture/33-completion-ports.md, "The backend
 * link"), and a mount stays busy while any of them is owed. */
void fsmgr_client_release(fs_client_table_t* table, int32_t context_id,
                          fsmgr_client_close_fn close_fd, void* user);

/* Forget every open file in `state` without closing anything on a backend. Each
 * slot keeps its path buffer for the next file it holds. */
void fsmgr_client_reset_fds(fs_client_state_t* state);

/* Record a file the backend at `backend_endpoint` opened as `backend_fd` for
 * `state`, opened as the absolute `path` (truncated to FSMGR_PATH_MAX - 1 bytes;
 * NULL records none), and return the client's fd in *out_fd. Returns 0, or -1
 * when every one of the client's FSMGR_CLIENT_FD_CAP slots is in use. */
int fsmgr_client_fd_open(fs_client_state_t* state, int32_t backend_endpoint, int32_t backend_fd,
                         const char* path, int32_t* out_fd);

/* The open file the client knows as `fd`, or NULL. */
fsmgr_client_fd_t* fsmgr_client_fd(fs_client_state_t* state, int32_t fd);

/* The client closed `fd`; a no-op for an fd it does not hold. */
void fsmgr_client_fd_close(fs_client_state_t* state, int32_t fd);

/* Write the open files of the client whose context is `context_id` -- or of
 * every client, when `any` is set -- into `out` (`cap` bytes) as
 * fsmgr_open_file_t records, starting at position `cursor` (0 for the first
 * call). *out_written gets the bytes written,
 * *out_records the record count, and *out_next the cursor to continue from, or
 * 0 once the walk is complete. A position names a (client slot, fd) pair, and
 * slots never move, so continuing visits each file open throughout exactly
 * once. Returns 0, or -1 when `cap` cannot hold even the next record: an empty
 * answer would read as a complete listing, or as a cursor that never advances. */
int fsmgr_clients_list_open(fs_client_table_t* table, int32_t context_id, int any, uint32_t cursor,
                            uint8_t* out, uint32_t cap, uint32_t* out_written,
                            uint32_t* out_records, uint32_t* out_next);

#endif

/* fs_manager_types.h - shared structs and constants for the FS manager service */
#ifndef WASMOS_FS_MANAGER_TYPES_H
#define WASMOS_FS_MANAGER_TYPES_H

#include <stdint.h>

/* BLOCK_DESCRIPTOR_ID_MAX: a backend reports the canonical id of the device it
 * serves, so the table sizes that field to what the block layer can produce. */
#include "wasmos_driver_abi.h"

/* Slots per client-state chunk, not a global ceiling: the chunk list grows by
 * one FS_CLIENT_CHUNK_CAP-slot chunk from the bump heap whenever every existing
 * slot is taken, so the real limit is the heap. */
#define FS_CLIENT_CHUNK_CAP 32 /* max concurrent per-context client state slots */
/* Hard cap on simultaneously registered backends; a class event for a ninth
 * provider finds no free slot and is dropped. */
/* Simultaneously mounted filesystems. A default boot already uses seven (`/`,
 * `/init`, `/boot`, `/user`, `/wfs`, and two rule-placed tmpfs instances), so the
 * old ceiling of 8 left room for exactly one runtime mount -- and mounting is a
 * request now, not only a boot-time property. The table is static and each entry
 * is about a hundred bytes, so the headroom is cheap; exhaustion is reported
 * rather than silent (fsmgr_apply_backend_info). */
#define FS_BACKEND_CAP 16
/* Hard cap on open files per client context.  Exhausting it fails the open with
 * WASMOS_ERR_FS_NO_FD, after fs-manager has closed the backend fd again. */
#define FSMGR_CLIENT_FD_CAP 32 /* max forwarded open files per client context */

/* Whether the client stands at a VFS root that NO filesystem is mounted at, or in
 * a directory some backend owns. Once a root filesystem is mounted "/" routes to
 * it like any other path, so FS_MOUNT_ROOT is the degenerate case rather than the
 * normal one. */
typedef enum { FS_MOUNT_ROOT = 0, FS_MOUNT_BACKEND = 1 } fs_mount_t;

/* One open file, as seen by a client.  fs-manager hands the client the slot's
 * index in fs_client_state_t.fds[] as the fd, and keeps here the backend that
 * actually owns the file plus the fd that backend issued; every fd-carrying
 * request is rewritten through this mapping before being forwarded.  The
 * indirection is what stops one backend's fd numbers from colliding with
 * another's. Meaningful only while in_use is non-zero. */
typedef struct {
    uint8_t in_use;
    /* Only for a releasing client: a close for this file has been sent and is
     * awaiting the reply carrying close_request_id. The record stays until that
     * reply confirms it, so a close that fails or is refused can be retried. */
    uint8_t closing;
    int32_t backend_endpoint;
    int32_t backend_fd;
    int32_t close_request_id;
    /* The absolute path the file was opened as, for listing (lsof). Allocated
     * the first time this slot holds a file and kept with the slot across
     * every later open, close and client: fs-manager's heap never frees, so a
     * buffer per open would leak, and inline storage would cost every slot of
     * every client the full length whether used or not. NULL when the
     * allocation failed; the file is then listed without a path. */
    char* path;
} fsmgr_client_fd_t;

/* Longest mount path fs-manager will hold, NUL included. A mount is an absolute
 * canonical path ("/", "/boot", "/mnt/usb"), so this bounds mount DEPTH as well
 * as name length -- it was 16 bytes while a mount was a single top-level name,
 * which is not enough for a path. A backend reporting a longer one is refused
 * rather than truncated: a shortened mount path is a different mount. */
#define FSMGR_MOUNT_PATH_MAX 64

/* One registered FS backend (e.g. a FAT driver instance).
 * mount_path: the absolute canonical path this backend is mounted at, taken from
 * what the backend reports in FSMGR_IPC_BACKEND_INFO and normalized by
 * fsmgr_mount_path_from_reported. Nothing on this side supplies a default. */
typedef struct {
    uint8_t in_use;
    uint8_t kind;     /* FSMGR_BACKEND_BLOCK / FSMGR_BACKEND_PSEUDO / other */
    int32_t endpoint; /* IPC endpoint for this backend driver */
    /* Which filesystem this backend serves (FS_TYPE_*, abi/constants.yaml),
     * reported by the backend in FSMGR_IPC_BACKEND_INFO_RESP. `kind` cannot
     * answer this: it separates a block-backed backend from the initfs one, so
     * every block-backed backend shares one value whatever it mounts.
     * FS_TYPE_UNKNOWN when the backend reports no type. */
    uint32_t fs_type;
    uint8_t slot; /* slot index in the backend table */
    /* The canonical id of the block device this backend was given at spawn, as
     * the backend itself reports it -- empty for a filesystem with no device.
     *
     * It comes from the BACKEND rather than from device-manager because the
     * backend is the authority: it is the string it fingerprinted to find its
     * block server, and it is the one reported for every mount including the
     * ones device-manager and the kernel spawn. Asking device-manager instead is
     * what the retired backend_refresh_boot_meta did, and that could never run:
     * it was a synchronous query to a service that was itself blocked waiting on
     * fs-manager to answer its rules read. */
    char source_id[BLOCK_DESCRIPTOR_ID_MAX];
    char mount_path[FSMGR_MOUNT_PATH_MAX];
    /* The backend's process, from the class event or the class lookup that
     * found it. A mount's reply reports it. */
    int32_t pid;
    /* The mount's number, its name under /sys/mounts: given when the backend
     * takes its slot, counting from 0 in the order mounts are made, and never
     * given again while fs-manager runs, so a token of a mount that is gone
     * matches no later one (docs/architecture/40-sysfs.md, "Layout"). */
    uint32_t mount_id;
} fs_backend_t;

/* Longest VFS path fs-manager holds, NUL included: a client's working
 * directory, the path a request record carries from one symbolic-link hop to the
 * next, an open file's path. One limit for all three, because a path spliced from
 * a link target becomes a working directory or an open file's path unchanged. A
 * path whose result does not fit is refused, never shortened, so no client ends
 * up naming a different file than it asked for. */
#define FSMGR_PATH_MAX 1024

/* Per-IPC-context state: the client's working directory, plus the mount that
 * directory lives on and the backend serving it.
 *
 * cwd is the authority and is always a canonical absolute VFS path ("/",
 * "/wfs", "/wfs/docs"); mount and backend_endpoint are derived from it on every
 * chdir and cached here so a request need not re-route the directory itself.
 * Relative paths from the client are joined onto cwd before routing, which is
 * what makes a name mean the same directory for a spawned child as for its
 * spawner -- a child's state is a copy of its parent's cwd, not a fresh one. */
typedef struct {
    uint8_t in_use;
    /* The client's process has ended, and the slot is held only until its open
     * files are confirmed closed on their backends (fsmgr_client_orphan_closed). A
     * releasing slot belongs to no context, stands in no directory, and is not
     * claimable; its fds still count as open, because they are. */
    uint8_t releasing;
    /* Owning context of the requesting endpoint, so every endpoint a process
     * uses shares one cwd; falls back to the raw source endpoint id when the
     * owner cannot be resolved. */
    int32_t context_id;
    fs_mount_t mount;
    int32_t backend_endpoint; /* -1 only when no filesystem is mounted at "/" */
    char cwd[FSMGR_PATH_MAX];
    fsmgr_client_fd_t fds[FSMGR_CLIENT_FD_CAP];
} fs_client_state_t;

#endif

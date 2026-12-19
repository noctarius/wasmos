/* fs_wfs.c - the WFS filesystem driver.
 *
 * A `.wap` the device manager spawns for a block unit carrying a WFS volume.
 * Mounts it, registers under the fs-manager backend class, and serves FS IPC.
 *
 * Every operation is a task on the system coroutine runtime (see wfs_ops.h and
 * docs/architecture/32); this file is the pump and the wire format around them.
 * The ops themselves — mount, path resolution, directory scan, extent walk,
 * read — are host-tested without any of this, which is why this file stays thin.
 *
 * One request is served at a time. A task yields at every block boundary, so the
 * driver is not blocked on the device, but it does not interleave clients: the
 * block layer stages a single block and a second concurrent op would fight it
 * for the staging buffer. Interleaving needs a buffer per op, which is a change
 * to wfs_block, not to this file.
 *
 * ---- the files ------------------------------------------------------------
 *
 * Three layers, and the boundary between the first two is load-bearing rather
 * than decorative: the FORMAT layer touches no device and runs no task, which is
 * why its host suites link two files while every other suite links fifteen. A
 * change that gives a format file a block request has crossed a line.
 *
 * Each .c below has a paired header carrying its contract; only the header-only
 * files are named as such.
 *
 *   FORMAT — pure; on-disk structures and the arithmetic over them
 *     wfs_format.h    every on-disk struct, with its layout as _Static_assert
 *     wfs_status.h    the driver's view of the generated error codes
 *     wfs_types.h     the per-operation task contexts (declarations only)
 *     wfs_crc32c.c    CRC32C, and the uuid+location seeding (§13)
 *     wfs_super.c     superblock parse/validate, and where backups sit (§4, §5)
 *     wfs_bitmap.c    allocation bitmaps and the run search (§12)
 *     wfs_dirent.c    directory record insert/remove inside one block (§10)
 *     wfs_fd.c        the per-client open-file table
 *
 *   PLUMBING — the device and the runtime
 *     wfs_ops.c       the shared block client, runtime and event loop
 *     wfs_block.c     one block staged at a time, over BLOCK_IPC futures
 *
 *   OPERATIONS — tasks on the coroutine runtime, one file per operation
 *     wfs_mount.c     mount, group descriptors, object records
 *     wfs_extent.c    logical block -> physical block, inline and tree (§9)
 *     wfs_dir.c       directory scan and lookup (§10)
 *     wfs_path.c      path -> object, resolved component by component
 *     wfs_read.c      bytes out of an object (§16)
 *     wfs_write.c     bytes into an object; allocates where nothing is mapped
 *     wfs_truncate.c  set a size; frees or sparsens what changes
 *     wfs_alloc.c     take and release blocks and object records (§12)
 *     wfs_namespace.c create/mkdir/unlink/rmdir/rename over the two (§10)
 *     wfs_sync.c      record that the volume is mounted for writing (§4)
 */
#include "wasmos/api.h"
#include "wasmos/fs_listing.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_cast.h"
#include "wasmos_driver_abi.h"
#include <fcntl.h>

#include "wfs_block.h"
#include "wfs_dir.h"
#include "wfs_fd.h"
#include "wfs_mount.h"
#include "wfs_ops.h"
#include "wfs_path.h"
#include "wfs_namespace.h"
#include "wfs_read.h"
#include "wfs_sync.h"
#include "wfs_truncate.h"
#include "wfs_write.h"

#define WFS_SEND_RETRIES 64
/* A WRITE copies the client's bytes out of its buffer in pieces of this size. */
#define WFS_WRITE_STAGE 4096u

static int32_t g_proc_endpoint = -1;
static int32_t g_fs_endpoint = -1;
/* The endpoint that pulled this backend's info: fs-manager, which owns the
 * mount. Only it may end this process by unmounting. -1 until the first pull. */
static int32_t g_mount_owner = -1;
static int32_t g_reply_endpoint = -1;

static wasmos_wasm_runtime_t g_runtime;
static wasmos_sys_event_loop_t g_loop;
static wfs_block_t g_blk;
static wfs_volume_t g_vol;
static wfs_fd_table_t g_fds;

/* Mount identity reported to fs-manager on each backend-info pull. */
/* This driver's mount name, reported on an fs-manager pull. Held as plain bytes:
 * fs-manager is the CLIENT of that pull and supplies the buffer, so this driver
 * owns no transfer buffer for it. */
static char g_mount_name[32];
static int32_t g_mount_len = 0;
/* The `block` class instance of this driver's disk, from `id=`. Both the lookup
 * key and the `target` every transfer carries, and the ONLY device token this
 * driver takes. */
static uint32_t g_requested_instance = 0u;
/* The canonical id itself, kept as the STRING as well as the fingerprint because
 * fs-manager reports it in the mount table: a mount names the device it sits on
 * with the same id blkinfo prints and `mount -t`/`fsck.wfs` take. */
static char g_source_id[BLOCK_DESCRIPTOR_ID_MAX];
/* The `volume` class instance of the volume mounted here, DERIVED from the same
 * `id=` (see wfs_parse_volume_instance). 0 when no volume covers this device,
 * which is not an error: the claim is advisory. */
static uint32_t g_volume_instance = 0u;

/* The volume manager's endpoint, resolved once when the claim is taken and kept
 * for the release; see wfs_volume_claim for why it is not resolved twice. */
static int32_t g_volmgr_endpoint = -1;

/* Op contexts, static because a task's context must outlive its awaits and the
 * driver runs one op at a time. */
/* Per-client working directory. Scoped to the source endpoint for the same
 * reason an fd is: one client's cd must not move another's. A client with no
 * entry stands at the root, so the table only ever holds clients that moved. */

static wfs_path_ctx_t g_path;
static wfs_read_ctx_t g_read;
static wfs_write_ctx_t g_write;
static wfs_trunc_ctx_t g_trunc;
static wfs_dir_ctx_t g_dir;
static wfs_mount_ctx_t g_mount_ctx;
static uint8_t g_stage[WFS_WRITE_STAGE];

static void wfs_log(const char* msg) {
    int32_t n = 0;

    while (msg[n] != '\0') {
        n++;
    }
    if (n > 0) {
        (void)wasmos_console_write(addr_cast(int32_t, msg), n);
    }
}

/* Park permanently after a fatal init failure: wait on a private endpoint nobody
 * sends to, keeping the process alive rather than exiting, so the failure is
 * visible in the log instead of looking like a driver that was never spawned. */
static void wfs_stall(void) {
    int32_t ep = wasmos_ipc_create_endpoint();

    for (;;) {
        if (ep < 0 || wasmos_ipc_select_one(ep) < 0) {
            (void)wasmos_sched_yield();
        }
    }
}

static int32_t wfs_reply(int32_t dest, int32_t type, int32_t request_id, int32_t a0, int32_t a1) {
    return wasmos_sys_ipc_send_retry(
        dest, g_fs_endpoint, type, request_id, a0, a1, 0, 0, WFS_SEND_RETRIES);
}

/* Run one op to completion. The pump lives in wfs_ops so the namespace ops can
 * use it too; this name is kept because every call site below reads better with
 * it. */
static int32_t wfs_run(wasmos_wasm_task_resume_fn fn, void* ctx) {
    return wfs_ops_run(fn, ctx);
}

/* Copy a client's path out of the transfer buffer it borrowed to us. */
static wasmos_error_code_t wfs_take_path(int32_t buffer_id, uint32_t path_len, char* out,
                                         uint32_t out_len) {
    /* An EMPTY name is not an over-long one: it is a malformed request, and a
     * caller told "too long" would shorten a name it never sent. */
    if (path_len == 0u) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (path_len >= out_len) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    if (path_len + 1u > (uint32_t)wasmos_xfer_buffer_size()) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    if (wasmos_sys_buffer_read(buffer_id, out, (int32_t)path_len, 0) != 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    out[path_len] = '\0';
    return WASMOS_ERR_NONE;
}

/* Resolve `path` (`path_len` bytes, NUL-terminated) to an object in g_path,
 * reporting the outcome as a packed code. A final symbolic link is the answer
 * itself unless `follow_final`; a link the walk does not stop on as its answer
 * fails with WASMOS_ERR_FS_IS_SYMLINK and g_path describes it (wfs_path.h), for
 * the caller to redirect. */
static wasmos_error_code_t wfs_resolve_path(const char* path, uint32_t path_len, int follow_final) {
    wasmos_error_code_t rc;
    int32_t status;

    /* Relative to where the CLIENT stands, not to the root: `cat hello.txt`
     * inside a mount sends a bare name, and resolving it from the root would
     * look in the wrong directory — or find a different file of the same name. */
    rc = wfs_path_init_from(&g_path, &g_vol, WFS_OBJECT_ROOT, path, path_len);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    g_path.follow_final = follow_final ? 1u : 0u;
    status = wfs_run(wfs_path_task, &g_path);
    if (status != 0) {
        return (wasmos_error_code_t)status;
    }
    if (g_path.link) {
        return WASMOS_ERR_FS_IS_SYMLINK;
    }
    return g_path.found ? WASMOS_ERR_NONE : WASMOS_ERR_FS_NOT_FOUND;
}

/* Resolve a client path to an object, reporting the outcome as a packed code so
 * a caller can hand it straight to the client -- except FS_IS_SYMLINK, which
 * wfs_resolve_path documents and the caller answers with wfs_redirect. */
static wasmos_error_code_t wfs_resolve(int32_t buffer_id, uint32_t path_len, int follow_final) {
    static char path[WFS_PATH_MAX];
    wasmos_error_code_t rc;

    rc = wfs_take_path(buffer_id, path_len, path, sizeof(path));
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    return wfs_resolve_path(path, path_len, follow_final);
}

/* Re-read an object record into g_path.object, after something rewrote it. */
static wasmos_error_code_t wfs_reload_object(uint32_t object_id) {
    int32_t status;

    g_path.object.pc = WFS_OBJECT_PC_START;
    g_path.object.vol = &g_vol;
    g_path.object.object_id = object_id;
    g_path.object.err = WASMOS_ERR_NONE;
    status = wfs_run(wfs_object_task, &g_path.object);
    return status != 0 ? (wasmos_error_code_t)status : WASMOS_ERR_NONE;
}

/* Answer a request whose walk met the symbolic link `link_id` with
 * FS_IPC_SYMLINK_REDIRECT (abi/opcodes.yaml): its target goes to offset 0 of
 * the request's path buffer `buffer_id`, which fs-manager owns and lends
 * READ|WRITE at the transfer-buffer size, and fs-manager follows it. `consumed`
 * is the bytes of the path through the link's name and `which` the request's
 * path that was walked (1: RENAME's destination). This filesystem never follows
 * a link itself: a target may name another mount. */
static void wfs_redirect(int32_t src, int32_t request_id, int32_t buffer_id, uint32_t link_id,
                         uint32_t consumed, uint32_t which) {
    wasmos_error_code_t rc = wfs_reload_object(link_id);
    uint64_t size;
    int32_t status;

    if (rc != WASMOS_ERR_NONE) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, rc, 0);
        return;
    }
    size = g_path.object.out.size;
    if (g_path.object.out.type != WFS_TYPE_SYMLINK || size == 0u) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_CORRUPT, 0);
        return;
    }
    if (size > (uint64_t)wasmos_xfer_buffer_size()) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_PATH_TOO_LONG, 0);
        return;
    }
    wfs_read_init_sink(&g_read,
                       &g_vol,
                       &g_path.object.out,
                       g_path.object.inline_data,
                       0u,
                       buffer_id,
                       0u,
                       (uint32_t)size);
    status = wfs_run(wfs_read_task, &g_read);
    if (status != 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, 0);
        return;
    }
    if (g_read.done != (uint32_t)size) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_CORRUPT, 0);
        return;
    }
    (void)wasmos_sys_ipc_send_retry(src,
                                    g_fs_endpoint,
                                    FS_IPC_SYMLINK_REDIRECT,
                                    request_id,
                                    (int32_t)consumed,
                                    (int32_t)size,
                                    (int32_t)which,
                                    0,
                                    WFS_SEND_RETRIES);
}

/* A walk stopped at the link g_path describes: redirect through it. */
static void wfs_redirect_path(int32_t src, int32_t request_id, int32_t buffer_id) {
    wfs_redirect(src, request_id, buffer_id, g_path.object_id, g_path.link_consumed, 0u);
}

/* A namespace operation stopped at the link wfs_ns_link() names. */
static void wfs_redirect_ns(int32_t src, int32_t request_id, int32_t buffer_id) {
    const wfs_ns_link_t* l = wfs_ns_link();

    wfs_redirect(src, request_id, buffer_id, l->object_id, l->consumed, l->which);
}

/* ---- the operations ----------------------------------------------------- */

/* The context that owns the files a request from `src` opens or names. Files
 * belong to the sending PROCESS, not to the one endpoint a request arrived on:
 * fs-manager closes a dead client's files from a different endpoint of its own
 * than the one that opened them (wfs_fd.h). */
static int32_t wfs_fd_owner(int32_t src) {
    return wasmos_ipc_endpoint_owner(src);
}

/* OPEN: arg0 = path length, arg1 = O_* flags with FS_PATH_NOFOLLOW, arg2 = the
 * path's buffer.
 *
 * A final symbolic link is followed -- redirected -- unless the open says
 * O_NOFOLLOW, and then it is refused with FS_IS_SYMLINK: a link has no contents
 * to open. A missing file is created under O_CREAT only after the walk found no
 * link, so O_CREAT through a dangling link creates its target wherever
 * fs-manager resolves it. */
static void wfs_do_open(int32_t src, int32_t request_id, int32_t path_len, int32_t flags,
                        int32_t buffer_id) {
    static char open_path[WFS_PATH_MAX];
    int follow = ((uint32_t)flags & (uint32_t)FS_PATH_NOFOLLOW) == 0u;
    wasmos_error_code_t rc;
    int32_t fd;

    rc = wfs_take_path(buffer_id, (uint32_t)path_len, open_path, sizeof(open_path));
    if (rc == WASMOS_ERR_NONE) {
        rc = wfs_resolve_path(open_path, (uint32_t)path_len, follow);
    }
    if (rc == WASMOS_ERR_FS_NOT_FOUND && ((uint32_t)flags & (uint32_t)O_CREAT) != 0u) {
        rc = wfs_ns_create(&g_vol,
                           WFS_OBJECT_ROOT,
                           open_path,
                           (uint32_t)path_len,
                           (uint16_t)WFS_TYPE_FILE,
                           0644u,
                           0u,
                           0);
        if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
            wfs_redirect_ns(src, request_id, buffer_id);
            return;
        }
        if (rc == WASMOS_ERR_NONE) {
            rc = wfs_resolve_path(open_path, (uint32_t)path_len, follow);
        }
    }
    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_path(src, request_id, buffer_id);
        return;
    }
    if (rc != WASMOS_ERR_NONE) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, rc, 0);
        return;
    }
    if (g_path.object.out.type == WFS_TYPE_SYMLINK) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_IS_SYMLINK, 0);
        return;
    }
    if (g_path.object.out.type == WFS_TYPE_DIR) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_IS_DIR, 0);
        return;
    }
    /* O_TRUNC applies BEFORE the fd is handed out, so the size the fd latches is
     * the truncated one; the other order would leave a client writing against a
     * size the file no longer has. */
    if (((uint32_t)flags & (uint32_t)O_TRUNC) != 0u && g_path.object.out.size != 0u) {
        int32_t status;

        wfs_truncate_init(&g_trunc,
                          &g_vol,
                          g_path.object_id,
                          &g_path.object.out,
                          g_path.object.inline_data,
                          0u,
                          0u);
        status = (int32_t)wfs_truncate_run(&g_trunc);
        if (status != 0) {
            (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, 0);
            return;
        }
        /* Re-read: truncation rewrote the record, and the fd must latch what is
         * on disk rather than what was there before. */
        rc = wfs_reload_object(g_path.object_id);
        if (rc != WASMOS_ERR_NONE) {
            (void)wfs_reply(src, FS_IPC_ERROR, request_id, rc, 0);
            return;
        }
    }
    fd = wfs_fd_open(&g_fds,
                     wfs_fd_owner(src),
                     g_path.object_id,
                     g_path.object.out.size,
                     g_path.object.out.type,
                     g_path.object.out.flags,
                     (uint16_t)flags,
                     g_path.object.inline_data);
    if (fd < 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, fd, 0);
        return;
    }
    /* O_APPEND starts the cursor at the end, which is the whole of what the flag
     * means here: every write then extends from wherever the file ends. */
    if (((uint32_t)flags & (uint32_t)O_APPEND) != 0u) {
        wfs_open_file_t* f = wfs_fd_get(&g_fds, wfs_fd_owner(src), fd);

        if (f) {
            f->offset = f->size;
        }
    }
    (void)wfs_reply(src, FS_IPC_RESP, request_id, fd, 0);
}

/* The POSIX-shaped mode for `obj`: its permission bits with the FILE TYPE bits
 * merged in.
 *
 * WFS records the type in its own field and keeps `mode` to permissions alone,
 * but the FS ABI reports one mode, and every consumer reads the type out of it --
 * `S_ISDIR` in libc, and fs-manager when it validates a chdir target. Reporting
 * the on-disk mode unchanged therefore described every directory on a WFS volume
 * as a regular file.
 *
 * A type with no POSIX equivalent contributes no type bits rather than a wrong
 * one: an unknown type is better read as "not a directory, not a regular file"
 * than as either. */
static uint32_t wfs_stat_mode(const struct wfs_object* obj) {
    uint32_t mode = obj->mode & 0x0FFFu;

    switch (obj->type) {
    case WFS_TYPE_DIR:
        return mode | 0x4000u; /* S_IFDIR */
    case WFS_TYPE_FILE:
        return mode | 0x8000u; /* S_IFREG */
    case WFS_TYPE_SYMLINK:
        return mode | 0xA000u; /* S_IFLNK */
    default:
        return mode;
    }
}

/* STAT: arg0 = path length, arg1 = FS_PATH_NOFOLLOW or 0, arg2 = the path's
 * buffer. Replies with the size in arg0 and the mode in arg1. A final link is
 * redirected, or reported itself under FS_PATH_NOFOLLOW: S_IFLNK | 0777, with
 * the target's length as its size. */
static void wfs_do_stat(int32_t src, int32_t request_id, int32_t path_len, int32_t req_flags,
                        int32_t buffer_id) {
    wasmos_error_code_t rc = wfs_resolve(
        buffer_id, (uint32_t)path_len, ((uint32_t)req_flags & (uint32_t)FS_PATH_NOFOLLOW) == 0u);
    uint64_t size;
    int32_t reported;

    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_path(src, request_id, buffer_id);
        return;
    }
    if (rc != WASMOS_ERR_NONE) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, rc, 0);
        return;
    }
    /* The FS ABI carries size as int32 (#356), so a larger
     * object is reported at the ceiling rather than wrapped into a small
     * plausible size. */
    size = g_path.object.out.size;
    reported = size > 0x7FFFFFFFu ? 0x7FFFFFFF : (int32_t)size;
    (void)wfs_reply(
        src, FS_IPC_RESP, request_id, reported, (int32_t)(wfs_stat_mode(&g_path.object.out)));
}

/* READ: bytes of the file the fd names into the client's transfer buffer, at
 * its start, up to one buffer's worth.
 *
 * `upstream_borrow` is fs-manager's reborrow of the client's buffer to this
 * backend (docs/architecture/12-dma-transfers.md). Re-lent to the block server
 * for the length of this request, it lets runs of whole blocks land in the
 * client's buffer by the server's own transfer, one request per run; without it
 * -- a client talking to the backend directly -- every block is staged and
 * copied. */
static void wfs_do_read(int32_t src, int32_t request_id, int32_t fd, int32_t count,
                        int32_t buffer_id, int32_t upstream_borrow) {
    wfs_open_file_t* f = wfs_fd_get(&g_fds, wfs_fd_owner(src), fd);
    wfs_block_t* b = wfs_ops_block();
    uint32_t want;
    int armed;
    int32_t status;
    struct wfs_object obj;

    if (!f) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BAD_FD, 0);
        return;
    }
    if (count < 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BAD_ARGS, 0);
        return;
    }
    want = (uint32_t)count;
    if (want > (uint32_t)wasmos_xfer_buffer_size()) {
        want = (uint32_t)wasmos_xfer_buffer_size();
    }

    /* The fd carries what open latched; the extent map lives in the object
     * record, which the fd does not carry, so a non-inline read resolves the
     * record once per request. */
    obj = (struct wfs_object){0};
    obj.object_id = f->object_id;
    obj.type = f->type;
    obj.flags = f->flags;
    obj.size = f->size;
    if ((f->flags & WFS_OBJ_INLINE_DATA) == 0u) {
        g_path.object.pc = WFS_OBJECT_PC_START;
        g_path.object.vol = &g_vol;
        g_path.object.object_id = f->object_id;
        g_path.object.err = WASMOS_ERR_NONE;
        status = wfs_run(wfs_object_task, &g_path.object);
        if (status != 0) {
            (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, 0);
            return;
        }
        obj = g_path.object.out;
    }

    armed = wfs_block_direct_arm(b, upstream_borrow);
    wfs_read_init_sink(&g_read, &g_vol, &obj, f->inline_data, f->offset, buffer_id, 0u, want);
    status = wfs_run(wfs_read_task, &g_read);
    if (armed) {
        wfs_block_direct_disarm(b);
    }
    if (status != 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, 0);
        return;
    }
    f->offset += g_read.done;
    (void)wfs_reply(src, FS_IPC_RESP, request_id, (int32_t)g_read.done, 0);
}

/* WRITE: bytes from the client's buffer into the file the fd names.
 *
 * Mirrors wfs_do_read, including its per-chunk re-fetch of the object record:
 * the fd does not carry the extent map, and the write UPDATES that map, so each
 * chunk must start from what is on disk rather than from a stale copy. Skipping
 * the re-fetch would let a second chunk allocate against the first chunk's
 * pre-write map and lose its extent. */
static void wfs_do_write(int32_t src, int32_t request_id, int32_t fd, int32_t count,
                         int32_t buffer_id) {
    wfs_open_file_t* f = wfs_fd_get(&g_fds, wfs_fd_owner(src), fd);
    uint32_t want;
    uint32_t done = 0u;

    if (!f) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BAD_FD, 0);
        return;
    }
    /* An fd-mode violation, distinct from a read-only VOLUME: this fd was opened
     * for reading, whatever the volume permits. */
    if (!wfs_fd_writable(f)) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_ACCESS, 0);
        return;
    }
    if (count < 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BAD_ARGS, 0);
        return;
    }
    want = (uint32_t)count;
    if (want > (uint32_t)wasmos_xfer_buffer_size()) {
        want = (uint32_t)wasmos_xfer_buffer_size();
    }

    while (done < want) {
        uint32_t chunk = want - done;
        wasmos_error_code_t rc;
        int32_t status;

        if (chunk > WFS_WRITE_STAGE) {
            chunk = WFS_WRITE_STAGE;
        }
        if (wasmos_sys_buffer_read(buffer_id, g_stage, (int32_t)chunk, (int32_t)done) != 0) {
            (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BUFFER, 0);
            return;
        }
        rc = wfs_reload_object(f->object_id);
        if (rc != WASMOS_ERR_NONE) {
            (void)wfs_reply(src, FS_IPC_ERROR, request_id, rc, 0);
            return;
        }
        wfs_write_init(&g_write,
                       &g_vol,
                       f->object_id,
                       &g_path.object.out,
                       g_path.object.inline_data,
                       f->offset + done,
                       g_stage,
                       chunk,
                       0u);
        status = (int32_t)wfs_write_run(&g_write);
        if (status != 0) {
            /* Report what landed alongside the failure: a partial write is not a
             * failed write, and a client that resends from zero would duplicate
             * the bytes already on disk. */
            (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, (int32_t)done);
            return;
        }
        done += g_write.done;
        if (g_write.done < chunk) {
            break;
        }
    }

    f->offset += done;
    /* The fd's cached size follows, so a later read through the same fd is not
     * clamped against the size the file had at open. */
    if (f->offset > f->size) {
        f->size = f->offset;
    }
    (void)wfs_reply(src, FS_IPC_RESP, request_id, (int32_t)done, 0);
}

/* MKDIR / UNLINK / RMDIR: one path in fs-manager's buffer (arg0 = length,
 * arg2 = buffer id). The final component is never followed (wfs_namespace.h);
 * a link before it is redirected. */
static void wfs_do_namespace(int32_t src, int32_t request_id, int32_t type, int32_t path_len,
                             int32_t buffer_id) {
    static char path[WFS_PATH_MAX];
    wasmos_error_code_t rc = wfs_take_path(buffer_id, (uint32_t)path_len, path, sizeof(path));
    uint32_t id = 0u;

    if (rc != WASMOS_ERR_NONE) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, rc, 0);
        return;
    }
    switch (type) {
    case FS_IPC_MKDIR_REQ:
        rc = wfs_ns_create(&g_vol,
                           WFS_OBJECT_ROOT,
                           path,
                           (uint32_t)path_len,
                           (uint16_t)WFS_TYPE_DIR,
                           0755u,
                           0u,
                           &id);
        break;
    case FS_IPC_UNLINK_REQ:
        rc = wfs_ns_unlink(&g_vol, WFS_OBJECT_ROOT, path, (uint32_t)path_len, 0u);
        break;
    case FS_IPC_RMDIR_REQ:
        rc = wfs_ns_rmdir(&g_vol, WFS_OBJECT_ROOT, path, (uint32_t)path_len, 0u);
        break;
    default:
        rc = WASMOS_ERR_FS_UNSUPPORTED;
        break;
    }
    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_ns(src, request_id, buffer_id);
        return;
    }
    (void)wfs_reply(src,
                    rc == WASMOS_ERR_NONE ? FS_IPC_RESP : FS_IPC_ERROR,
                    request_id,
                    rc == WASMOS_ERR_NONE ? 0 : rc,
                    0);
}

/* RENAME carries BOTH paths in one buffer: the source at offset 0 and the
 * destination at arg0 + 1, which is the convention fs-manager's routing already
 * rewrites them under. */
static void wfs_do_rename(int32_t src, int32_t request_id, int32_t from_len, int32_t to_len,
                          int32_t buffer_id) {
    static char from[WFS_PATH_MAX];
    static char to[WFS_PATH_MAX];
    wasmos_error_code_t rc;

    if (from_len <= 0 || to_len <= 0 || (uint32_t)from_len >= sizeof(from) ||
        (uint32_t)to_len >= sizeof(to)) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_PATH_TOO_LONG, 0);
        return;
    }
    if (wasmos_sys_buffer_read(buffer_id, from, from_len, 0) != 0 ||
        wasmos_sys_buffer_read(buffer_id, to, to_len, from_len + 1) != 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BUFFER, 0);
        return;
    }
    from[from_len] = '\0';
    to[to_len] = '\0';
    rc = wfs_ns_rename(&g_vol, WFS_OBJECT_ROOT, from, (uint32_t)from_len, to, (uint32_t)to_len, 0u);
    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_ns(src, request_id, buffer_id);
        return;
    }
    (void)wfs_reply(src,
                    rc == WASMOS_ERR_NONE ? FS_IPC_RESP : FS_IPC_ERROR,
                    request_id,
                    rc == WASMOS_ERR_NONE ? 0 : rc,
                    0);
}

/* The longest target SYMLINK stores: fs-manager's path limit (FSMGR_PATH_MAX),
 * so any target fs-manager accepts and could follow fits. The format itself
 * has no limit (§20); a longer host link written by mkfs_wfs still redirects. */
#define WFS_SYMLINK_TARGET_MAX 1024u

/* SYMLINK: the link's path at offset 0 (arg0 bytes) and its target at arg0 + 1
 * (arg1 bytes), as fs-manager writes them. The target is stored verbatim and
 * need not exist; an existing entry at the path, a link included, is EXISTS. A
 * path of WFS_PATH_MAX bytes or more, or a target past WFS_SYMLINK_TARGET_MAX,
 * is PATH_TOO_LONG. */
static void wfs_do_symlink(int32_t src, int32_t request_id, int32_t path_len, int32_t target_len,
                           int32_t buffer_id) {
    static char path[WFS_PATH_MAX];
    static char target[WFS_SYMLINK_TARGET_MAX];
    wasmos_error_code_t rc;

    if (path_len <= 0 || target_len <= 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BAD_ARGS, 0);
        return;
    }
    if ((uint32_t)path_len >= sizeof(path) || (uint32_t)target_len > sizeof(target)) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_PATH_TOO_LONG, 0);
        return;
    }
    if (wasmos_sys_buffer_read(buffer_id, path, path_len, 0) != 0 ||
        wasmos_sys_buffer_read(buffer_id, target, target_len, path_len + 1) != 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BUFFER, 0);
        return;
    }
    path[path_len] = '\0';
    rc = wfs_ns_symlink(
        &g_vol, WFS_OBJECT_ROOT, path, (uint32_t)path_len, target, (uint32_t)target_len, 0u, 0);
    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_ns(src, request_id, buffer_id);
        return;
    }
    (void)wfs_reply(src,
                    rc == WASMOS_ERR_NONE ? FS_IPC_RESP : FS_IPC_ERROR,
                    request_id,
                    rc == WASMOS_ERR_NONE ? 0 : rc,
                    0);
}

static void wfs_do_seek(int32_t src, int32_t request_id, int32_t fd, int32_t delta,
                        int32_t whence) {
    wfs_open_file_t* f = wfs_fd_get(&g_fds, wfs_fd_owner(src), fd);
    int64_t result;

    if (!f) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_BAD_FD, 0);
        return;
    }
    result = wfs_fd_seek(f, (int64_t)delta, whence);
    if (result < 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, (int32_t)result, 0);
        return;
    }
    if (result > 0x7FFFFFFF) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_RANGE, 0);
        return;
    }
    (void)wfs_reply(src, FS_IPC_RESP, request_id, (int32_t)result, 0);
}

/* READDIR: list the directory the request names into the client's buffer, from
 * the request's cursor, as many whole lines as fit (wasmos/fs_listing.h), and
 * answer once with bytes, entries and the cursor to continue from.
 *
 * Directories carry a trailing "/" and symbolic links a trailing "/@" (the
 * record's type byte; a link is not followed), which is what the CLI renders. "." and ".."
 * are NOT listed: `cd ..` resolves through the records whether or not they
 * appear here, and the cursor counts only the entries that are listed. */
static void wfs_do_readdir(int32_t src, int32_t request_id, int32_t size, int32_t buffer_id) {
    static char path[WFS_PATH_MAX];
    fs_listing_t listing;
    uint32_t path_len = 0;
    int32_t status;
    uint32_t scanned = 0;

    /* The directory is the one the request NAMES. This driver holds no working
     * directory: fs-manager owns the cwd and resolves it to a mount-relative
     * path before forwarding, so a listing depends on the request rather than on
     * what the previous one left behind. */
    status = fs_listing_begin(&listing,
                              buffer_id,
                              size,
                              wasmos_ipc_endpoint_owner(src),
                              path,
                              (uint32_t)sizeof(path),
                              &path_len);
    if (status == WASMOS_ERR_NONE && path_len == 0u) {
        status = WASMOS_ERR_FS_BAD_ARGS;
    }
    if (status == WASMOS_ERR_NONE) {
        status = wfs_resolve_path(path, path_len, 1);
    }
    /* The directory is fs-manager's working directory, already resolved, so a
     * link on the way to it means one replaced a directory since: NOT_FOUND, as
     * for any directory that is gone. */
    if (status == WASMOS_ERR_FS_IS_SYMLINK) {
        status = WASMOS_ERR_FS_NOT_FOUND;
    }
    if (status != WASMOS_ERR_NONE) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, 0);
        return;
    }

    g_path.object.pc = WFS_OBJECT_PC_START;
    g_path.object.vol = &g_vol;
    g_path.object.object_id = g_path.object_id;
    g_path.object.err = WASMOS_ERR_NONE;
    status = wfs_run(wfs_object_task, &g_path.object);
    if (status != 0) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, 0);
        return;
    }
    if (g_path.object.out.type != WFS_TYPE_DIR) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_NOT_DIR, 0);
        return;
    }

    wfs_dir_lookup_init(&g_dir, &g_vol, &g_path.object.out, 0, 0u);
    for (;;) {
        status = wfs_run(wfs_dir_task, &g_dir);
        if (status != 0) {
            (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, 0);
            return;
        }
        if (!g_dir.found) {
            break;
        }
        /* Skip the two records every directory carries. */
        if (!(g_dir.name_length == 1u && g_dir.name[0] == '.') &&
            !(g_dir.name_length == 2u && g_dir.name[0] == '.' && g_dir.name[1] == '.') &&
            !fs_listing_add(&listing,
                            (const char*)g_dir.name,
                            g_dir.name_length,
                            g_dir.type == WFS_TYPE_DIR       ? FS_LISTING_DIR
                            : g_dir.type == WFS_TYPE_SYMLINK ? FS_LISTING_LINK
                                                             : FS_LISTING_FILE)) {
            break;
        }
        /* Resume in the block already staged: offering an entry sends no block
         * requests, so what the scan left staged is still there. */
        g_dir.pc = WFS_DIR_PC_SCAN;
        g_dir.found = 0u;
        if (++scanned > 4096u) {
            /* A directory that never ends is a corrupt one; refuse rather than
             * scan forever. */
            (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_CORRUPT, 0);
            return;
        }
    }
    status = fs_listing_status(&listing);
    if (status != WASMOS_ERR_NONE) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, status, 0);
        return;
    }
    int32_t bytes = 0;
    int32_t entries = 0;
    int32_t next = 0;
    fs_listing_reply(&listing, &bytes, &entries, &next);
    (void)wasmos_sys_ipc_send_retry(
        src, g_fs_endpoint, FS_IPC_RESP, request_id, 0, bytes, entries, next, WFS_SEND_RETRIES);
}

static void wfs_do_close(int32_t src, int32_t request_id, int32_t fd) {
    wasmos_error_code_t rc = wfs_fd_close(&g_fds, wfs_fd_owner(src), fd);

    if (rc != WASMOS_ERR_NONE) {
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, rc, 0);
        return;
    }
    (void)wfs_reply(src, FS_IPC_RESP, request_id, 0, 0);
}

/* ---- fs-manager identity ------------------------------------------------ */

static void wfs_report_backend_info(int32_t dst, int32_t request_id, int32_t buffer_id) {
    /* The mount's owner, learned rather than configured: fs-manager is the only
     * thing that pulls backend info, and it does so before this driver reports
     * ready. Recorded because an UNMOUNT ends this process, and the sender of a
     * shutdown is otherwise unchecked -- IPC authenticates the SOURCE endpoint's
     * owner, not its authority. */
    g_mount_owner = dst;
    int32_t name_len = 0;
    int32_t source_len = 0;

    if (buffer_id > 0 && g_mount_len > 0 &&
        wasmos_xfer_buffer_write(buffer_id, g_mount_name, g_mount_len, 0) == 0) {
        name_len = g_mount_len;
    }
    /* The device id follows the mount name in the same buffer, delimited by the
     * lengths rather than by a terminator. Written only when the name was, since
     * its offset is the name's length. */
    if (name_len > 0) {
        int32_t id_len = (int32_t)strlen(g_source_id);
        if (id_len > 0 && wasmos_xfer_buffer_write(buffer_id, g_source_id, id_len, name_len) == 0) {
            source_len = id_len;
        }
    }
    (void)wasmos_sys_ipc_send_retry(dst,
                                    g_fs_endpoint,
                                    FSMGR_IPC_BACKEND_INFO_RESP,
                                    request_id,
                                    FSMGR_BACKEND_BLOCK,
                                    FS_TYPE_WFS,
                                    name_len,
                                    source_len,
                                    WFS_SEND_RETRIES);
}

/* The value of `name` in the space-separated startup blob, or NULL when absent.
 * The returned pointer is INTO the blob and is not NUL-terminated: a caller
 * copies up to the next space.
 *
 * Anchored at a token boundary. An unanchored search finds `id=` inside
 * `partuuid=`, which ends in those same three characters -- and the value it
 * would return is the tail of a GUID. */
static const char* wfs_find_token_value(const char* args, const char* name) {
    uint32_t i;

    for (i = 0; args[i] != '\0'; ++i) {
        uint32_t k = 0;

        if (i != 0u && args[i - 1u] != ' ') {
            continue;
        }
        while (name[k] != '\0' && args[i + k] == name[k]) {
            ++k;
        }
        if (name[k] == '\0') {
            return &args[i + k];
        }
    }
    return 0;
}

/* Resolve this instance's disk through the `block` service CLASS, matching the
 * instance the disk's canonical id fingerprints to.
 *
 * By class rather than by the plain `block` NAME, because a name resolves to one
 * provider for the whole system: it could only ever reach whichever backend
 * registered the name, so a rule could not mount WFS on any other backend however
 * well that backend worked. Resolving by name is what made this driver silently
 * ATA-shaped -- it worked only while ATA was the sole block backend.
 *
 * Returns the provider's endpoint, or -1 while it has not registered yet; the
 * caller retries, since a filesystem may be spawned before its disk's driver has
 * finished coming up. */
static int32_t wfs_lookup_block_server(uint32_t instance, int32_t request_id) {
    svc_class_entry_t providers[8];
    /* TODO(#139): a synchronous class lookup; the driver blocks in it, unable to
     * serve anything else, until the process manager answers. */
    int32_t n = wasmos_svc_lookup_class(g_proc_endpoint,
                                        g_reply_endpoint,
                                        "block",
                                        providers,
                                        (int32_t)(sizeof(providers) / sizeof(providers[0])),
                                        request_id);
    int32_t i;

    if (n < 0) {
        return -1;
    }
    if (n > (int32_t)(sizeof(providers) / sizeof(providers[0]))) {
        n = (int32_t)(sizeof(providers) / sizeof(providers[0]));
    }
    for (i = 0; i < n; ++i) {
        if (providers[i].instance == instance) {
            return (int32_t)providers[i].endpoint;
        }
    }
    return -1;
}

/* Startup-argument blob this driver reads. Sized for
 * `driver=<name> unit=<n> id=<canonical id> mount=<path>`, whose id alone may be
 * BLOCK_DESCRIPTOR_ID_MAX bytes. The process manager truncates at
 * WASMOS_STARTUP_ARGS_MAX, so nothing longer can arrive. */
#define WFS_STARTUP_ARGS_MAX 192

/* Copy one token's value out of the blob. Refuses a value that does not fit
 * rather than truncating it: a truncated path is a different, valid-looking
 * path, and a truncated id fingerprints to a device nobody registered. */
static int wfs_copy_token(const char* args, const char* name, char* out, uint32_t out_cap) {
    const char* token = wfs_find_token_value(args, name);
    uint32_t n = 0;

    if (!token || !out || out_cap == 0u) {
        return -1;
    }
    while (n + 1u < out_cap && token[n] != '\0' && token[n] != ' ') {
        out[n] = token[n];
        ++n;
    }
    out[n] = '\0';
    if (n == 0u || (token[n] != '\0' && token[n] != ' ')) {
        return -1;
    }
    return 0;
}

/* The `block` class instance of this driver's disk: the fingerprint of the
 * canonical id in `id=`.
 *
 * It is both how the provider is found in the class registry and how the
 * provider is told which of its disks a transfer means, since several instances
 * share one endpoint. NOT rebuilt from driver= and unit= here: a second place
 * that spells the id is a second place that can disagree with the publisher, and
 * a disagreement leaves this driver waiting forever on an instance nobody holds.
 * Returns 0, which no valid device has. */
static uint32_t wfs_parse_requested_instance(void) {
    char args[WFS_STARTUP_ARGS_MAX];
    char id[BLOCK_DESCRIPTOR_ID_MAX];

    if (wasmos_startup_args(args, sizeof(args)) == 0u) {
        return 0u;
    }
    if (wfs_copy_token(args, "id=", id, sizeof(id)) != 0) {
        return 0u;
    }
    /* Held only once the id is known good, so g_source_id never reports a disk
     * this driver refused to address. */
    str_copy(g_source_id, sizeof(g_source_id), id);
    return wasmos_block_fingerprint(id);
}

/* The `volume` class instance of the volume this driver mounts.
 *
 * DERIVED here rather than asked for: a volume's canonical id is `volume:`
 * prefixed to its backing device's (architecture/37-volume-manager.md §3), and
 * its class instance is the fingerprint of that. Both sides build the same
 * string from the same `id=`, so nothing has to carry the value and there is no
 * second spelling to disagree with the publisher.
 *
 * Returns 0 -- which no volume has -- when `id=` is missing or the prefixed form
 * would not fit. A truncated id fingerprints to a value nobody registered, so
 * silently shortening it would claim some other volume, or none. */
static uint32_t wfs_parse_volume_instance(void) {
    char args[WFS_STARTUP_ARGS_MAX];
    char id[BLOCK_DESCRIPTOR_ID_MAX];
    char volume_id[VOLUME_DESCRIPTOR_ID_MAX];
    static const char prefix[] = "volume:";
    uint32_t n = 0;
    uint32_t i = 0;

    if (wasmos_startup_args(args, sizeof(args)) == 0u) {
        return 0u;
    }
    if (wfs_copy_token(args, "id=", id, sizeof(id)) != 0) {
        return 0u;
    }
    while (prefix[n] != '\0') {
        volume_id[n] = prefix[n];
        ++n;
    }
    while (id[i] != '\0') {
        if (n + 1u >= sizeof(volume_id)) {
            return 0u;
        }
        volume_id[n++] = id[i++];
    }
    volume_id[n] = '\0';
    return wasmos_block_fingerprint(volume_id);
}

/* Record or release this driver's claim on the volume it mounted.
 *
 * ADVISORY, and deliberately fire-and-forget. The volume manager is not in the
 * I/O path (architecture/37-volume-manager.md §5), so the claim changes nothing
 * about this mount -- it is what `fsck.wfs` consults before touching a volume a
 * filesystem may be writing. Blocking the mount on the round trip would make an
 * advisory record able to stall a boot; the reply is handled in wfs_dispatch
 * instead, where a refusal can be reported without anyone waiting for it.
 *
 * A volume that no volume manager published is simply not claimed. That is the
 * ordinary case for a driver spawned by a `SUBSYSTEM=="block"` rule, and it is
 * why nothing here treats a failed lookup as an error. */
static void wfs_volume_claim(int32_t claim) {
    /* Sized to the volume manager's own capacity (MAX_VOLUMES in
     * volume_manager.zig). wasmos_svc_lookup_class writes min(total, cap)
     * entries and returns the TOTAL, so a smaller array does not fail -- it
     * silently returns a prefix, and a volume outside it would be read as
     * absent. A claim skipped that way leaves a mounted filesystem looking
     * unmounted to everything that consults the flag. */
    svc_class_entry_t providers[16];
    int32_t n;
    int32_t i;

    if (g_volume_instance == 0u) {
        return;
    }
    /* Resolved once and kept, because the RELEASE runs inside the reactor:
     * wasmos_svc_lookup_class blocks on g_reply_endpoint while DISCARDING every
     * message that is not its reply, and that endpoint is where this driver's
     * outstanding block replies land. A lookup there would consume one and
     * leave the operation it belonged to unable to complete. The claim is taken
     * at mount, where nothing is in flight. */
    if (g_volmgr_endpoint < 0) {
        /* TODO(#139): synchronous, like wfs_lookup_block_server's lookup. */
        n = wasmos_svc_lookup_class(g_proc_endpoint,
                                    g_reply_endpoint,
                                    "volume",
                                    providers,
                                    (int32_t)(sizeof(providers) / sizeof(providers[0])),
                                    1);
        if (n < 0) {
            return;
        }
        if (n > (int32_t)(sizeof(providers) / sizeof(providers[0]))) {
            n = (int32_t)(sizeof(providers) / sizeof(providers[0]));
        }
        for (i = 0; i < n; ++i) {
            if (providers[i].instance == g_volume_instance) {
                g_volmgr_endpoint = (int32_t)providers[i].endpoint;
                break;
            }
        }
    }
    if (g_volmgr_endpoint < 0) {
        return;
    }
    (void)wasmos_sys_ipc_send_retry(g_volmgr_endpoint,
                                    g_fs_endpoint,
                                    VOLUME_IPC_CLAIM_REQ,
                                    1,
                                    (int32_t)g_volume_instance,
                                    claim,
                                    0,
                                    0,
                                    WFS_SEND_RETRIES);
}

/* The VFS path this volume mounts at, from `mount=`.
 *
 * The rule that spawned this driver chose it and the device manager delivers it
 * at spawn; nothing is asked back afterwards. The retired
 * DEVMGR_QUERY_BLOCK_MOUNT_REQ answered a query keyed on the disk unit, which
 * two volumes on one disk share, so it could not say which of them was meant. */
static int wfs_parse_requested_mount(char* out, uint32_t out_cap) {
    char args[WFS_STARTUP_ARGS_MAX];

    if (!out || out_cap == 0u) {
        return -1;
    }
    out[0] = '\0';
    if (wasmos_startup_args(args, sizeof(args)) == 0u) {
        return -1;
    }
    return wfs_copy_token(args, "mount=", out, out_cap);
}

/* WASMOS_IPC_SHUTDOWN_REQ: the clean unmount.
 *
 * Reconciles the free counters the superblock carries and records
 * WFS_STATE_CLEAN, which is the only thing that tells the next mount its log
 * holds nothing to replay (§15). The volume is left mounted -- nothing revokes
 * the endpoint, and a request arriving after this is served -- because the
 * machine is going down either way and refusing would only turn a late read into
 * an error the caller cannot act on.
 *
 * DONE is sent whether or not the write succeeded. The sequence has no failure
 * reply and nothing to do with one: a volume whose clean mark did not land
 * mounts read-only next boot and replays, which is exactly what happens when a
 * volume misses the sequence entirely.
 *
 * A read-only volume has nothing to record, and wfs_sync_task refuses one, so it
 * answers without a write.
 */
/* Set once an UNMOUNT quiesce has been answered, so the reactor leaves its loop
 * and this process ends. Read only by the loop in initialize. */
static uint8_t g_unmounted = 0;

static void wfs_do_shutdown(int32_t src, int32_t request_id, int32_t reason) {
    static wfs_sync_ctx_t sync;
    /* Whether this mount is actually ending. The same test gates the claim
     * release here and the g_unmounted latch at the bottom, because they are
     * the same question asked twice.
     *
     * IPC checks that a message came from the endpoint it claims, not that its
     * sender is entitled to what it asks, so an ordinary client that found this
     * backend through the `fs.backend` class can send an UNMOUNT this driver
     * refuses. Releasing the claim for a refused unmount would leave a live
     * mount looking unheld to `fsck.wfs`, `mkfs.wfs` and the partition
     * manager's retirement -- all three of which would then be free to act on a
     * volume this driver is still writing to. */
    const int ending =
        (reason != WASMOS_SHUTDOWN_REASON_UNMOUNT) || (g_mount_owner >= 0 && src == g_mount_owner);

    /* Released before the clean mark is written, not after: once this returns
     * DONE the driver may be torn down at any moment, and a claim that outlives
     * its holder makes the volume permanently unrecheckable. Releasing early
     * costs nothing -- the machine is going down, so nothing is going to check
     * this volume in the window. */
    if (ending) {
        wfs_volume_claim(0);
    }
    if (g_vol.mounted && !g_vol.super.read_only) {
        /* Static and zeroed rather than a stack local: it carries a coroutine
         * record, which must be zeroed before the task starts it, and the guest
         * stack this driver runs on has no room to spare for a context this
         * size. Static is safe because the sequence notifies a participant once. */
        memset(&sync, 0, sizeof(sync));
        sync.vol = &g_vol;
        sync.state = (uint32_t)WFS_STATE_CLEAN;
        if (wfs_run(wfs_sync_task, &sync) != 0) {
            wfs_log("[fs-wfs] clean unmount failed\n");
        } else {
            wfs_log("[fs-wfs] unmounted clean\n");
        }
    }
    (void)wfs_reply(src, WASMOS_IPC_SHUTDOWN_DONE, request_id, 0, 0);
    /* Recorded AFTER the clean mark and after DONE, never before either. An
     * UNMOUNT quiesce ends this process -- the machine keeps running and the path
     * may be mounted again, while this process still holds the `fs.backend` class
     * instance and service name derived from that mount, so a surviving backend
     * blocks its own replacement. A machine shutdown sets nothing: the sequence
     * is sequential and the PM decides when each participant goes.
     *
     * The reactor checks this between messages rather than exiting here: the
     * clean mark is the one thing this driver exists to get right, and leaving
     * mid-handler is how a filesystem loses it. */
    /* Only the mount's OWNER may end this process. IPC checks that a message came
     * from the endpoint it claims, not that its sender is entitled to what it
     * asks, so an ordinary client that found this backend through the
     * `fs.backend` class could otherwise unmount it by naming reason 2 --
     * bypassing fs-manager's busy and bootstrap rules. A machine shutdown is not
     * gated: it does not end this process here. */
    if (reason == WASMOS_SHUTDOWN_REASON_UNMOUNT) {
        if (ending) {
            g_unmounted = 1;
        } else {
            wfs_log("[fs-wfs] ignoring an unmount from something that does not own this mount\n");
        }
    }
}

/* ---- dispatch ----------------------------------------------------------- */

static void wfs_dispatch(int32_t type, int32_t src, int32_t request_id, int32_t a0, int32_t a1,
                         int32_t a2, int32_t a3) {
    switch (type) {
    case WASMOS_IPC_SHUTDOWN_REQ:
        wfs_do_shutdown(src, request_id, a0);
        return;
    case FSMGR_IPC_BACKEND_INFO_REQ:
        wfs_report_backend_info(src, request_id, a0);
        return;
    case FS_IPC_READY_REQ:
        (void)wfs_reply(src,
                        g_vol.mounted ? FS_IPC_RESP : FS_IPC_ERROR,
                        request_id,
                        g_vol.mounted ? 0 : WASMOS_ERR_FS_NOT_READY,
                        0);
        return;
    case FS_IPC_OPEN_REQ:
        wfs_do_open(src, request_id, a0, a1, a2);
        return;
    case FS_IPC_STAT_REQ:
        wfs_do_stat(src, request_id, a0, a1, a2);
        return;
    case FS_IPC_READ_REQ:
        wfs_do_read(src, request_id, a0, a1, a2, a3);
        return;
    case FS_IPC_WRITE_REQ:
        wfs_do_write(src, request_id, a0, a1, a2);
        return;
    case FS_IPC_SEEK_REQ:
        wfs_do_seek(src, request_id, a0, a1, a2);
        return;
    case FS_IPC_CLOSE_REQ:
        wfs_do_close(src, request_id, a0);
        return;
    case FS_IPC_READDIR_REQ:
        wfs_do_readdir(src, request_id, a0, a2);
        return;
    case FS_IPC_MKDIR_REQ:
    case FS_IPC_UNLINK_REQ:
    case FS_IPC_RMDIR_REQ:
        wfs_do_namespace(src, request_id, type, a0, a2);
        return;
    case FS_IPC_RENAME_REQ:
        wfs_do_rename(src, request_id, a0, a1, a2);
        return;
    case FS_IPC_SYMLINK_REQ:
        wfs_do_symlink(src, request_id, a0, a1, a2);
        return;
    case VOLUME_IPC_RESP:
        /* The volume manager acknowledging a claim this driver sent
         * fire-and-forget. Nothing waits on it; it is consumed here so the
         * default below does not answer a reply with an error. */
        return;
    case VOLUME_IPC_ERROR:
        /* A claim that did not take. The mount stands either way -- the record
         * is advisory -- but `fsck.wfs` will not know this volume is in use, so
         * the loss is worth a line rather than silence. */
        wfs_log("[fs-wfs] volume claim refused\n");
        return;
    default:
        /* WRITE-side opcodes this driver does not implement at all. */
        (void)wfs_reply(src, FS_IPC_ERROR, request_id, WASMOS_ERR_FS_UNSUPPORTED, 0);
        return;
    }
}

/* The entry the process manager calls, and it takes NO arguments.
 *
 * A path-spawned entry is called with argc 0 (process_manager_spawn.c,
 * wasmos_app.c), and wasm3 refuses argc 0 against a function that declares
 * parameters -- so a four-parameter entry here made this driver fail to start
 * at all under the default runtime, before its first line of output. WARP does
 * not enforce entry arity, which is the only reason it ever ran. fs_fat and
 * fs_init declare it the same way for the same reason.
 *
 * Startup values do not arrive as arguments: they come from the spawn-info
 * buffer, read below. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    char mount_alias[32];
    char service_name[WASMOS_SVC_NAME_MAX];
    int32_t block_endpoint = -1;
    int32_t mount_len;
    int32_t name_len;
    int32_t status;
    static const char* const k_service_prefix = "fs.wfs";

    g_proc_endpoint = wasmos_startup_proc_endpoint();
    g_fs_endpoint = wasmos_ipc_create_endpoint();
    g_reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_fs_endpoint < 0 || g_reply_endpoint < 0) {
        wfs_log("[fs-wfs] endpoint create failed\n");
        wfs_stall();
    }

    g_requested_instance = wfs_parse_requested_instance();
    g_volume_instance = wfs_parse_volume_instance();
    if (g_requested_instance == 0u) {
        /* The id names the disk, and it is the only thing that does. A guessed
         * disk mounts the wrong volume, so nothing here is inferred. */
        wfs_log("[fs-wfs] startup args missing id=; cannot resolve a block device\n");
        wfs_stall();
    }
    for (int32_t attempt = 0;; ++attempt) {
        block_endpoint = wfs_lookup_block_server(g_requested_instance, 1 + attempt);
        if (block_endpoint > 0) {
            break;
        }
        (void)wasmos_sched_yield();
    }

    wasmos_wasm_runtime_init(&g_runtime);
    wasmos_sys_event_loop_init(&g_loop, g_reply_endpoint, 0x7000);
    if (wfs_block_configure(&g_blk,
                            &g_loop,
                            block_endpoint,
                            g_reply_endpoint,
                            wasmos_block_buffer_phys(),
                            g_requested_instance) != WASMOS_ERR_NONE ||
        g_blk.buf_id < 0) {
        wfs_log("[fs-wfs] block buffer missing\n");
        wfs_stall();
    }
    wfs_fd_table_init(&g_fds);
    wfs_ops_bind(&g_runtime, &g_blk);

    /* Mount before advertising anything, so the driver only ever offers a
     * validated, parsed volume. */
    g_mount_ctx.pc = WFS_MOUNT_PC_START;
    g_mount_ctx.vol = &g_vol;
    g_mount_ctx.err = WASMOS_ERR_NONE;
    g_mount_ctx.next_group = 0u;
    g_mount_ctx.group_started = 0u;
    status = wfs_run(wfs_mount_task, &g_mount_ctx);
    if (status != 0 || !g_vol.mounted) {
        wfs_log("[fs-wfs] mount failed\n");
        wfs_stall();
    }
    wfs_log("[fs-wfs] mounted\n");
    /* Claimed the moment the volume is mounted, not once the driver is ready:
     * between those two points the volume is already being written -- the mount
     * itself replays a journal -- and that is exactly the window in which a
     * check would report damage that is only a race. */
    wfs_volume_claim(1);
    /* Which of the three mount paths the volume took. The state byte never
     * leaves the driver, so this line is the only way to observe from outside
     * whether the previous boot's unmount actually reached the media -- which is
     * the whole of what an orderly shutdown buys, and is otherwise
     * indistinguishable from a replay that happened to find nothing. */
    if (g_mount_ctx.replayed != 0u) {
        wfs_log("[fs-wfs] mounted after replay\n");
    } else if (g_vol.super.state == (uint32_t)WFS_STATE_CLEAN) {
        wfs_log("[fs-wfs] mounted from a clean unmount\n");
    } else {
        wfs_log("[fs-wfs] mounted from a volume left dirty\n");
    }

    if (wfs_parse_requested_mount(mount_alias, sizeof(mount_alias)) != 0) {
        wfs_log("[fs-wfs] startup args missing mount=\n");
        wfs_stall();
    }
    mount_len = 0;
    while (mount_alias[mount_len] != '\0') {
        mount_len++;
    }
    if (mount_len <= 0 || mount_len >= (int32_t)sizeof(g_mount_name)) {
        wfs_log("[fs-wfs] mount alias size invalid\n");
        wfs_stall();
    }
    str_copy(g_mount_name, sizeof(g_mount_name), mount_alias);
    g_mount_len = mount_len;

    /* Named after the MOUNT, not the disk. Nothing looks a filesystem backend up
     * by name -- fs-manager finds them by CLASS -- but the kernel's panic dump
     * reads it, and it is the only copy of this mount's identity the kernel has;
     * see wasmos_svc_name_from_mount. */
    name_len = (int32_t)wasmos_svc_name_from_mount(
        service_name, sizeof(service_name), k_service_prefix, mount_alias);
    if (name_len == 0) {
        wfs_log("[fs-wfs] service name could not be built\n");
        wfs_stall();
    }
    /* The class INSTANCE is a fingerprint of the MOUNT PATH, not a packed
     * (kind, unit) pair. A path is unique by construction -- fs-manager refuses
     * a second mount at one -- while a unit is not: it is backend-local, and a
     * partition reports the unit of the disk it lives on, so ATA unit 2 and a
     * virtio-blk device at slot 0 function 2 derived ONE instance and the second
     * registration was refused with its mount never appearing. The same
     * derivation is used by fs_fat and fs_tmpfs, so one rule covers every
     * backend.
     *
     * WANTS_SHUTDOWN: this driver is the reason the sequence exists. Only a
     * clean unmount records WFS_STATE_CLEAN, and without it every volume ever
     * written stays DIRTY and replays an empty log on every later mount. */
    if (wasmos_svc_register_class_flags(g_proc_endpoint,
                                        g_fs_endpoint,
                                        service_name,
                                        FSMGR_BACKEND_CLASS,
                                        wasmos_class_instance_fingerprint(mount_alias),
                                        WASMOS_SVC_FLAG_WANTS_SHUTDOWN,
                                        1) != 0) {
        wfs_log("[fs-wfs] fs.backend register failed\n");
        wfs_stall();
    }
    wfs_log("[fs-wfs] fs.backend registered\n");

    /* Answer fs-manager's first info pull before signalling ready, so the mount
     * is routable the moment anything is told the driver exists. */
    for (;;) {
        if (wasmos_ipc_select_one(g_fs_endpoint) < 0) {
            continue;
        }
        if (wasmos_ipc_last_field(WASMOS_IPC_FIELD_TYPE) == FSMGR_IPC_BACKEND_INFO_REQ) {
            /* Read every field into a local before replying: the reply writes
             * into fs-manager's buffer, and a host call invalidates the
             * last-message fields. Evaluation order within one argument list is
             * unspecified, so the two must not be mixed there. */
            int32_t info_src = wasmos_ipc_last_field(WASMOS_IPC_FIELD_SOURCE);
            int32_t info_req = wasmos_ipc_last_field(WASMOS_IPC_FIELD_REQUEST_ID);
            int32_t info_bid = wasmos_ipc_last_field(WASMOS_IPC_FIELD_ARG0);
            wfs_report_backend_info(info_src, info_req, info_bid);
            break;
        }
    }
    /* Not waited for: fs-manager may already be calling into this backend
     * (mount points), with the PM waiting on fs-manager. See
     * wasmos_sys_notify_ready_nowait. */
    if (wasmos_sys_notify_ready_nowait(g_proc_endpoint) != 0) {
        wfs_log("[fs-wfs] ready notification failed\n");
    }
    wfs_log("[fs-wfs] ready\n");

    /* Follow the block server across a restart (wfs_block.h). Subscribed last:
     * every synchronous call above waits on g_reply_endpoint and discards what
     * is not its own reply, which would drop the subscription's answer and the
     * class events behind it. Events that arrive while the driver is idle wait
     * there until the next operation polls the loop.
     * TODO: a driver that dies and comes back between the lookup at the top of
     * initialize and this subscription is seen only through its hangup: the
     * new instance's ADD is never delivered, so every later transfer fails
     * with WASMOS_ERR_BLOCK_DEV_GONE. Subscribing before the lookup needs the
     * lookup to be a loop intent as well. */
    if (wfs_block_follow(&g_blk, g_proc_endpoint) != WASMOS_ERR_NONE) {
        wfs_log("[fs-wfs] cannot follow the block device; a driver restart fails I/O\n");
    }

    /* Serve. Blocks on the endpoint at idle rather than polling it. */
    for (;;) {
        if (wasmos_ipc_select_one(g_fs_endpoint) < 0) {
            continue;
        }
        wfs_dispatch(wasmos_ipc_last_field(WASMOS_IPC_FIELD_TYPE),
                     wasmos_ipc_last_field(WASMOS_IPC_FIELD_SOURCE),
                     wasmos_ipc_last_field(WASMOS_IPC_FIELD_REQUEST_ID),
                     wasmos_ipc_last_field(WASMOS_IPC_FIELD_ARG0),
                     wasmos_ipc_last_field(WASMOS_IPC_FIELD_ARG1),
                     wasmos_ipc_last_field(WASMOS_IPC_FIELD_ARG2),
                     wasmos_ipc_last_field(WASMOS_IPC_FIELD_ARG3));
        if (g_unmounted) {
            /* The mount this driver served is gone, so the driver is too:
             * returning ends the process, which is what releases its class
             * instance and service name for whatever mounts there next. Checked
             * here rather than inside the handler so the clean mark and the DONE
             * reply are both complete first. */
            break;
        }
    }
    return 0;
}

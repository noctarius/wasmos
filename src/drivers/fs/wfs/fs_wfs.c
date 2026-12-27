/* fs_wfs.c - the WFS filesystem driver.
 *
 * A `.wap` the device manager spawns for a block unit carrying a WFS volume.
 * Mounts it, registers under the fs-manager backend class, and serves the
 * backend protocol two ways: FS IPC on its service endpoint, and completion
 * channels offered to that endpoint (docs/architecture/33-completion-ports.md,
 * "The backend protocol", "How each backend serves"). Whom it believes is the
 * trust rule of fs_backend_trust.h: only the `fs.vfs` holder's context has
 * its channel requests served, owns the mount and may unmount it.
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
 * The loop keeps receiving while a request is in service (the block client's
 * polls of g_loop are the loop's): an offer or a hangup goes to the channel
 * service at once, and a request message -- FS IPC, a SHUTDOWN -- is held and
 * served from the serving loop, between polls, in arrival order. Channel
 * records are taken only there: freely while nothing is held, and otherwise
 * one per pass after the batch of messages held when the pass began, so a
 * client's SQ is its queue, neither kind starves the other, and a SHUTDOWN
 * received mid-request runs after at most one more record.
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
#include "fs_backend_trust.h"
#include "wasmos/api.h"
#include "wasmos/chan.h"
#include "wasmos/fs_listing.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_cast.h"
#include "wasmos_driver_abi.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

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
static int32_t g_reply_endpoint = -1;

/* The channel service on g_fs_endpoint and the trust rule over it. */
static wasmos_sys_chan_service_t g_svc;
static fs_backend_trust_t g_trust;
/* The service's doorbell rang, or a record was deferred behind held
 * messages: the serving loop polls the service on its next turn. */
static uint8_t g_scan_owed;
/* Set while the serving loop polls the service after serving a batch of held
 * messages: the first record found is served even if messages arrived since
 * (wfs_on_request), so a steady sender of request messages cannot keep every
 * channel waiting. Cleared by that record. */
static uint8_t g_record_turn;

/* A request message received on g_fs_endpoint, waiting in arrival order for
 * the serving loop (wfs_serve_owed). */
typedef struct wfs_held {
    struct wfs_held* next;
    wasmos_ipc_message_t msg;
} wfs_held_t;
static wfs_held_t* g_held_head;
static wfs_held_t* g_held_tail;
static wasmos_sys_hangup_hook_t g_hangup_hook;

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

/* The paths of the request in service, out of its buffer (IPC) or its record
 * (channel): the path, and RENAME's destination or SYMLINK's target. */
static char g_path_in[WFS_PATH_MAX];
/* The longest target SYMLINK stores (wfs_check_two). */
#define WFS_SYMLINK_TARGET_MAX 1024u
static char g_second_in[WFS_SYMLINK_TARGET_MAX + 1u];
/* An INLINE result: a channel READ's bytes or READDIR's lines, at most the
 * inline bytes the channel carries (FSBT_LIMIT_INLINE_BYTES). */
static uint8_t g_inline[FSBT_LIMIT_INLINE_BYTES];

/* One request in service, whichever way it came: a message (src and
 * request_id; path_buffer is the buffer its path came in, where a redirect's
 * target goes) or a channel record (ref, result_max). `context` owns the
 * files the request opens or names: the sending process (wfs_fd.h). */
typedef struct {
    uint8_t on_chan;
    int32_t src;
    int32_t request_id;
    int32_t path_buffer;
    wasmos_sys_chan_req_ref_t ref;
    uint32_t result_max;
    uint32_t context;
} wfs_req_t;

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
    wasmos_ipc_message_t ignored;

    for (;;) {
        if (ep < 0 || wasmos_ipc_recv_message(ep, &ignored) < 0) {
            (void)wasmos_sched_yield();
        }
    }
}

static int32_t wfs_reply(int32_t dest, int32_t type, int32_t request_id, int32_t a0, int32_t a1) {
    return wasmos_sys_ipc_send_retry(
        dest, g_fs_endpoint, type, request_id, a0, a1, 0, 0, WFS_SEND_RETRIES);
}

/* Answer `r`. A negative `status` is the failure: FS_IPC_ERROR with the code
 * in arg0 and `a1` in arg1, or the record's status. Otherwise FS_IPC_RESP with
 * `a0` and `a1`, or status 0. A channel record carries `a0` and `a1` as its
 * reply words either way (doc 33, "Reply words in every completion") and no
 * result. */
static void wfs_answer(const wfs_req_t* r, int32_t status, int32_t a0, int32_t a1) {
    if (r->on_chan) {
        const uint32_t reply[4] = {(uint32_t)a0, (uint32_t)a1, 0u, 0u};
        (void)wasmos_sys_chan_complete(&g_svc, r->ref, status < 0 ? status : 0, reply, 0, 0u);
        return;
    }
    if (status < 0) {
        (void)wfs_reply(r->src, FS_IPC_ERROR, r->request_id, status, a1);
        return;
    }
    (void)wfs_reply(r->src, FS_IPC_RESP, r->request_id, a0, a1);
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

/* Answer a request whose walk met the symbolic link `link_id` with its target.
 * `consumed` is the bytes of the path through the link's name and `which` the
 * request's path that was walked (1: RENAME's destination). This filesystem
 * never follows a link itself: a target may name another mount.
 *
 * On IPC: FS_IPC_SYMLINK_REDIRECT (abi/opcodes.yaml) with {consumed, length,
 * which}, the target at offset 0 of the request's path buffer, which
 * fs-manager owns and lends READ|WRITE at the transfer-buffer size. On a
 * channel: the record completes WASMOS_ERR_FS_SYMLINK_REDIRECT with the same
 * reply words and the target as its result (doc 33, "The backend protocol").
 * Either way fs-manager follows it. */
static void wfs_redirect(const wfs_req_t* r, uint32_t link_id, uint32_t consumed, uint32_t which) {
    wasmos_error_code_t rc = wfs_reload_object(link_id);
    uint64_t size;
    int32_t status;

    if (rc != WASMOS_ERR_NONE) {
        wfs_answer(r, rc, 0, 0);
        return;
    }
    size = g_path.object.out.size;
    if (g_path.object.out.type != WFS_TYPE_SYMLINK || size == 0u) {
        wfs_answer(r, WASMOS_ERR_FS_CORRUPT, 0, 0);
        return;
    }
    if (size > (uint64_t)wasmos_xfer_buffer_size() || (r->on_chan && size > r->result_max)) {
        wfs_answer(r, WASMOS_ERR_FS_PATH_TOO_LONG, 0, 0);
        return;
    }
    if (r->on_chan) {
        uint8_t* target = (uint8_t*)malloc((size_t)size);
        const uint32_t reply[4] = {consumed, (uint32_t)size, which, 0u};

        if (!target) {
            wfs_answer(r, WASMOS_NOMEM, 0, 0);
            return;
        }
        wfs_read_init(&g_read,
                      &g_vol,
                      &g_path.object.out,
                      g_path.object.inline_data,
                      0u,
                      target,
                      (uint32_t)size);
        status = wfs_run(wfs_read_task, &g_read);
        if (status == 0 && g_read.done != (uint32_t)size) {
            status = WASMOS_ERR_FS_CORRUPT;
        }
        if (status != 0) {
            wfs_answer(r, status, 0, 0);
        } else {
            (void)wasmos_sys_chan_complete(
                &g_svc, r->ref, WASMOS_ERR_FS_SYMLINK_REDIRECT, reply, target, (uint32_t)size);
        }
        free(target);
        return;
    }
    wfs_read_init_sink(&g_read,
                       &g_vol,
                       &g_path.object.out,
                       g_path.object.inline_data,
                       0u,
                       r->path_buffer,
                       0u,
                       (uint32_t)size);
    status = wfs_run(wfs_read_task, &g_read);
    if (status != 0) {
        wfs_answer(r, status, 0, 0);
        return;
    }
    if (g_read.done != (uint32_t)size) {
        wfs_answer(r, WASMOS_ERR_FS_CORRUPT, 0, 0);
        return;
    }
    (void)wasmos_sys_ipc_send_retry(r->src,
                                    g_fs_endpoint,
                                    FS_IPC_SYMLINK_REDIRECT,
                                    r->request_id,
                                    (int32_t)consumed,
                                    (int32_t)size,
                                    (int32_t)which,
                                    0,
                                    WFS_SEND_RETRIES);
}

/* A walk stopped at the link g_path describes: redirect through it. */
static void wfs_redirect_path(const wfs_req_t* r) {
    wfs_redirect(r, g_path.object_id, g_path.link_consumed, 0u);
}

/* A namespace operation stopped at the link wfs_ns_link() names. */
static void wfs_redirect_ns(const wfs_req_t* r) {
    const wfs_ns_link_t* l = wfs_ns_link();

    wfs_redirect(r, l->object_id, l->consumed, l->which);
}

/* ---- the operations ----------------------------------------------------- */

/* OPEN `path` (`path_len` bytes, NUL-terminated) with `flags`, the O_* flags
 * with FS_PATH_NOFOLLOW. Answers the fd.
 *
 * A final symbolic link is followed -- redirected -- unless the open says
 * O_NOFOLLOW, and then it is refused with FS_IS_SYMLINK: a link has no contents
 * to open. A missing file is created under O_CREAT only after the walk found no
 * link, so O_CREAT through a dangling link creates its target wherever
 * fs-manager resolves it. */
static void wfs_do_open(const wfs_req_t* r, const char* path, uint32_t path_len, uint32_t flags) {
    int follow = (flags & (uint32_t)FS_PATH_NOFOLLOW) == 0u;
    wasmos_error_code_t rc;
    int32_t fd;

    rc = wfs_resolve_path(path, path_len, follow);
    if (rc == WASMOS_ERR_FS_NOT_FOUND && (flags & (uint32_t)O_CREAT) != 0u) {
        rc = wfs_ns_create(
            &g_vol, WFS_OBJECT_ROOT, path, path_len, (uint16_t)WFS_TYPE_FILE, 0644u, 0u, 0);
        if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
            wfs_redirect_ns(r);
            return;
        }
        if (rc == WASMOS_ERR_NONE) {
            rc = wfs_resolve_path(path, path_len, follow);
        }
    }
    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_path(r);
        return;
    }
    if (rc != WASMOS_ERR_NONE) {
        wfs_answer(r, rc, 0, 0);
        return;
    }
    if (g_path.object.out.type == WFS_TYPE_SYMLINK) {
        wfs_answer(r, WASMOS_ERR_FS_IS_SYMLINK, 0, 0);
        return;
    }
    if (g_path.object.out.type == WFS_TYPE_DIR) {
        wfs_answer(r, WASMOS_ERR_FS_IS_DIR, 0, 0);
        return;
    }
    /* O_TRUNC applies BEFORE the fd is handed out, so the size the fd latches is
     * the truncated one; the other order would leave a client writing against a
     * size the file no longer has. */
    if ((flags & (uint32_t)O_TRUNC) != 0u && g_path.object.out.size != 0u) {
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
            wfs_answer(r, status, 0, 0);
            return;
        }
        /* Re-read: truncation rewrote the record, and the fd must latch what is
         * on disk rather than what was there before. */
        rc = wfs_reload_object(g_path.object_id);
        if (rc != WASMOS_ERR_NONE) {
            wfs_answer(r, rc, 0, 0);
            return;
        }
    }
    fd = wfs_fd_open(&g_fds,
                     (int32_t)r->context,
                     g_path.object_id,
                     g_path.object.out.size,
                     g_path.object.out.type,
                     g_path.object.out.flags,
                     (uint16_t)flags,
                     g_path.object.inline_data);
    if (fd < 0) {
        wfs_answer(r, fd, 0, 0);
        return;
    }
    /* O_APPEND starts the cursor at the end, which is the whole of what the flag
     * means here: every write then extends from wherever the file ends. */
    if ((flags & (uint32_t)O_APPEND) != 0u) {
        wfs_open_file_t* f = wfs_fd_get(&g_fds, (int32_t)r->context, fd);

        if (f) {
            f->offset = f->size;
        }
    }
    wfs_answer(r, 0, fd, 0);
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

/* STAT `path` with `flags`, FS_PATH_NOFOLLOW or 0. Answers the size and the
 * mode. A final link is redirected, or reported itself under FS_PATH_NOFOLLOW:
 * S_IFLNK | 0777, with the target's length as its size. */
static void wfs_do_stat(const wfs_req_t* r, const char* path, uint32_t path_len, uint32_t flags) {
    wasmos_error_code_t rc =
        wfs_resolve_path(path, path_len, (flags & (uint32_t)FS_PATH_NOFOLLOW) == 0u);
    uint64_t size;
    int32_t reported;

    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_path(r);
        return;
    }
    if (rc != WASMOS_ERR_NONE) {
        wfs_answer(r, rc, 0, 0);
        return;
    }
    /* The FS ABI carries size as int32 (#356), so a larger
     * object is reported at the ceiling rather than wrapped into a small
     * plausible size. */
    size = g_path.object.out.size;
    reported = size > 0x7FFFFFFFu ? 0x7FFFFFFF : (int32_t)size;
    wfs_answer(r, 0, reported, (int32_t)(wfs_stat_mode(&g_path.object.out)));
}

/* Where a READ's bytes go: memory of this driver's whose bytes the answer
 * carries (a channel's INLINE target), or transfer buffer `buffer_id` at
 * `offset`. `borrow` is this driver's borrow of that buffer, re-lent to the
 * block server for the length of the request (docs/architecture/12-dma-
 * transfers.md), or 0 for none. */
typedef struct {
    uint8_t* mem;
    int32_t buffer_id;
    uint32_t offset;
    int32_t borrow;
} wfs_dst_t;

/* READ at most `count` bytes of the file the fd names, from its position,
 * into `dst`, up to one buffer's worth. Answers the bytes read.
 *
 * With a borrow to re-lend -- fs-manager's reborrow of the client's buffer on
 * IPC, the channel target's on a channel -- runs of whole blocks land in the
 * client's buffer by the server's own transfer, one request per run; without
 * it every block is staged and copied. The block server's grant ends before
 * the answer: a client that releases its buffer on the answer finds no grant
 * of this backend's beneath it. */
static void wfs_do_read(const wfs_req_t* r, uint32_t fd, uint32_t count, const wfs_dst_t* dst) {
    wfs_open_file_t* f = wfs_fd_get(&g_fds, (int32_t)r->context, (int32_t)fd);
    wfs_block_t* b = wfs_ops_block();
    uint32_t want;
    int armed = 0;
    int32_t status;
    struct wfs_object obj;

    if (!f) {
        wfs_answer(r, WASMOS_ERR_FS_BAD_FD, 0, 0);
        return;
    }
    if (count > 0x7FFFFFFFu) {
        wfs_answer(r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
        return;
    }
    want = count;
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
            wfs_answer(r, status, 0, 0);
            return;
        }
        obj = g_path.object.out;
    }

    if (dst->mem) {
        wfs_read_init(&g_read, &g_vol, &obj, f->inline_data, f->offset, dst->mem, want);
    } else {
        armed = wfs_block_direct_arm(b, dst->borrow);
        wfs_read_init_sink(
            &g_read, &g_vol, &obj, f->inline_data, f->offset, dst->buffer_id, dst->offset, want);
    }
    status = wfs_run(wfs_read_task, &g_read);
    if (armed) {
        wfs_block_direct_disarm(b);
    }
    if (status != 0) {
        wfs_answer(r, status, 0, 0);
        return;
    }
    f->offset += g_read.done;
    if (r->on_chan) {
        const uint32_t reply[4] = {g_read.done, 0u, 0u, 0u};
        (void)wasmos_sys_chan_complete(&g_svc, r->ref, 0, reply, dst->mem, g_read.done);
        return;
    }
    wfs_answer(r, 0, (int32_t)g_read.done, 0);
}

/* Where a WRITE's bytes come from: memory (a channel record's inline bytes),
 * or transfer buffer `buffer_id` from `offset`, lent READ to this driver. */
typedef struct {
    const uint8_t* mem;
    int32_t buffer_id;
    uint32_t offset;
} wfs_src_t;

/* WRITE `count` bytes from `src` into the file the fd names. Answers the
 * bytes written; a failure part way carries the bytes that landed in arg1.
 *
 * Mirrors wfs_do_read, including its per-chunk re-fetch of the object record:
 * the fd does not carry the extent map, and the write UPDATES that map, so each
 * chunk must start from what is on disk rather than from a stale copy. Skipping
 * the re-fetch would let a second chunk allocate against the first chunk's
 * pre-write map and lose its extent. */
static void wfs_do_write(const wfs_req_t* r, uint32_t fd, uint32_t count, const wfs_src_t* src) {
    wfs_open_file_t* f = wfs_fd_get(&g_fds, (int32_t)r->context, (int32_t)fd);
    uint32_t want;
    uint32_t done = 0u;

    if (!f) {
        wfs_answer(r, WASMOS_ERR_FS_BAD_FD, 0, 0);
        return;
    }
    /* An fd-mode violation, distinct from a read-only VOLUME: this fd was opened
     * for reading, whatever the volume permits. */
    if (!wfs_fd_writable(f)) {
        wfs_answer(r, WASMOS_ERR_FS_ACCESS, 0, 0);
        return;
    }
    if (count > 0x7FFFFFFFu) {
        wfs_answer(r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
        return;
    }
    want = count;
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
        if (src->mem) {
            memcpy(g_stage, src->mem + done, chunk);
        } else if (wasmos_sys_buffer_read(
                       src->buffer_id, g_stage, (int32_t)chunk, (int32_t)(src->offset + done)) !=
                   0) {
            wfs_answer(r, WASMOS_ERR_FS_BUFFER, 0, 0);
            return;
        }
        rc = wfs_reload_object(f->object_id);
        if (rc != WASMOS_ERR_NONE) {
            wfs_answer(r, rc, 0, 0);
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
            wfs_answer(r, status, 0, (int32_t)done);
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
    wfs_answer(r, 0, (int32_t)done, 0);
}

/* MKDIR / UNLINK / RMDIR of `path`. The final component is never followed
 * (wfs_namespace.h); a link before it is redirected. */
static void wfs_do_namespace(const wfs_req_t* r, int32_t type, const char* path,
                             uint32_t path_len) {
    wasmos_error_code_t rc;
    uint32_t id = 0u;

    switch (type) {
    case FS_IPC_MKDIR_REQ:
        rc = wfs_ns_create(
            &g_vol, WFS_OBJECT_ROOT, path, path_len, (uint16_t)WFS_TYPE_DIR, 0755u, 0u, &id);
        break;
    case FS_IPC_UNLINK_REQ:
        rc = wfs_ns_unlink(&g_vol, WFS_OBJECT_ROOT, path, path_len, 0u);
        break;
    case FS_IPC_RMDIR_REQ:
        rc = wfs_ns_rmdir(&g_vol, WFS_OBJECT_ROOT, path, path_len, 0u);
        break;
    default:
        rc = WASMOS_ERR_FS_UNSUPPORTED;
        break;
    }
    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_ns(r);
        return;
    }
    wfs_answer(r, rc, 0, 0);
}

/* RENAME `from` to `to`, both NUL-terminated. */
static void wfs_do_rename(const wfs_req_t* r, const char* from, uint32_t from_len, const char* to,
                          uint32_t to_len) {
    wasmos_error_code_t rc = wfs_ns_rename(&g_vol, WFS_OBJECT_ROOT, from, from_len, to, to_len, 0u);

    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_ns(r);
        return;
    }
    wfs_answer(r, rc, 0, 0);
}

/* SYMLINK: a link at `path` whose target is `target`, stored verbatim; it need
 * not exist. An existing entry at the path, a link included, is EXISTS. */
static void wfs_do_symlink(const wfs_req_t* r, const char* path, uint32_t path_len,
                           const char* target, uint32_t target_len) {
    wasmos_error_code_t rc =
        wfs_ns_symlink(&g_vol, WFS_OBJECT_ROOT, path, path_len, target, target_len, 0u, 0);

    if (rc == WASMOS_ERR_FS_IS_SYMLINK) {
        wfs_redirect_ns(r);
        return;
    }
    wfs_answer(r, rc, 0, 0);
}

/* The checks a RENAME's or a SYMLINK's two lengths pass before either path is
 * read. RENAME: both 1 .. WFS_PATH_MAX - 1, else PATH_TOO_LONG. SYMLINK: both
 * at least 1 (else BAD_ARGS), the path below WFS_PATH_MAX and the target at
 * most WFS_SYMLINK_TARGET_MAX, fs-manager's path limit (FSMGR_PATH_MAX), so
 * any target fs-manager accepts and could follow fits (else PATH_TOO_LONG).
 * The format itself has no target limit (§20); a longer host link written by
 * mkfs_wfs still redirects. */
static wasmos_error_code_t wfs_check_two(int32_t type, uint32_t first, uint32_t second) {
    if (type == FS_IPC_RENAME_REQ) {
        if (first == 0u || second == 0u || first >= WFS_PATH_MAX || second >= WFS_PATH_MAX) {
            return WASMOS_ERR_FS_PATH_TOO_LONG;
        }
        return WASMOS_ERR_NONE;
    }
    if (first == 0u || second == 0u) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (first >= WFS_PATH_MAX || second > WFS_SYMLINK_TARGET_MAX) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    return WASMOS_ERR_NONE;
}

static void wfs_do_seek(const wfs_req_t* r, uint32_t fd, int32_t delta, int32_t whence) {
    wfs_open_file_t* f = wfs_fd_get(&g_fds, (int32_t)r->context, (int32_t)fd);
    int64_t result;

    if (!f) {
        wfs_answer(r, WASMOS_ERR_FS_BAD_FD, 0, 0);
        return;
    }
    result = wfs_fd_seek(f, (int64_t)delta, whence);
    if (result < 0) {
        wfs_answer(r, (int32_t)result, 0, 0);
        return;
    }
    if (result > 0x7FFFFFFF) {
        wfs_answer(r, WASMOS_ERR_FS_RANGE, 0, 0);
        return;
    }
    wfs_answer(r, 0, (int32_t)result, 0);
}

/* READDIR: list the directory `path` names into `listing`, set up for the
 * request's target from its cursor, as many whole lines as fit
 * (wasmos/fs_listing.h), and answer once with bytes, entries and the cursor to
 * continue from in reply words 1..3. `sink` is the listing's memory when the
 * lines travel in the answer (a channel's INLINE target), else NULL.
 *
 * Directories carry a trailing "/" and symbolic links a trailing "/@" (the
 * record's type byte; a link is not followed), which is what the CLI renders. "." and ".."
 * are NOT listed: `cd ..` resolves through the records whether or not they
 * appear here, and the cursor counts only the entries that are listed.
 *
 * The directory is the one the request NAMES. This driver holds no working
 * directory: fs-manager owns the cwd and resolves it to a mount-relative path
 * before forwarding, so a listing depends on the request rather than on what
 * the previous one left behind. */
static void wfs_do_readdir(const wfs_req_t* r, fs_listing_t* listing, const uint8_t* sink,
                           const char* path, uint32_t path_len) {
    int32_t status = WASMOS_ERR_NONE;
    uint32_t scanned = 0;

    if (path_len == 0u) {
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
        wfs_answer(r, status, 0, 0);
        return;
    }

    g_path.object.pc = WFS_OBJECT_PC_START;
    g_path.object.vol = &g_vol;
    g_path.object.object_id = g_path.object_id;
    g_path.object.err = WASMOS_ERR_NONE;
    status = wfs_run(wfs_object_task, &g_path.object);
    if (status != 0) {
        wfs_answer(r, status, 0, 0);
        return;
    }
    if (g_path.object.out.type != WFS_TYPE_DIR) {
        wfs_answer(r, WASMOS_ERR_FS_NOT_DIR, 0, 0);
        return;
    }

    wfs_dir_lookup_init(&g_dir, &g_vol, &g_path.object.out, 0, 0u);
    for (;;) {
        status = wfs_run(wfs_dir_task, &g_dir);
        if (status != 0) {
            wfs_answer(r, status, 0, 0);
            return;
        }
        if (!g_dir.found) {
            break;
        }
        /* Skip the two records every directory carries. */
        if (!(g_dir.name_length == 1u && g_dir.name[0] == '.') &&
            !(g_dir.name_length == 2u && g_dir.name[0] == '.' && g_dir.name[1] == '.') &&
            !fs_listing_add(listing,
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
            wfs_answer(r, WASMOS_ERR_FS_CORRUPT, 0, 0);
            return;
        }
    }
    status = fs_listing_status(listing);
    if (status != WASMOS_ERR_NONE) {
        wfs_answer(r, status, 0, 0);
        return;
    }
    int32_t bytes = 0;
    int32_t entries = 0;
    int32_t next = 0;
    fs_listing_reply(listing, &bytes, &entries, &next);
    if (r->on_chan) {
        const uint32_t reply[4] = {0u, (uint32_t)bytes, (uint32_t)entries, (uint32_t)next};
        (void)wasmos_sys_chan_complete(&g_svc, r->ref, 0, reply, sink, (uint32_t)bytes);
        return;
    }
    (void)wasmos_sys_ipc_send_retry(r->src,
                                    g_fs_endpoint,
                                    FS_IPC_RESP,
                                    r->request_id,
                                    0,
                                    bytes,
                                    entries,
                                    next,
                                    WFS_SEND_RETRIES);
}

static void wfs_do_close(const wfs_req_t* r, uint32_t fd) {
    wasmos_error_code_t rc = wfs_fd_close(&g_fds, (int32_t)r->context, (int32_t)fd);

    wfs_answer(r, rc, 0, 0);
}

/* ---- fs-manager identity ------------------------------------------------ */

/* Answer an IPC BACKEND_INFO: the mount name and the device id into the
 * buffer it names (arg0), and their lengths in the reply. Whether the asker
 * owns the mount is the trust rule's to record (fsbt_backend_info). */
static void wfs_report_backend_info(int32_t dst, int32_t request_id, int32_t buffer_id) {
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
 * advisory record able to stall a boot; the reply is handled in wfs_on_message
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
    /* Resolved once and kept, because the RELEASE runs inside the serving
     * loop: wasmos_svc_lookup_class blocks on g_reply_endpoint while DISCARDING
     * every message that is not its reply, and that endpoint is where this
     * driver's outstanding block replies and the `fs.vfs` watch's events land.
     * A lookup there would consume one and leave what it belonged to unable to
     * complete. The claim is taken at mount, where nothing is in flight; a
     * release that still has to look up runs only as this driver ends. */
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

/* WASMOS_IPC_SHUTDOWN_REQ: the clean unmount, as a message from the process
 * manager (halt, reboot) or fs-manager (UNMOUNT), or an UNMOUNT record on a
 * channel.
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
/* Set once an UNMOUNT quiesce has been answered, so the serving loop ends and
 * this process with it. Read by the loop in initialize, wfs_serve_owed and
 * wfs_on_request. */
static uint8_t g_unmounted = 0;

static void wfs_do_shutdown(const wfs_req_t* r, int32_t reason) {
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
        (reason != WASMOS_SHUTDOWN_REASON_UNMOUNT) || fsbt_may_unmount(&g_trust, r->context);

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
    if (r->on_chan) {
        (void)wasmos_sys_chan_complete(
            &g_svc, r->ref, ending ? 0 : WASMOS_ERR_FS_NOT_AUTHORIZED, 0, 0, 0u);
    } else {
        (void)wfs_reply(r->src, WASMOS_IPC_SHUTDOWN_DONE, r->request_id, 0, 0);
    }
    /* Recorded AFTER the clean mark and after DONE, never before either. An
     * UNMOUNT quiesce ends this process -- the machine keeps running and the path
     * may be mounted again, while this process still holds the `fs.backend` class
     * instance and service name derived from that mount, so a surviving backend
     * blocks its own replacement. A machine shutdown sets nothing: the sequence
     * is sequential and the PM decides when each participant goes.
     *
     * The serving loop checks this between turns rather than exiting here: the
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

/* ---- serving messages ---------------------------------------------------- */

/* Serve one request message received on g_fs_endpoint and answer it; a
 * request type this driver does not serve is answered WASMOS_ERR_FS_UNSUPPORTED.
 * Runs from the serving loop, while no other request is in service
 * (wfs_serve_owed). */
static void wfs_serve_message(const wasmos_ipc_message_t* m) {
    wfs_req_t r;
    wasmos_error_code_t rc;
    fs_listing_t listing;
    uint32_t len = 0u;

    memset(&r, 0, sizeof(r));
    r.src = m->source;
    r.request_id = m->request_id;
    r.path_buffer = m->arg2;
    r.context = (uint32_t)wasmos_ipc_endpoint_owner(m->source);
    switch (m->type) {
    case WASMOS_IPC_SHUTDOWN_REQ:
        wfs_do_shutdown(&r, m->arg0);
        return;
    case FSMGR_IPC_BACKEND_INFO_REQ: {
        fsbt_info_t info;

        memset(&info, 0, sizeof(info));
        info.kind = FSBT_INFO_IPC;
        info.context = r.context;
        info.msg = *m;
        (void)fsbt_backend_info(&g_trust, &info);
        return;
    }
    case FS_IPC_READY_REQ:
        wfs_answer(&r, g_vol.mounted ? 0 : WASMOS_ERR_FS_NOT_READY, 0, 0);
        return;
    case FS_IPC_OPEN_REQ:
    case FS_IPC_STAT_REQ:
    case FS_IPC_MKDIR_REQ:
    case FS_IPC_UNLINK_REQ:
    case FS_IPC_RMDIR_REQ:
        /* arg0 = the path's length, arg1 = flags, arg2 = its buffer. */
        rc = wfs_take_path(m->arg2, (uint32_t)m->arg0, g_path_in, sizeof(g_path_in));
        if (rc != WASMOS_ERR_NONE) {
            wfs_answer(&r, rc, 0, 0);
        } else if (m->type == FS_IPC_OPEN_REQ) {
            wfs_do_open(&r, g_path_in, (uint32_t)m->arg0, (uint32_t)m->arg1);
        } else if (m->type == FS_IPC_STAT_REQ) {
            wfs_do_stat(&r, g_path_in, (uint32_t)m->arg0, (uint32_t)m->arg1);
        } else {
            wfs_do_namespace(&r, m->type, g_path_in, (uint32_t)m->arg0);
        }
        return;
    case FS_IPC_READ_REQ: {
        /* arg0 = fd, arg1 = count, arg2 = the client's buffer, arg3 = this
         * driver's borrow of it (fs-manager's reborrow), 0 for none. */
        const wfs_dst_t dst = {0, m->arg2, 0u, m->arg3};

        if (m->arg1 < 0) {
            wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
            return;
        }
        wfs_do_read(&r, (uint32_t)m->arg0, (uint32_t)m->arg1, &dst);
        return;
    }
    case FS_IPC_WRITE_REQ: {
        /* arg0 = fd, arg1 = count, arg2 = the buffer the bytes start in. */
        const wfs_src_t src = {0, m->arg2, 0u};

        if (m->arg1 < 0) {
            wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
            return;
        }
        wfs_do_write(&r, (uint32_t)m->arg0, (uint32_t)m->arg1, &src);
        return;
    }
    case FS_IPC_SEEK_REQ:
        wfs_do_seek(&r, (uint32_t)m->arg0, m->arg1, m->arg2);
        return;
    case FS_IPC_CLOSE_REQ:
        wfs_do_close(&r, (uint32_t)m->arg0);
        return;
    case FS_IPC_READDIR_REQ:
        /* arg0 = the descriptor's size, arg2 = its buffer (wasmos/fs_listing.h). */
        rc = (wasmos_error_code_t)fs_listing_begin(&listing,
                                                   m->arg2,
                                                   m->arg0,
                                                   (int32_t)r.context,
                                                   g_path_in,
                                                   (uint32_t)sizeof(g_path_in),
                                                   &len);
        if (rc != WASMOS_ERR_NONE) {
            wfs_answer(&r, rc, 0, 0);
            return;
        }
        wfs_do_readdir(&r, &listing, 0, g_path_in, len);
        return;
    case FS_IPC_RENAME_REQ:
    case FS_IPC_SYMLINK_REQ:
        /* The first path at offset 0 (arg0 bytes) and the second at arg0 + 1
         * (arg1 bytes), as fs-manager writes them. A negative length is an
         * empty one. */
        rc = wfs_check_two(
            m->type, m->arg0 < 0 ? 0u : (uint32_t)m->arg0, m->arg1 < 0 ? 0u : (uint32_t)m->arg1);
        if (rc == WASMOS_ERR_NONE &&
            (wasmos_sys_buffer_read(m->arg2, g_path_in, m->arg0, 0) != 0 ||
             wasmos_sys_buffer_read(m->arg2, g_second_in, m->arg1, m->arg0 + 1) != 0)) {
            rc = WASMOS_ERR_FS_BUFFER;
        }
        if (rc != WASMOS_ERR_NONE) {
            wfs_answer(&r, rc, 0, 0);
            return;
        }
        g_path_in[m->arg0] = '\0';
        g_second_in[m->arg1] = '\0';
        if (m->type == FS_IPC_RENAME_REQ) {
            wfs_do_rename(&r, g_path_in, (uint32_t)m->arg0, g_second_in, (uint32_t)m->arg1);
        } else {
            wfs_do_symlink(&r, g_path_in, (uint32_t)m->arg0, g_second_in, (uint32_t)m->arg1);
        }
        return;
    default:
        /* WRITE-side opcodes this driver does not implement at all. */
        wfs_answer(&r, WASMOS_ERR_FS_UNSUPPORTED, 0, 0);
        return;
    }
}

/* Keep the request message `m` for the serving loop. One that cannot be kept is answered
 * WASMOS_NOMEM (a SHUTDOWN too: the process manager's sequence then times this driver out, as for
 * any participant that does not answer). */
static void wfs_hold(const wasmos_ipc_message_t* m) {
    wfs_held_t* h = (wfs_held_t*)malloc(sizeof(*h));

    if (!h) {
        (void)wfs_reply(m->source, FS_IPC_ERROR, m->request_id, WASMOS_NOMEM, 0);
        return;
    }
    h->next = 0;
    h->msg = *m;
    if (g_held_tail) {
        g_held_tail->next = h;
    } else {
        g_held_head = h;
    }
    g_held_tail = h;
}

/* The loop's default handler: what no intent or type handler took. On
 * g_fs_endpoint the volume manager's answers to the claim are handled at once
 * and every other message is a request, held for the serving loop
 * (wfs_serve_owed), which serves it when no request is in service: a poll may
 * be a nested one, inside a request. Anything else is not this driver's and
 * is dropped. */
static void wfs_on_message(void* user, const wasmos_ipc_message_t* m) {
    (void)user;
    if ((int32_t)m->destination != g_fs_endpoint || wasmos_opcode_kernel_only((uint32_t)m->type)) {
        return;
    }
    if (m->type == VOLUME_IPC_RESP) {
        /* The volume manager acknowledging a claim this driver sent
         * fire-and-forget. Nothing waits on it. */
        return;
    }
    if (m->type == VOLUME_IPC_ERROR) {
        /* A claim that did not take. The mount stands either way -- the record
         * is advisory -- but `fsck.wfs` will not know this volume is in use, so
         * the loss is worth a line rather than silence. */
        wfs_log("[fs-wfs] volume claim refused\n");
        return;
    }
    wfs_hold(m);
}

static void wfs_chan_message(const wasmos_ipc_message_t* m) {
    wasmos_sys_chan_msg_t cm;

    cm.type = (uint32_t)m->type;
    cm.source = (uint32_t)m->source;
    cm.arg0 = (uint32_t)m->arg0;
    cm.arg1 = (uint32_t)m->arg1;
    cm.arg2 = (uint32_t)m->arg2;
    cm.arg3 = (uint32_t)m->arg3;
    (void)wasmos_sys_chan_service_on_message(&g_svc, &cm);
}

/* WASMOS_IPC_BORROW_OFFER: a channel offered to g_fs_endpoint, taken by the
 * service at once, mid-request included (the service admits it in a nested
 * poll and its scan sees it). */
static void wfs_on_offer(void* user, const wasmos_ipc_message_t* m) {
    (void)user;
    wfs_chan_message(m);
}

/* Every WASMOS_IPC_HANGUP: a client context's end drops its channels, and the
 * `fs.vfs` holder's unbinds the trust rule. The block client's handler sees
 * the message after this. */
static void wfs_on_hangup(void* user, const wasmos_ipc_message_t* m) {
    (void)user;
    wfs_chan_message(m);
    fsbt_on_hangup(&g_trust, (uint32_t)m->arg0, (uint32_t)m->arg1);
}

/* The service's doorbell rang (the loop took it): a scan is owed. The scan
 * itself runs from the serving loop, never from inside a poll. */
static void wfs_on_ring(void* user) {
    (void)user;
    g_scan_owed = 1;
}

/* ---- serving channels ------------------------------------------------------ */

/* Copy a path request's path (and RENAME's or SYMLINK's second path) out of
 * the record into g_path_in (and g_second_in), NUL-terminated. Returns
 * WASMOS_ERR_NONE; FS_BAD_ARGS for a record the lengths do not fit or an empty
 * path; FS_PATH_TOO_LONG; or wfs_check_two's code. */
static wasmos_error_code_t wfs_chan_paths(const wasmos_sys_chan_req_t* req,
                                          wasmos_fs_path_req_t* h) {
    const int two = req->opcode == FS_IPC_RENAME_REQ || req->opcode == FS_IPC_SYMLINK_REQ;
    uint64_t need;
    wasmos_error_code_t rc;

    if (req->length < (uint32_t)sizeof(*h)) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    memcpy(h, req->payload, sizeof(*h));
    need = (uint64_t)sizeof(*h) + h->path_len + (two ? 1u + (uint64_t)h->second_len : 0u);
    if (need > req->length) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (two) {
        rc = wfs_check_two((int32_t)req->opcode, h->path_len, h->second_len);
        if (rc != WASMOS_ERR_NONE) {
            return rc;
        }
        memcpy(g_second_in, req->payload + sizeof(*h) + h->path_len + 1u, h->second_len);
        g_second_in[h->second_len] = '\0';
    } else if (h->path_len == 0u) {
        return WASMOS_ERR_FS_BAD_ARGS;
    } else if (h->path_len >= sizeof(g_path_in)) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    memcpy(g_path_in, req->payload + sizeof(*h), h->path_len);
    g_path_in[h->path_len] = '\0';
    return WASMOS_ERR_NONE;
}

/* Serve one channel record from the `fs.vfs` holder (doc 33, "Request
 * payloads") to its end and complete it. */
static void wfs_chan_serve(const wasmos_sys_chan_req_t* req) {
    wfs_req_t r;
    wasmos_sys_chan_result_target_t target;
    wasmos_fs_path_req_t h;
    wasmos_fs_fd_req_t fd;
    wasmos_error_code_t rc;

    memset(&r, 0, sizeof(r));
    memset(&fd, 0, sizeof(fd));
    r.on_chan = 1u;
    r.ref = req->ref;
    r.result_max = req->result_max;
    r.context = req->client_context;
    switch (req->opcode) {
    case WASMOS_IPC_SHUTDOWN_REQ: {
        /* {uint32_t reason}: only the UNMOUNT travels on a channel. */
        uint32_t reason = 0u;

        if (req->length >= (uint32_t)sizeof(reason)) {
            memcpy(&reason, req->payload, sizeof(reason));
        }
        if (reason != (uint32_t)WASMOS_SHUTDOWN_REASON_UNMOUNT) {
            wfs_answer(&r, WASMOS_ERR_CHAN_BAD_REQUEST, 0, 0);
            return;
        }
        wfs_do_shutdown(&r, (int32_t)reason);
        return;
    }
    case FS_IPC_READY_REQ:
        wfs_answer(&r, g_vol.mounted ? 0 : WASMOS_ERR_FS_NOT_READY, 0, 0);
        return;
    case FS_IPC_OPEN_REQ:
    case FS_IPC_STAT_REQ:
    case FS_IPC_MKDIR_REQ:
    case FS_IPC_UNLINK_REQ:
    case FS_IPC_RMDIR_REQ:
    case FS_IPC_RENAME_REQ:
    case FS_IPC_SYMLINK_REQ:
        rc = wfs_chan_paths(req, &h);
        if (rc != WASMOS_ERR_NONE) {
            wfs_answer(&r, rc, 0, 0);
        } else if (req->opcode == FS_IPC_OPEN_REQ) {
            wfs_do_open(&r, g_path_in, h.path_len, h.flags);
        } else if (req->opcode == FS_IPC_STAT_REQ) {
            wfs_do_stat(&r, g_path_in, h.path_len, h.flags);
        } else if (req->opcode == FS_IPC_RENAME_REQ) {
            wfs_do_rename(&r, g_path_in, h.path_len, g_second_in, h.second_len);
        } else if (req->opcode == FS_IPC_SYMLINK_REQ) {
            wfs_do_symlink(&r, g_path_in, h.path_len, g_second_in, h.second_len);
        } else {
            wfs_do_namespace(&r, (int32_t)req->opcode, g_path_in, h.path_len);
        }
        return;
    case FS_IPC_READ_REQ:
    case FS_IPC_SEEK_REQ:
    case FS_IPC_CLOSE_REQ:
        if (req->length < (uint32_t)sizeof(fd)) {
            wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
            return;
        }
        memcpy(&fd, req->payload, sizeof(fd));
        if (req->opcode == FS_IPC_SEEK_REQ) {
            wfs_do_seek(&r, fd.fd, (int32_t)fd.arg1, (int32_t)fd.arg2);
        } else if (req->opcode == FS_IPC_CLOSE_REQ) {
            wfs_do_close(&r, fd.fd);
        } else if (wasmos_sys_chan_result_target(&g_svc, req->ref, &target) != 0) {
            wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
        } else if (target.kind == WASMOS_CHAN_RESULT_INLINE) {
            /* A READ's count is its target's capacity; an INLINE one is at
             * most the channel's inline bytes. */
            const wfs_dst_t dst = {g_inline, -1, 0u, 0};
            uint32_t count = target.capacity;

            if (count > (uint32_t)sizeof(g_inline)) {
                count = (uint32_t)sizeof(g_inline);
            }
            wfs_do_read(&r, fd.fd, count, &dst);
        } else {
            const wfs_dst_t dst = {
                0, (int32_t)target.buffer_id, target.offset, (int32_t)target.borrow_id};

            wfs_do_read(&r, fd.fd, target.capacity, &dst);
        }
        return;
    case FS_IPC_WRITE_REQ: {
        /* The bytes follow the record, or are in a buffer the record names,
         * lent READ to this driver by the requester (fs-manager's reborrow). */
        wasmos_fs_write_req_t w;
        wfs_src_t src = {0, -1, 0u};

        if (req->length < (uint32_t)sizeof(w)) {
            wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
            return;
        }
        memcpy(&w, req->payload, sizeof(w));
        if (w.data_buffer_id == 0u) {
            if ((uint64_t)sizeof(w) + w.length > req->length) {
                wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
                return;
            }
            src.mem = req->payload + sizeof(w);
        } else if (wasmos_xfer_buffer_lent_by((int32_t)w.data_buffer_id,
                                              (int32_t)req->client_context,
                                              WASMOS_BUFFER_GRANT_READ) != 0) {
            wfs_answer(&r, WASMOS_ERR_FS_NOT_LENT, 0, 0);
            return;
        } else {
            src.buffer_id = (int32_t)w.data_buffer_id;
            src.offset = w.data_offset;
        }
        wfs_do_write(&r, w.fd, w.length, &src);
        return;
    }
    case FS_IPC_READDIR_REQ: {
        /* {cursor, path_len} and the mount-relative path; the lines go into
         * the request's target. */
        wasmos_fs_readdir_req_t d;
        fs_listing_t listing;
        const uint8_t* sink = 0;

        if (req->length < (uint32_t)sizeof(d)) {
            wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
            return;
        }
        memcpy(&d, req->payload, sizeof(d));
        if ((uint64_t)sizeof(d) + d.path_len > req->length || d.path_len == 0u) {
            wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
            return;
        }
        if (d.path_len >= sizeof(g_path_in)) {
            wfs_answer(&r, WASMOS_ERR_FS_PATH_TOO_LONG, 0, 0);
            return;
        }
        if (wasmos_sys_chan_result_target(&g_svc, req->ref, &target) != 0) {
            wfs_answer(&r, WASMOS_ERR_FS_BAD_ARGS, 0, 0);
            return;
        }
        memcpy(g_path_in, req->payload + sizeof(d), d.path_len);
        g_path_in[d.path_len] = '\0';
        if (target.kind == WASMOS_CHAN_RESULT_INLINE) {
            uint32_t cap = target.capacity;

            if (cap > (uint32_t)sizeof(g_inline)) {
                cap = (uint32_t)sizeof(g_inline);
            }
            fs_listing_init_inline(&listing, g_inline, cap, d.cursor);
            sink = g_inline;
        } else {
            fs_listing_init_buffer(
                &listing, (int32_t)target.buffer_id, target.offset, target.capacity, d.cursor);
        }
        wfs_do_readdir(&r, &listing, sink, g_path_in, d.path_len);
        return;
    }
    default:
        wfs_answer(&r, WASMOS_ERR_FS_UNSUPPORTED, 0, 0);
        return;
    }
}

/* The service's on_request. BACKEND_INFO goes to the trust rule. An opcode
 * outside the backend protocol completes CHAN_BAD_REQUEST, from anyone. Every
 * other request is served only from the `fs.vfs` holder's context
 * (fsbt_may_serve): it waits in its SQ while the name is unbound and completes
 * FS_NOT_AUTHORIZED from any other context. A record found after the mount
 * ended waits in its SQ, and so does one found while messages are held,
 * except the first of a record turn (g_record_turn): held messages and
 * records alternate, a batch of the one, then at least one of the other.
 * Otherwise it is served to its end here, one at a time. */
static int32_t wfs_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                              void* user) {
    int32_t serve;
    (void)user;
    if (req->opcode == (uint32_t)FSMGR_IPC_BACKEND_INFO_REQ) {
        fsbt_info_t info;

        memset(&info, 0, sizeof(info));
        info.kind = FSBT_INFO_CHAN;
        info.context = req->client_context;
        info.ref = req->ref;
        (void)fsbt_backend_info(&g_trust, &info);
        return 0;
    }
    if (req->opcode != (uint32_t)WASMOS_IPC_SHUTDOWN_REQ &&
        (req->opcode < (uint32_t)FS_IPC_OPEN_REQ ||
         req->opcode >= (uint32_t)FSMGR_IPC_BACKEND_INFO_REQ)) {
        (void)wasmos_sys_chan_complete(svc, req->ref, WASMOS_ERR_CHAN_BAD_REQUEST, 0, 0, 0);
        return 0;
    }
    serve = fsbt_may_serve(&g_trust, req->client_context);
    if (serve == WASMOS_SYS_CHAN_DEFER) {
        return serve;
    }
    if (serve != 0) {
        (void)wasmos_sys_chan_complete(svc, req->ref, serve, 0, 0, 0);
        return 0;
    }
    if (g_unmounted || (g_held_head && !g_record_turn)) {
        g_scan_owed = 1;
        return WASMOS_SYS_CHAN_DEFER;
    }
    g_record_turn = 0;
    wfs_chan_serve(req);
    return 0;
}

static int32_t wfs_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                           uint32_t context, void* user) {
    (void)svc;
    (void)user;
    return fsbt_on_open(&g_trust, chan, context);
}

static void wfs_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                        uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    fsbt_on_drop(&g_trust, chan);
}

static const wasmos_sys_chan_service_ops_t k_chan_ops = {wfs_on_open, wfs_on_request, wfs_on_drop};

/* The trust rule's answer to a BACKEND_INFO: on IPC as wfs_report_backend_info
 * does; on a channel the mount name then the device id as the result, with
 * the same reply words. The answer is the same from the holder or not; the
 * rule records the mount owner. */
static void wfs_trust_answer(void* user, const fsbt_info_t* info, int from_holder) {
    uint8_t out[sizeof(g_mount_name) + BLOCK_DESCRIPTOR_ID_MAX];
    uint32_t source_len;
    uint32_t reply[4];
    (void)user;
    (void)from_holder;
    if (info->kind == FSBT_INFO_IPC) {
        wfs_report_backend_info(info->msg.source, info->msg.request_id, info->msg.arg0);
        return;
    }
    source_len = (uint32_t)strlen(g_source_id);
    memcpy(out, g_mount_name, (uint32_t)g_mount_len);
    memcpy(out + g_mount_len, g_source_id, source_len);
    reply[0] = FSMGR_BACKEND_BLOCK;
    reply[1] = FS_TYPE_WFS;
    reply[2] = (uint32_t)g_mount_len;
    reply[3] = source_len;
    (void)wasmos_sys_chan_complete(
        &g_svc, info->ref, 0, reply, out, (uint32_t)g_mount_len + source_len);
}

/* The holder's first BACKEND_INFO was answered: the mount is routable, so the
 * process manager may be told this driver is ready. Not waited for:
 * fs-manager may already be calling into this backend (mount points), with
 * the PM waiting on fs-manager. See wasmos_sys_notify_ready_nowait. */
static void wfs_trust_ready(void* user) {
    (void)user;
    if (wasmos_sys_notify_ready_nowait(g_proc_endpoint) != 0) {
        wfs_log("[fs-wfs] ready notification failed\n");
    }
    wfs_log("[fs-wfs] ready\n");
}

static const fsbt_ops_t k_trust_ops = {wfs_trust_answer, wfs_trust_ready};

/* Serve what is owed, one request at a time, until neither is owed or the
 * mount has ended: the messages held when a pass starts, in arrival order (one
 * held meanwhile -- a nested poll inside a request -- waits for the next pass),
 * then the service's records (a poll: deferred offers re-run, then a scan)
 * with a record turn, so each pass serves at least one record when one waits;
 * then publish completions made outside a scan (a BACKEND_INFO answered at
 * the bind).
 *
 * Runs from the serving loop between its polls rather than from a pre-park
 * hook: every nested poll is inside a request (the block client's), and the
 * doorbell bit and queued messages stay raised until taken, so the loop's next
 * park returns at once for anything that arrived after this returned. It also
 * lets an UNMOUNT end the loop without a timer to wake the park. */
static void wfs_serve_owed(void) {
    while (!g_unmounted && (g_held_head || g_scan_owed)) {
        wfs_held_t* batch = g_held_head;

        g_held_head = 0;
        g_held_tail = 0;
        while (batch && !g_unmounted) {
            wfs_held_t* h = batch;

            batch = h->next;
            wfs_serve_message(&h->msg);
            free(h);
        }
        if (batch) {
            /* The mount ended mid-batch: the rest stay held, ahead of any
             * message held meanwhile, as before the pass. */
            wfs_held_t* last = batch;

            while (last->next) {
                last = last->next;
            }
            last->next = g_held_head;
            if (!g_held_head) {
                g_held_tail = last;
            }
            g_held_head = batch;
        }
        if (g_scan_owed && !g_unmounted) {
            g_scan_owed = 0;
            g_record_turn = 1;
            wasmos_sys_chan_service_poll(&g_svc);
            g_record_turn = 0;
        }
    }
    wasmos_sys_chan_service_flush(&g_svc);
}

/* The entry the process manager calls, and it takes NO arguments.
 *
 * A path-spawned entry is called with argc 0 (process_manager_spawn.c,
 * wasmos_app.c), so the entry declares no parameters, as fs_fat and fs_init
 * do.
 *
 * Startup values do not arrive as arguments: they come from the spawn-info
 * buffer, read below. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    char mount_alias[32];
    char service_name[WASMOS_SVC_NAME_MAX];
    wasmos_sys_chan_limits_t limits;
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
    if (wfs_block_configure(
            &g_blk, &g_loop, block_endpoint, g_reply_endpoint, g_requested_instance) !=
        WASMOS_ERR_NONE) {
        wfs_log("[fs-wfs] block client buffers unavailable\n");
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
    /* The channel service on g_fs_endpoint and the trust rule over it, set up
     * before the endpoint is advertised: g_fs_endpoint joins g_loop, offers
     * reach the service from a type handler and hangups from a hook, and its
     * doorbell takes a doorbell slot that only records a scan as owed
     * (doc 33, "How each backend serves"). */
    fsbt_limits(&limits, FSBT_RESERVE_DEFAULT);
    if (wasmos_sys_chan_service_init(&g_svc, &limits, &k_chan_ops, 0) != 0) {
        wfs_log("[fs-wfs] channel service init failed\n");
        wfs_stall();
    }
    fsbt_init(&g_trust, &k_trust_ops, 0, &g_svc, FSBT_RESERVE_DEFAULT);
    g_hangup_hook.on_hangup = wfs_on_hangup;
    g_hangup_hook.user = 0;
    if (wasmos_sys_event_set_default(&g_loop, wfs_on_message, 0) != 0 ||
        wasmos_sys_event_loop_add_endpoint(&g_loop, g_fs_endpoint) != WASMOS_ERR_NONE ||
        wasmos_sys_event_loop_add_doorbell(&g_loop, (int32_t)g_svc.doorbell, wfs_on_ring, 0) !=
            WASMOS_ERR_NONE ||
        wasmos_sys_event_register(&g_loop, WASMOS_IPC_BORROW_OFFER, wfs_on_offer, 0) != 0 ||
        wasmos_sys_event_loop_add_hangup_hook(&g_loop, &g_hangup_hook) != WASMOS_ERR_NONE) {
        wfs_log("[fs-wfs] serving loop setup failed\n");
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
     * written stays DIRTY and replays an empty log on every later mount.
     * TODO(#139): a synchronous registration (it waits on a private reply
     * endpoint, discarding nothing on g_reply_endpoint); no asynchronous form
     * exists, and the process manager waits on nothing of this driver's. */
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

    /* Follow the block server across a restart (wfs_block.h). Subscribed after
     * every synchronous call that waits on g_reply_endpoint and discards what
     * is not its own reply, which would drop the subscription's answer and the
     * class events behind it.
     * TODO: a driver that dies and comes back between the lookup at the top of
     * initialize and this subscription is seen only through its hangup: the
     * new instance's ADD is never delivered, so every later transfer fails
     * with WASMOS_ERR_BLOCK_DEV_GONE. Subscribing before the lookup needs the
     * lookup to be a loop intent as well. */
    if (wfs_block_follow(&g_blk, g_proc_endpoint) != WASMOS_ERR_NONE) {
        wfs_log("[fs-wfs] cannot follow the block device; a driver restart fails I/O\n");
    }

    /* Resolve `fs.vfs` through the service watch on g_loop, started after the
     * last synchronous call on g_reply_endpoint and right before the serving
     * loop (doc 33, "What a backend believes, and from whom"). fs-manager's
     * first BACKEND_INFO is usually queued already; it is held until the name
     * binds, answered then, and its answer makes this driver ready
     * (wfs_trust_ready). */
    if (fsbt_watch_start_loop(&g_trust, &g_loop, g_proc_endpoint) != 0) {
        wfs_log("[fs-wfs] fs.vfs watch failed\n");
        wfs_stall();
    }

    /* Serve. A poll parks until a message or the doorbell arrives; whatever it
     * left owed -- held requests, a scan -- is served before the next park. */
    for (;;) {
        wfs_serve_owed();
        if (g_unmounted) {
            /* The mount this driver served is gone, so the driver is too:
             * returning ends the process, which is what releases its class
             * instance and service name for whatever mounts there next. Checked
             * here rather than inside the handler so the clean mark and the DONE
             * reply are both complete first. */
            break;
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
    return 0;
}

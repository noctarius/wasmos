/* fs_fat.c - FAT backend service: the event reactor.
 *
 * Owns the driver's singleton state (block layer, mount geometry, open-file
 * pool) and a fixed pool + FIFO of in-flight operation contexts.  Accepts many
 * client requests but drives ONE active op at a time to completion (the single
 * block buffer serializes physical I/O); each op is a resumable coroutine
 * advanced across block-I/O completions.
 *
 * The driver waits in exactly one place, the reactor's select_wait, and for no
 * answer anywhere else: bring-up is the first op the reactor drives (IDENTIFY,
 * then the mount), and every request it makes of the process manager is sent
 * and its answer taken in that loop -- the `block` class subscription and
 * enumeration on the block layer's follow endpoint (fat_block_follow), the
 * `volume` class enumeration, the registration and the `fs.vfs` resolution on
 * the control endpoint (docs/architecture/09-process-and-ipc.md, "Synchronous
 * request/response IPC").
 *
 * Two transports reach the same ops: plain IPC on the service endpoint and
 * completion channels (docs/architecture/33-completion-ports.md, "How each
 * backend serves"). The channel service's doorbell is in the select set and
 * every turn polls it; a channel record that finds the op pool full is
 * deferred, left in its submission queue, and taken again once an op frees, so
 * a channel client is never answered a capacity FS_BUSY. Which context is
 * fs-manager -- whose BACKEND_INFO names the mount owner, who alone may
 * unmount, and who has channels reserved -- is the trust rule's
 * (fs_backend_trust.h): the holder of the service name `fs.vfs`.
 *
 * The intricate FAT logic lives in fat_geom/fat_name/fat_alloc/fat_dir/fat_file;
 * this file is only the transport + scheduling glue. */
#include <stdint.h>
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#include "fat_block.h"
#include "fat_co.h"
#include "fat_dir.h"
#include "fat_file.h"
#include "fat_geom.h"
#include "fat_types.h"
#include "fat_util.h"
#include "fs_backend_trust.h"

/* --- Driver singleton state (owned here; passed by pointer to the modules). --- */
static int32_t g_proc_endpoint = -1;
static int32_t g_fs_endpoint = -1; /* the fs.backend service endpoint (clients) */

/* The channel service on the service endpoint, and the trust rule that admits
 * its channels and names the mount owner (fs_backend_trust.h). */
static wasmos_sys_chan_service_t g_svc;
static fs_backend_trust_t g_trust;
/* A channel record was deferred for want of an op context: the service is
 * resumed when one frees (fat_op_free). */
static uint8_t g_chan_deferred = 0;

static fat_block_t g_blk;
static fat_mount_t g_mnt;
static fat_open_pool_t g_pool;

/* Mount identity reported to fs-manager on each backend-info pull. */
/* This driver's mount name, reported on an fs-manager pull. Held as plain bytes:
 * fs-manager is the CLIENT of that pull and supplies the buffer, so this driver
 * owns no transfer buffer for it. */
static char g_mount_name[32];
static int32_t g_mount_len = 0;
/* The disk's backend-local device number, read off the descriptor this driver
 * IDENTIFYs -- not off a startup argument. Reported to fs-manager as diagnostic
 * identity only; nothing routes on it. */
static uint8_t g_mount_unit = 0;
/* The canonical id of this driver's disk, exactly as it was spawned with.
 *
 * Kept as the STRING as well as the fingerprint because fs-manager reports it in
 * the mount table: a mount names the device it sits on with the same id blkinfo
 * prints and `mount -t`/`fsck.wfs` take, so a reader can carry it between them.
 * Empty until the arguments are parsed. */
static char g_source_id[BLOCK_DESCRIPTOR_ID_MAX];

/* The `block` class instance of this driver's disk: the fingerprint of the
 * canonical id the device manager passed in `id=`. It is both how the provider
 * is found in the class registry and how the provider is told which of its disks
 * is meant, since several instances may share one endpoint. */
static uint32_t g_requested_instance = 0u;

/* The `volume` class instance of the volume this driver mounted: the
 * fingerprint of `volume:` prefixed to the device's canonical id
 * (architecture/37-volume-manager.md §3). Zero until the id is known good. */
static uint32_t g_volume_instance = 0u;

/* The control endpoint: where the answers to this driver's own requests of the
 * process manager arrive (the `volume` class enumeration, the registration),
 * matched by the FAT_CTL_* request id, and where the volume manager's answer to
 * a claim lands and is dropped. Apart from g_fs_endpoint, where the driver
 * receives what it serves, and from the block layer's two endpoints, whose
 * messages that layer matches itself. */
static int32_t g_ctl_endpoint = -1;
#define FAT_CTL_VOLUME_ENUMERATE 1
#define FAT_CTL_REGISTER 2
#define FAT_CTL_CLAIM 3

/* The endpoint of the volume manager instance that published this driver's
 * volume, found when the volume is advertised and kept for the release; -1
 * when nothing published it. */
static int32_t g_volmgr_endpoint = -1;

/* Bring-up (fat_op_bringup): the descriptor its IDENTIFY reads, and whether it
 * got that far. */
static wasmos_block_descriptor_t g_desc;
static uint8_t g_identified = 0;

/* The name this backend registers under, built from the mount path. */
static char g_service_name[WASMOS_SVC_NAME_MAX];

/* What stands between a mounted volume and the ready notification. The buffers
 * hold a request's payload until its answer arrives; -1 when none is out. */
static int32_t g_volume_enum_bid = -1;
static int32_t g_register_bid = -1;
static uint8_t g_advertised = 0;    /* the registration has been sent */
static uint8_t g_claim_settled = 0; /* the volume is claimed, or has no publisher */
static uint8_t g_registered = 0;    /* the process manager accepted the registration */
static uint8_t g_pulled = 0;        /* the `fs.vfs` holder has pulled this backend's identity */
static uint8_t g_ready_sent = 0;

/* The quiesce ops, one per kind of WASMOS_IPC_SHUTDOWN_REQ that ends in work:
 * [FAT_QUIESCE_MACHINE] a halt or reboot from the process manager's sequence,
 * [FAT_QUIESCE_UNMOUNT] an unmount from the mount's owner. Held outside the
 * client pool so a pool full of client requests can never refuse one: the
 * sequence has no failure reply, and an unanswered request costs the halt this
 * participant's whole deadline. Each kind arrives once per mount, so a slot
 * per kind is what the protocol can deliver, not a capacity. `in_use` marks a
 * slot queued or active. */
#define FAT_QUIESCE_MACHINE 0u
#define FAT_QUIESCE_UNMOUNT 1u
#define FAT_QUIESCE_KINDS 2u
static fat_op_ctx_t g_quiesce[FAT_QUIESCE_KINDS];

/* Set once an unmount quiesce has been answered, so the reactor leaves its loop
 * and this process ends. Read only by the reactor loop in initialize. */
static uint8_t g_unmounted = 0;

/* In-flight op pool + FIFO of queued (not-yet-active) ops. The FIFO holds
 * client ops and quiesce ops alike, which is what drains a quiesce: it runs
 * after every request that arrived before it. The bring-up op is the first
 * thing through it. */
#define FAT_FIFO_CAP (FAT_MAX_INFLIGHT + FAT_QUIESCE_KINDS)
static fat_op_ctx_t g_ops[FAT_MAX_INFLIGHT];
static fat_op_ctx_t* g_fifo[FAT_FIFO_CAP];
static uint32_t g_fifo_head = 0;
static uint32_t g_fifo_tail = 0;
static uint32_t g_fifo_len = 0;
static fat_op_ctx_t* g_active = 0;

/* Park the driver permanently after a fatal bring-up failure.  Never returns: it
 * waits on a private endpoint nobody sends to, keeping the process alive instead
 * of exiting.  Only when the endpoint itself cannot be created does the loop
 * degenerate into a spin. */
static _Noreturn void fat_stall(void) {
    int32_t ep = wasmos_ipc_create_endpoint();
    wasmos_ipc_message_t ignored;
    for (;;) {
        if (ep >= 0) {
            (void)wasmos_ipc_recv_message(ep, &ignored);
        }
    }
}

/* --- startup arguments --- */

/* Startup-argument blob this driver reads. Large enough for
 * `driver=<name> unit=<n> id=<canonical id> mount=<path>`, whose id alone may be
 * BLOCK_DESCRIPTOR_ID_MAX bytes; the process manager truncates at
 * WASMOS_STARTUP_ARGS_MAX, so nothing longer can arrive anyway. */
#define FAT_STARTUP_ARGS_MAX 192

/* The VFS path this volume mounts at, from `mount=`.
 *
 * The rule that spawned this driver chose it, and the device manager delivers it
 * at spawn. Nothing is asked back afterwards: the retired
 * DEVMGR_QUERY_BLOCK_MOUNT_REQ answered a query keyed on the disk unit, which
 * two volumes on one disk share, so it could not name which of them was being
 * asked about.
 *
 * Copied out because the token is not NUL-terminated in the blob -- tokens are
 * space-separated. Returns 0 on success; a value that does not fit is refused
 * rather than truncated, since a truncated path is a different, valid-looking
 * path. */
static int fat_parse_requested_mount(char* out, uint32_t out_cap) {
    char args[FAT_STARTUP_ARGS_MAX];
    const char* token = 0;
    uint32_t n = 0;
    if (!out || out_cap == 0u) {
        return -1;
    }
    out[0] = '\0';
    if (wasmos_startup_args(args, sizeof(args)) == 0u) {
        return -1;
    }
    token = fat_find_token_value(args, "mount=");
    if (!token) {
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

/* The `block` class instance of the disk this driver was spawned for: the
 * fingerprint of the canonical id in `id=`.
 *
 * The id is copied out of the argument blob because it is not NUL-terminated
 * there -- tokens are space-separated -- and the fingerprint is defined over the
 * id alone. Returns 0 when there is no usable id, which no valid device has.  */
static uint32_t fat_parse_requested_instance(void) {
    char args[FAT_STARTUP_ARGS_MAX];
    char id[BLOCK_DESCRIPTOR_ID_MAX];
    const char* token = 0;
    uint32_t n = 0;
    if (wasmos_startup_args(args, sizeof(args)) == 0u) {
        return 0u;
    }
    token = fat_find_token_value(args, "id=");
    if (!token) {
        return 0u;
    }
    while (n + 1u < sizeof(id) && token[n] != '\0' && token[n] != ' ') {
        id[n] = token[n];
        ++n;
    }
    id[n] = '\0';
    /* A truncated id fingerprints to a different value than the backend
     * registered, so refuse it rather than search for a disk that cannot answer. */
    if (n == 0u || (token[n] != '\0' && token[n] != ' ')) {
        return 0u;
    }
    /* Held only once the id is known good, so g_source_id never reports a disk
     * this driver refused to address. */
    str_copy(g_source_id, sizeof(g_source_id), id);
    return wasmos_block_fingerprint(id);
}

/* The `volume` class instance for `g_source_id`, derived rather than looked up:
 * a volume's canonical id is `volume:` prefixed to its backing device's, and
 * the instance is a fingerprint of that string. Returns 0 when the id does not
 * fit, which leaves the volume unclaimed rather than claiming the wrong one. */
static uint32_t fat_volume_instance_of(const char* id) {
    static const char prefix[] = "volume:";
    char volume_id[VOLUME_DESCRIPTOR_ID_MAX];
    uint32_t n = 0u;
    uint32_t i = 0u;

    if (!id || id[0] == '\0') {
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
 * ADVISORY, and deliberately fire-and-forget, on the same terms as fs_wfs's:
 * the volume manager is not in the I/O path
 * (architecture/37-volume-manager.md §5), so the claim changes nothing about
 * this mount. What it changes is what everything else may do to the device
 * underneath it -- `fsck`, `mkfs`, and the partition manager, which refuses to
 * retire a partition whose volume is claimed. Without this a FAT mount was
 * invisible to all three: the claim was the only live record of what is mounted
 * and only WFS wrote to it.
 *
 * The answer is addressed to the control endpoint and dropped there; nothing
 * waits on it, so an advisory record cannot stall a boot. A volume no volume
 * manager published has no endpoint to claim at and is simply not claimed. */
static void fat_volume_claim(int32_t claim) {
    if (g_volume_instance == 0u || g_volmgr_endpoint < 0) {
        return;
    }
    (void)wasmos_ipc_send(g_volmgr_endpoint,
                          g_ctl_endpoint,
                          VOLUME_IPC_CLAIM_REQ,
                          FAT_CTL_CLAIM,
                          (int32_t)g_volume_instance,
                          claim,
                          0,
                          0);
}

/* Send a reply, treating a full receiver queue as backpressure rather than
 * failure: retry up to FAT_REPLY_SEND_RETRIES times, yielding between tries.
 *
 * A dropped reply is unrecoverable for the peer. It is waiting on exactly this
 * message and has no timeout, so IPC_ERR_FULL discarded here strands the
 * requester, and behind it every client of that requester -- which is how a
 * single refused FS_IPC_RESP wedges a whole session.
 *
 * Every request is answered with this one message -- a listing goes into the
 * client's buffer, not out as a message per entry -- so this driver never
 * fills its requester's endpoint by itself.
 *
 * Returns the final send result; a caller with nowhere to report it may ignore
 * it, but exhausting the retries means the peer is stranded. */
static int32_t fat_send_reply(int32_t dest, int32_t type, uint32_t request_id, int32_t a0,
                              int32_t a1, int32_t a2, int32_t a3) {
    return wasmos_sys_ipc_send_retry(dest,
                                     g_fs_endpoint,
                                     type,
                                     (int32_t)request_id,
                                     a0,
                                     a1,
                                     a2,
                                     a3,
                                     (int32_t)FAT_REPLY_SEND_RETRIES);
}

/* Answer an IPC FSMGR_IPC_BACKEND_INFO_REQ pull: write this driver's mount
 * name into the buffer the puller supplied (arg0) and report its length. The
 * buffer belongs to the puller, which releases it; this driver only writes
 * into a grant it holds for the duration of the reply. Who the mount owner is
 * the trust rule decides (fat_trust_answer). */
static void fat_report_backend_info(int32_t dst, int32_t request_id, int32_t buffer_id) {
    int32_t name_len = 0;
    int32_t source_len = 0;
    if (buffer_id > 0 && g_mount_len > 0 &&
        wasmos_xfer_buffer_write(buffer_id, g_mount_name, g_mount_len, 0) == 0) {
        name_len = g_mount_len;
    }
    /* The device id follows the mount name in the same buffer, delimited by the
     * lengths rather than by a terminator. Written only when the name was, since
     * its offset is the name's length: a reader given a source length but no name
     * could not find it. */
    if (name_len > 0) {
        int32_t id_len = (int32_t)strlen(g_source_id);
        if (id_len > 0 && wasmos_xfer_buffer_write(buffer_id, g_source_id, id_len, name_len) == 0) {
            source_len = id_len;
        }
    }
    (void)fat_send_reply(dst,
                         FSMGR_IPC_BACKEND_INFO_RESP,
                         (uint32_t)request_id,
                         FSMGR_BACKEND_BLOCK,
                         FS_TYPE_FAT,
                         name_len,
                         source_len);
}

/* --- op pool / FIFO --- */

static fat_op_ctx_t* fat_op_alloc(void) {
    for (uint32_t i = 0; i < FAT_MAX_INFLIGHT; ++i) {
        if (!g_ops[i].in_use) {
            memset(&g_ops[i], 0, sizeof(g_ops[i]));
            g_ops[i].in_use = 1;
            return &g_ops[i];
        }
    }
    return 0;
}

static void fat_op_free(fat_op_ctx_t* op) {
    /* Drop the grant the read path may have extended to the block server. Doing
     * it here — the single teardown path for both success and failure — is what
     * keeps a request from leaking a writable grant to the client's buffer. */
    if (op->zc_borrow > 0) {
        (void)wasmos_xfer_buffer_unborrow(op->zc_borrow);
    }
    op->zc_borrow = 0;
    free(op->bytes);
    op->bytes = 0;
    fat_block_release(&g_blk, op);
    op->in_use = 0;
    /* A context is free: the channel record deferred for want of one is taken
     * at the next poll. */
    if (g_chan_deferred) {
        g_chan_deferred = 0;
        wasmos_sys_chan_service_resume(&g_svc);
    }
}

static void fat_fifo_push(fat_op_ctx_t* op) {
    g_fifo[g_fifo_tail] = op;
    g_fifo_tail = (g_fifo_tail + 1u) % FAT_FIFO_CAP;
    g_fifo_len++;
}

static fat_op_ctx_t* fat_fifo_pop(void) {
    fat_op_ctx_t* op;
    if (g_fifo_len == 0) {
        return 0;
    }
    op = g_fifo[g_fifo_head];
    g_fifo_head = (g_fifo_head + 1u) % FAT_FIFO_CAP;
    g_fifo_len--;
    return op;
}

/* Map a forwarded FS request type to the op enum.  Returns 0 for a type this
 * backend does not implement. */
static fat_op_t fat_op_for_type(int32_t type) {
    switch (type) {
    case FS_IPC_OPEN_REQ:
        return FAT_OP_OPEN;
    case FS_IPC_READ_REQ:
        return FAT_OP_READ;
    case FS_IPC_WRITE_REQ:
        return FAT_OP_WRITE;
    case FS_IPC_STAT_REQ:
        return FAT_OP_STAT;
    case FS_IPC_SEEK_REQ:
        return FAT_OP_SEEK;
    case FS_IPC_CLOSE_REQ:
        return FAT_OP_CLOSE;
    case FS_IPC_UNLINK_REQ:
        return FAT_OP_UNLINK;
    case FS_IPC_RENAME_REQ:
        return FAT_OP_RENAME;
    case FS_IPC_MKDIR_REQ:
        return FAT_OP_MKDIR;
    case FS_IPC_RMDIR_REQ:
        return FAT_OP_RMDIR;
    case FS_IPC_READDIR_REQ:
        return FAT_OP_READDIR;
    default:
        return FAT_OP_NONE;
    }
}

/* The quiesce step. Every write this driver issues is complete when its reply
 * lands, and the FIFO has already run every request that arrived before this
 * one, so the only thing left between the volume and its media is the device's
 * volatile write cache. */
static fat_r_t fat_op_quiesce(fat_op_ctx_t* op, fat_block_t* blk) {
    FAT_CO_BEGIN(op);
    FAT_CO_FLUSH(op, blk);
    FAT_CO_END(op);
}

/* The bring-up steps: IDENTIFY the device, then mount what is on it.
 *
 * IDENTIFY comes first because the descriptor says WHAT this device is.
 * `partition` nonzero means a partition, which the partition manager serves by
 * rebasing every transfer onto its window -- so its LBA 0 is the volume's boot
 * sector and it holds no table. That is the whole reason this driver parses no
 * partition table for a volume the partition manager named: it read the table
 * already, and a second reader is a second answer. `lba_start` records where
 * the window sits on the underlying disk and is never an address a client
 * sends. A driver that mounted first would have to work that out by looking.
 *
 * Nothing is advertised from here: the volume is registered only once this op
 * has completed (fat_bringup_done), so the driver never claims or announces a
 * volume it has not identified and parsed. */
static fat_r_t fat_op_bringup(fat_op_ctx_t* op, fat_block_t* blk) {
    FAT_CO_BEGIN(op);
    FAT_CO_AWAIT(op, fat_block_identify(blk, &g_desc));
    g_identified = 1;
    g_mount_unit = (uint8_t)(g_desc.unit & 0xFFu);
    fat_mount_init(&g_mnt, g_desc.partition != 0u ? 1u : 0u);
    FAT_CO_AWAIT(op, fat_geom_mount_step(&g_mnt, blk));
    FAT_CO_END(op);
}

/* Advance the active op one step (dispatch to its coroutine). */
static fat_r_t fat_op_dispatch(fat_op_ctx_t* op) {
    switch (op->op) {
    case FAT_OP_BRINGUP:
        return fat_op_bringup(op, &g_blk);
    case FAT_OP_QUIESCE:
        return fat_op_quiesce(op, &g_blk);
    case FAT_OP_OPEN:
        return fat_op_open(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_READ:
        return fat_op_read(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_WRITE:
        return fat_op_write(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_STAT:
        return fat_op_stat(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_SEEK:
        return fat_op_seek(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_CLOSE:
        return fat_op_close(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_UNLINK:
        return fat_op_unlink(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_RENAME:
        return fat_op_rename(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_MKDIR:
        return fat_op_mkdir(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_RMDIR:
        return fat_op_rmdir(op, &g_blk, &g_mnt, &g_pool);
    case FAT_OP_READDIR:
        return fat_op_readdir(op, &g_blk, &g_mnt);
    default:
        op->err = WASMOS_ERR_FS_UNSUPPORTED;
        return FAT_R_ERR;
    }
}

/* Answer a quiesce once its flush has completed or failed.
 *
 * DONE is sent either way. The sequence has no failure reply, and a volume
 * whose cache did not commit is in the state a missed shutdown leaves it in:
 * FAT carries no clean mark, so the next mount cannot tell the difference and
 * fsck is what repairs it.
 *
 * The volume claim is released before DONE goes out, because once this driver
 * answers it may be torn down at any moment and a claim that outlives its holder
 * makes the volume permanently unformattable and its partition permanently
 * unretirable. Only a quiesce that ends this mount reaches here -- a request
 * from a sender not entitled to it is answered on arrival (fat_accept_shutdown)
 * -- so releasing is always right.
 *
 * An unmount ends this process, a machine shutdown does not. After an unmount
 * the machine keeps running and the path may be mounted again, but this process
 * still holds the registrations derived from that mount -- its `fs.backend`
 * class instance and its service name -- so a surviving backend blocks its own
 * replacement. The reactor leaves its loop on g_unmounted, after this returns,
 * so DONE is out first. A machine shutdown leaves the reactor serving: the
 * sequence is sequential and the process manager decides when each participant
 * goes. */
static void fat_quiesce_done(fat_op_ctx_t* op, fat_r_t r) {
    if (r == FAT_R_DONE) {
        (void)printf("[fat] flushed mount=%s\n", g_mount_name);
    } else {
        (void)printf("[fat] flush failed mount=%s err=%d\n", g_mount_name, (int)op->err);
    }
    fat_volume_claim(0);
    if (op->on_chan) {
        /* Published at once: an unmount ends the process before the next
         * turn's flush. */
        (void)wasmos_sys_chan_complete(&g_svc, op->ref, 0, 0, 0, 0);
        wasmos_sys_chan_service_flush(&g_svc);
    } else {
        (void)fat_send_reply(
            op->source, WASMOS_IPC_SHUTDOWN_DONE, (uint32_t)op->request_id, 0, 0, 0, 0);
    }
    if (op->arg0 == WASMOS_SHUTDOWN_REASON_UNMOUNT) {
        fat_log("unmounted\n");
        g_unmounted = 1;
    }
}

/* Tell the process manager this backend is ready, once everything a caller of
 * a ready backend relies on holds: the registration was accepted, the volume
 * is claimed (or has no publisher to claim at), and fs-manager, which owns the
 * mount, has pulled the backend's identity (the trust rule's ready: the first
 * BACKEND_INFO answered to the `fs.vfs` holder).
 *
 * Not waited for: fs-manager may already be calling into this backend (mount
 * points), with the process manager waiting on fs-manager. See
 * wasmos_sys_notify_ready_nowait. */
static void fat_report_ready(void) {
    if (g_ready_sent || !g_registered || !g_claim_settled || !g_pulled) {
        return;
    }
    g_ready_sent = 1;
    if (wasmos_sys_notify_ready_nowait(g_proc_endpoint) != 0) {
        fat_log("ready notification failed\n");
    }
}

/* Register this backend under the fs.backend class (SVC_IPC_REGISTER_DESC_REQ,
 * docs/architecture/09-process-and-ipc.md, "Class-Based Discovery"). The
 * descriptor is staged in a buffer this driver owns and keeps until the answer
 * arrives on the control endpoint (fat_on_registered). Returns 0, or
 * WASMOS_ERR_FS_BUFFER when the descriptor could not be staged and
 * WASMOS_ERR_FS_IO when the request could not be sent.
 *
 * The class INSTANCE is a fingerprint of the MOUNT PATH, not a packed
 * (kind, unit) pair. A path is unique by construction -- fs-manager refuses
 * a second mount at one -- while a unit is not: it is backend-local, and a
 * partition reports the unit of the disk it lives on, so two partitions of
 * one disk derived the same instance and the second registration was refused
 * with its mount never appearing. fs_wfs and fs_tmpfs derive theirs the same
 * way.
 *
 * WANTS_SHUTDOWN: a halt must not cut power while the device's write cache
 * still holds this volume's last writes, or while a client write is
 * half-way through its FAT and directory updates. */
static int32_t fat_register_send(void) {
    svc_register_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)g_fs_endpoint;
    desc.flags = WASMOS_SVC_FLAG_WANTS_SHUTDOWN;
    str_copy(desc.name, sizeof(desc.name), g_service_name);
    desc.instance = wasmos_class_instance_fingerprint(g_mount_name);
    str_copy(desc.class_name, sizeof(desc.class_name), FSMGR_BACKEND_CLASS);
    g_register_bid = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (g_register_bid < 0) {
        g_register_bid = -1;
        return WASMOS_ERR_FS_BUFFER;
    }
    if (wasmos_ipc_send(g_proc_endpoint,
                        g_ctl_endpoint,
                        SVC_IPC_REGISTER_DESC_REQ,
                        FAT_CTL_REGISTER,
                        0,
                        (int32_t)sizeof(desc),
                        g_register_bid,
                        0) != 0) {
        (void)wasmos_xfer_buffer_release(g_register_bid);
        g_register_bid = -1;
        return WASMOS_ERR_FS_IO;
    }
    return 0;
}

/* The registration's answer. A refusal is fatal: an unregistered backend is
 * one fs-manager never finds. */
static void fat_on_registered(const wasmos_ipc_message_t* m) {
    (void)wasmos_xfer_buffer_release(g_register_bid);
    g_register_bid = -1;
    if (m->type != SVC_IPC_REGISTER_RESP || m->arg0 != 0) {
        (void)printf("[fat] fs.backend register failed err=%d\n", (int)fat_svc_error_code(m));
        fat_stall();
    }
    g_registered = 1;
    /* The MOUNT is named, not just the fact of registering. A boot carries more
     * than one FAT backend -- /boot and /user -- and a log that cannot tell
     * them apart cannot answer the one question a stalled boot raises: did
     * /boot's instance come up? One capture of `[BUG][P0]` showed a single
     * "fs.backend registered" and no /boot mount, and which of the two had
     * registered was unknowable from the log. */
    (void)printf("[fat] fs.backend registered mount=%s\n", g_mount_name);
}

/* The `volume` class enumeration's answer: find the provider that published
 * this driver's volume and claim the volume there. A refused enumeration, or
 * one that does not name the volume, leaves it unclaimed. */
static void fat_on_volume_providers(const wasmos_ipc_message_t* m) {
    if (m->type == SVC_IPC_LOOKUP_CLASS_RESP) {
        g_volmgr_endpoint = fat_class_provider(g_volume_enum_bid, m->arg0, g_volume_instance);
    }
    (void)wasmos_xfer_buffer_release(g_volume_enum_bid);
    g_volume_enum_bid = -1;
    fat_volume_claim(1);
    g_claim_settled = 1;
}

/* Take one message from the control endpoint: an answer from the process
 * manager, matched by request id to the request still waiting for it, or the
 * `fs.vfs` resolution's answer or event, which the trust rule takes. Anything
 * else there -- the volume manager's answer to a claim, a hangup -- has no
 * waiter and is dropped. */
static void fat_on_control(void) {
    wasmos_ipc_message_t m;
    if (wasmos_ipc_try_recv_message(g_ctl_endpoint, &m) <= 0) {
        return;
    }
    if (m.source != g_proc_endpoint) {
        return;
    }
    if (fsbt_hand_on_message(&g_trust, &m)) {
        return;
    }
    if (m.request_id == FAT_CTL_VOLUME_ENUMERATE && g_volume_enum_bid >= 0) {
        fat_on_volume_providers(&m);
    } else if (m.request_id == FAT_CTL_REGISTER && g_register_bid >= 0) {
        fat_on_registered(&m);
    }
    fat_report_ready();
}

/* Advertise the mounted volume: claim it, then register the backend.
 *
 * The claim is asked for the moment the volume is mounted rather than once the
 * driver is ready: between those two points the volume is already being read,
 * and a tool that checked the claim in that window would see an unheld volume
 * it is free to write over. Its enumeration goes out ahead of the registration
 * and the ready notification waits for it (fat_report_ready). */
static void fat_advertise(void) {
    int32_t rc;
    g_volume_instance = fat_volume_instance_of(g_source_id);
    if (g_volume_instance != 0u) {
        rc = fat_class_enumerate(
            g_proc_endpoint, g_ctl_endpoint, "volume", FAT_CTL_VOLUME_ENUMERATE);
        if (rc >= 0) {
            g_volume_enum_bid = rc;
        }
    }
    if (g_volume_enum_bid < 0) {
        g_claim_settled = 1;
    }
    rc = fat_register_send();
    if (rc != 0) {
        (void)printf("[fat] fs.backend register failed err=%d\n", (int)rc);
        fat_stall();
    }
    g_advertised = 1;
}

/* Bring-up ended. A failure is fatal and leaves the process parked rather
 * than exiting (fat_stall): there is no requester to answer, and the failed
 * step and its packed code are what the log carries -- the block server's own
 * code when it refused, WASMOS_ERR_BLOCK_DEV_GONE when it ended and did not
 * come back. */
static void fat_bringup_done(fat_op_ctx_t* op, fat_r_t r) {
    if (r != FAT_R_DONE) {
        (void)printf("[fat] %s failed mount=%s err=%d\n",
                     g_identified ? "mount" : "identify",
                     g_mount_name,
                     (int)op->err);
        fat_stall();
    }
    fat_advertise();
}

/* Answer a channel request's op: its completion, with the IPC answer's words
 * in reply[] (doc 33, "Completion encoding"). A READ's bytes are already in
 * its result target, placed by result_write or by the disk; a READDIR's
 * listing went into the target, or into the op's inline sink, which travels
 * in the CQ slot. */
static void fat_chan_respond(fat_op_ctx_t* op, fat_r_t r) {
    uint32_t reply[4] = {0, 0, 0, 0};
    /* The block server's grant on the target's buffer ends before the
     * completion: a client that releases its buffer on the answer finds no
     * grant of this backend's beneath it. */
    if (op->zc_borrow > 0) {
        (void)wasmos_xfer_buffer_unborrow(op->zc_borrow);
    }
    op->zc_borrow = 0;
    if (r != FAT_R_DONE) {
        (void)wasmos_sys_chan_complete(
            &g_svc, op->ref, op->err ? op->err : WASMOS_ERR_FS_IO, 0, 0, 0);
        return;
    }
    if (op->op == FAT_OP_READDIR) {
        const int32_t status = fs_listing_status(&op->readdir.listing);
        int32_t bytes = 0;
        int32_t entries = 0;
        int32_t next = 0;
        if (status != WASMOS_ERR_NONE) {
            (void)wasmos_sys_chan_complete(&g_svc, op->ref, status, 0, 0, 0);
            return;
        }
        fs_listing_reply(&op->readdir.listing, &bytes, &entries, &next);
        reply[1] = (uint32_t)bytes;
        reply[2] = (uint32_t)entries;
        reply[3] = (uint32_t)next;
        (void)wasmos_sys_chan_complete(&g_svc, op->ref, 0, reply, op->bytes, (uint32_t)bytes);
        return;
    }
    if (op->resp_override) {
        reply[0] = (uint32_t)op->resp_arg0;
        reply[1] = (uint32_t)op->resp_arg1;
    }
    (void)wasmos_sys_chan_complete(
        &g_svc, op->ref, 0, reply, 0, op->op == FAT_OP_READ ? op->done : 0u);
}

static void fat_send_response(fat_op_ctx_t* op, fat_r_t r) {
    if (op->op == FAT_OP_BRINGUP) {
        fat_bringup_done(op, r);
        return;
    }
    if (op->op == FAT_OP_QUIESCE) {
        fat_quiesce_done(op, r);
        return;
    }
    if (op->on_chan) {
        fat_chan_respond(op, r);
        return;
    }
    if (r == FAT_R_DONE && op->op == FAT_OP_READDIR) {
        /* The listing went into the client's buffer; the answer says how much,
         * and where the next chunk starts (wasmos/fs_listing.h). */
        const int32_t status = fs_listing_status(&op->readdir.listing);
        int32_t bytes = 0;
        int32_t entries = 0;
        int32_t next = 0;
        if (status != WASMOS_ERR_NONE) {
            (void)fat_send_reply(op->source, FS_IPC_ERROR, op->request_id, status, 0, 0, 0);
            return;
        }
        fs_listing_reply(&op->readdir.listing, &bytes, &entries, &next);
        (void)fat_send_reply(op->source, FS_IPC_RESP, op->request_id, 0, bytes, entries, next);
        return;
    }
    if (r == FAT_R_DONE) {
        int32_t a0 = op->resp_override ? op->resp_arg0 : 0;
        int32_t a1 = op->resp_override ? op->resp_arg1 : 0;
        (void)fat_send_reply(op->source, FS_IPC_RESP, op->request_id, a0, a1, 0, 0);
    } else {
        /* A step that returns FAT_R_ERR without recording a code -- the
         * fat_block_read_direct submit paths -- failed talking to the block
         * device, which is what IO names. */
        int32_t err = op->err ? op->err : WASMOS_ERR_FS_IO;
        (void)fat_send_reply(op->source, FS_IPC_ERROR, op->request_id, err, 0, 0, 0);
    }
}

/* Drive the active op one step, completing it (answer + free) on DONE/ERR or
 * leaving it active on WAIT. The volume is mounted by the time any op but
 * bring-up runs: bring-up is the first op queued, the FIFO runs ops in order,
 * and a bring-up that fails parks the process. */
static void fat_drive_active(void) {
    fat_r_t r;
    if (!g_active) {
        return;
    }
    fat_block_set_owner(&g_blk, g_active);

    r = fat_op_dispatch(g_active);
    if (r == FAT_R_WAIT) {
        return;
    }
    fat_send_response(g_active, r);
    fat_op_free(g_active);
    g_active = 0;
}

/* How often the reactor wakes to age a held block transfer. The hold window is
 * WASMOS_BLOCK_HOLD_MS, so this bounds how far past it a held op is failed. */
#define FAT_HOLD_POLL_MS 500

/* Act on what the block layer returned for the active op: resume it on a
 * completed transfer, or answer and free it on a failed one. Anything else --
 * no op, or one that is not active -- needs nothing. */
static void fat_settle_block(fat_op_ctx_t* o, int ok) {
    if (!o || o != g_active) {
        return;
    }
    if (ok) {
        fat_drive_active();
        return;
    }
    if (!g_active->err) {
        g_active->err = WASMOS_ERR_FS_IO;
    }
    fat_send_response(g_active, FAT_R_ERR);
    fat_op_free(g_active);
    g_active = 0;
}

/* The quiesce context of one kind, taken and ready to queue; 0 when that kind
 * is already queued, whose quiesce commits everything a repeat could ask for,
 * so the caller answers the repeat at once. */
static fat_op_ctx_t* fat_quiesce_take(int unmount, int32_t reason) {
    fat_op_ctx_t* op = &g_quiesce[unmount ? FAT_QUIESCE_UNMOUNT : FAT_QUIESCE_MACHINE];
    if (op->in_use) {
        return 0;
    }
    memset(op, 0, sizeof(*op));
    op->in_use = 1;
    op->op = FAT_OP_QUIESCE;
    op->type = WASMOS_IPC_SHUTDOWN_REQ;
    op->arg0 = reason;
    return op;
}

/* WASMOS_IPC_SHUTDOWN_REQ (arg0 = WASMOS_SHUTDOWN_REASON_*): queue a quiesce
 * behind every request already accepted, answered by fat_quiesce_done.
 *
 * Each kind is accepted from the one sender entitled to it: an unmount from the
 * mount's OWNER (fs-manager, as the trust rule names it), a halt or reboot from
 * the process manager. IPC
 * checks that a message came from the endpoint it claims, not that its sender is
 * entitled to what it asks, and any client that found this backend through the
 * `fs.backend` class can send this opcode. An unmount from anyone else would
 * bypass fs-manager's busy and bootstrap rules, `/boot` included; a machine
 * shutdown from anyone else would take the slot the process manager's own
 * request needs, so that request would be answered as a repeat while the
 * impostor's flush was still queued and the power cut before it ran. A request
 * from the wrong sender is answered at once and changes nothing: no flush, no
 * claim release, no exit.
 *
 * A repeat of a kind already queued is answered at once as well: the queued
 * quiesce commits everything the repeat could ask for. */
static void fat_accept_shutdown(int32_t src, int32_t request_id, int32_t reason) {
    const int unmount = reason == WASMOS_SHUTDOWN_REASON_UNMOUNT;
    const int entitled = unmount
                             ? fsbt_may_unmount(&g_trust, (uint32_t)wasmos_ipc_endpoint_owner(src))
                             : src == g_proc_endpoint;
    fat_op_ctx_t* op;

    if (!entitled) {
        fat_log(unmount ? "ignoring an unmount from something that does not own this mount\n"
                        : "ignoring a shutdown that did not come from the process manager\n");
        (void)fat_send_reply(src, WASMOS_IPC_SHUTDOWN_DONE, (uint32_t)request_id, 0, 0, 0, 0);
        return;
    }
    op = fat_quiesce_take(unmount, reason);
    if (!op) {
        (void)fat_send_reply(src, WASMOS_IPC_SHUTDOWN_DONE, (uint32_t)request_id, 0, 0, 0, 0);
        return;
    }
    op->source = src;
    op->request_id = request_id;
    fat_fifo_push(op);
}

/* Pull the next queued op into the active slot and drive it, repeating while ops
 * complete synchronously (no I/O) so the FIFO drains promptly. */
static void fat_activate_next(void) {
    /* Stops at an answered unmount, which may complete synchronously here -- a
     * flush refused at submission (no live disk) fails without a reply to wait
     * for -- so no op queued behind it is started on an unmounted volume. */
    while (!g_active && g_fifo_len > 0 && !g_unmounted) {
        g_active = fat_fifo_pop();
        fat_drive_active();
    }
}

/* --- channels (docs/architecture/33-completion-ports.md) --- */

/* A channel READ's bytes at offset `at` of its result, bounded to the result
 * target by the channel library. */
static int32_t fat_chan_put(fat_op_ctx_t* op, const void* src, uint32_t n, uint32_t at) {
    return wasmos_sys_chan_result_write(&g_svc, op->ref, at, src, n);
}

/* A channel WRITE's inline bytes, copied out of its record at accept. */
static int32_t fat_chan_get_inline(fat_op_ctx_t* op, void* dst, uint32_t n, uint32_t at) {
    if (at > op->bytes_len || n > op->bytes_len - at) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    memcpy(dst, op->bytes + at, n);
    return 0;
}

/* A path request's record (wasmos_fs_path_req_t) and the path after it into
 * op->path, and RENAME's destination, after a NUL, into op->rename_path; arg0
 * and arg1 then say what an IPC request's would (the lengths and OPEN's or
 * STAT's flags). Returns 0 or the packed reason. */
static int32_t fat_chan_accept_paths(fat_op_ctx_t* op, const wasmos_sys_chan_req_t* req) {
    wasmos_fs_path_req_t h;
    uint32_t room;
    if (req->length < (uint32_t)sizeof(h)) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    memcpy(&h, req->payload, sizeof(h));
    room = req->length - (uint32_t)sizeof(h);
    if (h.path_len == 0u || h.path_len > room) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (h.path_len >= sizeof(op->path)) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    memcpy(op->path, req->payload + sizeof(h), h.path_len);
    op->path[h.path_len] = '\0';
    op->arg0 = (int32_t)h.path_len;
    op->arg1 = (int32_t)h.flags;
    if (op->op == FAT_OP_RENAME) {
        if (h.second_len == 0u || room - h.path_len < 1u || h.second_len > room - h.path_len - 1u) {
            return WASMOS_ERR_FS_BAD_ARGS;
        }
        if (h.second_len >= sizeof(op->rename_path)) {
            return WASMOS_ERR_FS_PATH_TOO_LONG;
        }
        memcpy(op->rename_path, req->payload + sizeof(h) + h.path_len + 1u, h.second_len);
        op->rename_path[h.second_len] = '\0';
        op->arg1 = (int32_t)h.second_len;
    }
    op->paths_in = 1;
    return 0;
}

/* Fill `op` from channel request `req` so the op step runs it as the FS_IPC_*
 * message of the same opcode (doc 33, "Request payloads"): the record's words
 * in arg0..arg3, the paths copied in, a READ's result target as the
 * destination (arg2 its buffer, arg3 this backend's borrow of it for a direct
 * read, data_base its offset), a WRITE's data inline or from the buffer its
 * client lent. Files belong to the channel's client context. Returns 0, or the
 * packed reason the request completes with. */
static int32_t fat_chan_accept(fat_op_ctx_t* op, const wasmos_sys_chan_req_t* req) {
    wasmos_sys_chan_result_target_t target;
    int32_t rc;
    op->on_chan = 1;
    op->ref = req->ref;
    op->type = (int32_t)req->opcode;
    op->op = fat_op_for_type(op->type);
    op->owner = (int32_t)req->client_context;
    switch (op->op) {
    case FAT_OP_OPEN:
    case FAT_OP_STAT:
    case FAT_OP_UNLINK:
    case FAT_OP_RENAME:
    case FAT_OP_MKDIR:
    case FAT_OP_RMDIR:
        return fat_chan_accept_paths(op, req);
    case FAT_OP_READ:
    case FAT_OP_SEEK:
    case FAT_OP_CLOSE: {
        wasmos_fs_fd_req_t h;
        if (req->length < (uint32_t)sizeof(h)) {
            return WASMOS_ERR_FS_BAD_ARGS;
        }
        memcpy(&h, req->payload, sizeof(h));
        op->arg0 = (int32_t)h.fd;
        op->arg1 = (int32_t)h.arg1;
        op->arg2 = (int32_t)h.arg2;
        if (op->op != FAT_OP_READ) {
            return 0;
        }
        /* A READ's count is the request's result_max. */
        rc = wasmos_sys_chan_result_target(&g_svc, req->ref, &target);
        if (rc != 0) {
            return rc;
        }
        op->arg1 = req->result_max > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)req->result_max;
        op->arg2 = (int32_t)target.buffer_id;
        op->arg3 = (int32_t)target.borrow_id;
        op->data_base = target.offset;
        op->put = fat_chan_put;
        return 0;
    }
    case FAT_OP_WRITE: {
        wasmos_fs_write_req_t h;
        if (req->length < (uint32_t)sizeof(h)) {
            return WASMOS_ERR_FS_BAD_ARGS;
        }
        memcpy(&h, req->payload, sizeof(h));
        if (h.length > (uint32_t)INT32_MAX) {
            return WASMOS_ERR_FS_BAD_ARGS;
        }
        op->arg0 = (int32_t)h.fd;
        op->arg1 = (int32_t)h.length;
        if (h.data_buffer_id == 0u) {
            if (h.length > req->length - (uint32_t)sizeof(h)) {
                return WASMOS_ERR_FS_BAD_ARGS;
            }
            if (h.length > 0u) {
                op->bytes = (uint8_t*)malloc(h.length);
                if (!op->bytes) {
                    return WASMOS_NOMEM;
                }
                memcpy(op->bytes, req->payload + sizeof(h), h.length);
            }
            op->bytes_len = h.length;
            op->get = fat_chan_get_inline;
            return 0;
        }
        /* A named buffer is read only when the channel's client lent it READ
         * (fs-manager's reborrow on the backend hop). */
        if (wasmos_xfer_buffer_lent_by((int32_t)h.data_buffer_id,
                                       (int32_t)req->client_context,
                                       WASMOS_BUFFER_GRANT_READ) != 0) {
            return WASMOS_ERR_FS_NOT_LENT;
        }
        if ((uint64_t)h.data_offset + h.length > (uint64_t)INT32_MAX) {
            return WASMOS_ERR_FS_BAD_ARGS;
        }
        op->arg2 = (int32_t)h.data_buffer_id;
        op->data_base = h.data_offset;
        return 0;
    }
    case FAT_OP_READDIR: {
        /* The mount-relative directory after the record; empty is refused, as
         * on IPC, rather than read as the mount root. */
        wasmos_fs_readdir_req_t h;
        if (req->length < (uint32_t)sizeof(h)) {
            return WASMOS_ERR_FS_BAD_ARGS;
        }
        memcpy(&h, req->payload, sizeof(h));
        if (h.path_len == 0u || h.path_len > req->length - (uint32_t)sizeof(h)) {
            return WASMOS_ERR_FS_BAD_ARGS;
        }
        if (h.path_len >= sizeof(op->dir_name)) {
            return WASMOS_ERR_FS_PATH_TOO_LONG;
        }
        memcpy(op->dir_name, req->payload + sizeof(h), h.path_len);
        op->dir_name[h.path_len] = '\0';
        rc = wasmos_sys_chan_result_target(&g_svc, req->ref, &target);
        if (rc != 0) {
            return rc;
        }
        if (target.kind == WASMOS_CHAN_RESULT_INLINE) {
            /* The listing outlives this call (the op yields on the disk), so
             * the inline sink is the op's. */
            op->bytes_len = target.capacity;
            op->bytes = (uint8_t*)malloc(target.capacity > 0u ? target.capacity : 1u);
            if (!op->bytes) {
                return WASMOS_NOMEM;
            }
            fs_listing_init_inline(
                &op->readdir.listing, op->bytes, target.capacity, (int32_t)h.cursor);
        } else {
            fs_listing_init_buffer(&op->readdir.listing,
                                   (int32_t)target.buffer_id,
                                   target.offset,
                                   target.capacity,
                                   (int32_t)h.cursor);
        }
        return 0;
    }
    default:
        return WASMOS_ERR_FS_UNSUPPORTED;
    }
}

/* SHUTDOWN on a channel: {uint32_t reason}, and only the UNMOUNT travels on a
 * channel (halt and reboot come from the process manager as plain IPC). It
 * queues the unmount quiesce when the channel's context is the mount owner,
 * and completes FS_NOT_AUTHORIZED, changing nothing, from any other. */
static void fat_chan_shutdown(const wasmos_sys_chan_req_t* req) {
    uint32_t reason = 0;
    fat_op_ctx_t* op;
    if (req->length >= (uint32_t)sizeof(reason)) {
        memcpy(&reason, req->payload, sizeof(reason));
    }
    if (reason != (uint32_t)WASMOS_SHUTDOWN_REASON_UNMOUNT) {
        (void)wasmos_sys_chan_complete(&g_svc, req->ref, WASMOS_ERR_CHAN_BAD_REQUEST, 0, 0, 0);
        return;
    }
    if (!fsbt_may_unmount(&g_trust, req->client_context)) {
        fat_log("ignoring an unmount from something that does not own this mount\n");
        (void)wasmos_sys_chan_complete(&g_svc, req->ref, WASMOS_ERR_FS_NOT_AUTHORIZED, 0, 0, 0);
        return;
    }
    op = fat_quiesce_take(1, (int32_t)reason);
    if (!op) {
        (void)wasmos_sys_chan_complete(&g_svc, req->ref, 0, 0, 0, 0);
        return;
    }
    op->on_chan = 1;
    op->ref = req->ref;
    fat_fifo_push(op);
}

/* The service's on_request: one validated record. BACKEND_INFO goes to the
 * trust rule, refused FS_NOT_READY before the volume is advertised as on IPC.
 * An opcode outside the backend protocol completes CHAN_BAD_REQUEST, from
 * anyone. Every other request is served only from the `fs.vfs` holder's
 * context (fsbt_may_serve): it waits in its SQ while the name is unbound and
 * completes FS_NOT_AUTHORIZED from any other context. A file request takes
 * an op context and queues behind the active op, or is deferred (left in its
 * SQ) while every context is in use. */
static int32_t fat_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                              void* user) {
    fat_op_ctx_t* op;
    int32_t rc;
    (void)user;
    if (req->opcode == (uint32_t)FSMGR_IPC_BACKEND_INFO_REQ) {
        fsbt_info_t info;
        if (!g_advertised) {
            (void)wasmos_sys_chan_complete(svc, req->ref, WASMOS_ERR_FS_NOT_READY, 0, 0, 0);
            return 0;
        }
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
    rc = fsbt_may_serve(&g_trust, req->client_context);
    if (rc == WASMOS_SYS_CHAN_DEFER) {
        return rc;
    }
    if (rc != 0) {
        (void)wasmos_sys_chan_complete(svc, req->ref, rc, 0, 0, 0);
        return 0;
    }
    if (req->opcode == (uint32_t)WASMOS_IPC_SHUTDOWN_REQ) {
        fat_chan_shutdown(req);
        return 0;
    }
    if (req->opcode == (uint32_t)FS_IPC_READY_REQ) {
        (void)wasmos_sys_chan_complete(svc, req->ref, 0, 0, 0, 0);
        return 0;
    }
    if (fat_op_for_type((int32_t)req->opcode) == FAT_OP_NONE) {
        (void)wasmos_sys_chan_complete(svc, req->ref, WASMOS_ERR_FS_UNSUPPORTED, 0, 0, 0);
        return 0;
    }
    op = fat_op_alloc();
    if (!op) {
        g_chan_deferred = 1;
        return WASMOS_SYS_CHAN_DEFER;
    }
    rc = fat_chan_accept(op, req);
    if (rc != 0) {
        (void)wasmos_sys_chan_complete(svc, req->ref, rc, 0, 0, 0);
        fat_op_free(op);
        return 0;
    }
    fat_fifo_push(op);
    return 0;
}

static int32_t fat_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                           uint32_t context, void* user) {
    (void)svc;
    (void)user;
    return fsbt_on_open(&g_trust, chan, context);
}

static void fat_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                        uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    fsbt_on_drop(&g_trust, chan);
}

static const wasmos_sys_chan_service_ops_t k_chan_ops = {
    fat_on_open,
    fat_on_request,
    fat_on_drop,
};

/* Answer a BACKEND_INFO, IPC or channel; the trust rule has decided whether
 * its sender is the mount owner. On a channel the result is the mount name
 * followed by the source id, the reply words those of the IPC answer. */
static void fat_trust_answer(void* user, const fsbt_info_t* info, int from_holder) {
    (void)user;
    (void)from_holder;
    if (info->kind == FSBT_INFO_IPC) {
        fat_report_backend_info(info->msg.source, info->msg.request_id, info->msg.arg0);
        return;
    }
    uint8_t result[sizeof(g_mount_name) + BLOCK_DESCRIPTOR_ID_MAX];
    const uint32_t name_len = (uint32_t)g_mount_len;
    const uint32_t source_len = (uint32_t)strlen(g_source_id);
    memcpy(result, g_mount_name, name_len);
    memcpy(result + name_len, g_source_id, source_len);
    const uint32_t reply[4] = {FSMGR_BACKEND_BLOCK, FS_TYPE_FAT, name_len, source_len};
    (void)wasmos_sys_chan_complete(&g_svc, info->ref, 0, reply, result, name_len + source_len);
}

/* The holder's first BACKEND_INFO is answered: fs-manager has registered the
 * mount. */
static void fat_trust_ready(void* user) {
    (void)user;
    g_pulled = 1;
    fat_report_ready();
}

static const fsbt_ops_t k_trust_ops = {fat_trust_answer, fat_trust_ready};

/* One message from the service endpoint that is not a request: an offer to
 * the channel service, a hangup to it and to the trust rule. Returns 1 when
 * taken; neither is ever answered, and neither takes an op context. */
static int fat_on_kernel_message(const wasmos_ipc_message_t* m) {
    wasmos_sys_chan_msg_t cm;
    cm.type = (uint32_t)m->type;
    cm.source = (uint32_t)m->source;
    cm.arg0 = (uint32_t)m->arg0;
    cm.arg1 = (uint32_t)m->arg1;
    cm.arg2 = (uint32_t)m->arg2;
    cm.arg3 = (uint32_t)m->arg3;
    if (wasmos_sys_chan_service_on_message(&g_svc, &cm)) {
        return 1;
    }
    if (m->type == WASMOS_IPC_HANGUP) {
        fsbt_on_hangup(&g_trust, (uint32_t)m->arg0, (uint32_t)m->arg1);
        return 1;
    }
    return 0;
}

/* Driver entry point: create the endpoints, read the startup arguments, start
 * finding the disk's server, queue bring-up as the first op, and run the
 * reactor loop.
 *
 * Nothing here waits for an answer. The block server is found through the
 * `block` service CLASS, by the instance the `id=` this driver was spawned
 * with fingerprints to (fat_block_follow); until it registers, bring-up's
 * IDENTIFY is held by the block layer and the reactor serves whatever else
 * arrives -- a class event, the server's hangup, a shutdown request.
 *
 * The order bring-up keeps: IDENTIFY, then the mount, then the claim and the
 * registration, then the ready notification. So the driver never advertises or
 * claims a volume it has not identified and parsed. The `fs.vfs` resolution
 * starts before all of them, so the holder is being resolved by the time
 * fs-manager can know this backend; channels are served from the first turn,
 * since an offer is a message the kernel sends once.
 *
 * This returns only after an unmount. Every bring-up failure calls
 * fat_stall() rather than returning, so a failed mount leaves the process
 * parked instead of exiting -- there is no failure status on this path for a
 * caller to observe. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    int32_t reply_endpoint;
    int32_t follow_endpoint;
    int32_t sel;
    char mount_alias[32];
    int32_t mount_alias_len;
    fat_op_ctx_t* bringup;
    wasmos_sys_chan_limits_t limits;

    g_proc_endpoint = wasmos_startup_proc_endpoint();

    g_fs_endpoint = wasmos_ipc_create_endpoint();
    reply_endpoint = wasmos_ipc_create_endpoint();
    follow_endpoint = wasmos_ipc_create_endpoint();
    g_ctl_endpoint = wasmos_ipc_create_endpoint();
    if (g_fs_endpoint < 0 || reply_endpoint < 0 || follow_endpoint < 0 || g_ctl_endpoint < 0) {
        fat_log("endpoint create failed\n");
        fat_stall();
    }

    /* The class instance that names this disk: the fingerprint of the canonical
     * id whoever spawned this driver passed through from the backend's own
     * publish. `id=` is the ONLY device token this driver takes -- a second place
     * that spells a disk is a second place that can disagree with the publisher,
     * and a disagreement leaves this driver waiting forever on an instance nobody
     * holds. The backend and unit are read off the descriptor instead. */
    g_requested_instance = fat_parse_requested_instance();
    if (g_requested_instance == 0u) {
        fat_log("startup args missing id=; cannot resolve a block device\n");
        fat_stall();
    }
    /* Where this volume goes. The rule decided it and the device manager
     * delivered it; there is nothing to negotiate and nobody to ask. */
    if (fat_parse_requested_mount(mount_alias, sizeof(mount_alias)) != 0) {
        fat_log("startup args missing mount=; no mount point for this volume\n");
        fat_stall();
    }
    /* Named after the MOUNT, not the disk. Nothing looks a filesystem backend up
     * by name -- fs-manager finds them by CLASS -- but the kernel's panic dump
     * reads it, and it is the only copy of this mount's identity the kernel has;
     * see wasmos_svc_name_from_mount. The buffer is the registry's own capacity,
     * NUL included, so the name that registers is the name built here. */
    if (wasmos_svc_name_from_mount(g_service_name, sizeof(g_service_name), "fs.fat", mount_alias) ==
        0u) {
        fat_log("service name could not be built\n");
        fat_stall();
    }
    mount_alias_len = (int32_t)strlen(mount_alias);
    if (mount_alias_len <= 0 || mount_alias_len >= (int32_t)sizeof(g_mount_name)) {
        fat_log("mount alias size invalid\n");
        fat_stall();
    }
    str_copy(g_mount_name, sizeof(g_mount_name), mount_alias);
    g_mount_len = mount_alias_len;

    /* The layer starts with no server. Its subscription and enumeration are
     * answered on follow_endpoint, in the reactor; a layer that could send
     * neither can never learn of a server. */
    fat_block_configure(&g_blk, -1, reply_endpoint, g_requested_instance);
    if (fat_block_setup(&g_blk) != 0) {
        fat_log("block buffer missing\n");
        fat_stall();
    }
    if (fat_block_follow(&g_blk, g_proc_endpoint, follow_endpoint) != 0) {
        fat_log("block class discovery failed; the disk driver cannot be found\n");
        fat_stall();
    }
    fat_open_pool_init(&g_pool);

    fsbt_limits(&limits, FSBT_RESERVE_DEFAULT);
    if (wasmos_sys_chan_service_init(&g_svc, &limits, &k_chan_ops, 0) != 0) {
        fat_log("channel service init failed\n");
        fat_stall();
    }

    /* Reactor: select on the service endpoint, the block reply endpoint, the
     * endpoint `block` class events arrive on, the control endpoint and the
     * channel service's doorbell. */
    sel = wasmos_ipc_select_create();
    if (sel < 0 || wasmos_ipc_select_add(sel, g_fs_endpoint) != 0 ||
        wasmos_ipc_select_add(sel, reply_endpoint) != 0 ||
        wasmos_ipc_select_add(sel, follow_endpoint) != 0 ||
        wasmos_ipc_select_add(sel, g_ctl_endpoint) != 0 ||
        wasmos_ipc_select_add(sel, (int32_t)g_svc.doorbell) != 0) {
        fat_log("select setup failed\n");
        fat_stall();
    }

    fsbt_init(&g_trust, &k_trust_ops, 0, &g_svc, FSBT_RESERVE_DEFAULT);
    fsbt_hand_start(&g_trust, g_proc_endpoint, g_ctl_endpoint);

    /* Bring-up is the first op the reactor activates; every request that
     * arrives meanwhile queues behind it. It takes a context from the client
     * pool, which is empty here, and gives it back when it ends. */
    bringup = fat_op_alloc();
    bringup->op = FAT_OP_BRINGUP;
    fat_fifo_push(bringup);

    for (;;) {
        int32_t ready;
        /* Checked before the next op is activated, so nothing is started on
         * a volume whose unmount has been answered. Returning ends the process,
         * which is what releases its class instance and service name for
         * whatever mounts at the path next. */
        if (g_unmounted) {
            break;
        }
        fsbt_hand_turn(&g_trust);
        /* Take the doorbell and scan: records become queued ops, or stay in
         * their SQ while every op context is in use. */
        wasmos_sys_chan_service_poll(&g_svc);
        fat_activate_next();
        /* Again after activation: an unmount answered inside it must end the
         * process now, not after the next message wakes the wait below. */
        if (g_unmounted) {
            break;
        }
        /* Completions made outside the poll's scan: ops that ended on a block
         * answer or in the activation above. */
        wasmos_sys_chan_service_flush(&g_svc);
        /* A request held for a server that ended has a deadline
         * (fat_block_expire), so the wait is bounded while one is held and
         * checked after every wake: traffic on the service endpoint must not
         * keep a held op past its window. */
        if (fat_block_holding(&g_blk)) {
            int ok = 0;
            ready = wasmos_ipc_select_wait_timeout(sel, FAT_HOLD_POLL_MS);
            fat_settle_block(fat_block_expire(&g_blk, &ok), ok);
        } else {
            ready = wasmos_ipc_select_wait(sel);
        }
        if (ready < 0) {
            continue;
        }
        if (ready == reply_endpoint || ready == follow_endpoint) {
            int ok = 0;
            fat_op_ctx_t* o = ready == reply_endpoint ? fat_block_complete(&g_blk, &ok)
                                                      : fat_block_event(&g_blk, &ok);
            fat_settle_block(o, ok);
            continue;
        }
        if (ready == g_ctl_endpoint) {
            fat_on_control();
            continue;
        }
        if (ready == g_fs_endpoint) {
            int32_t type = -1;
            fat_op_ctx_t* op;
            wasmos_ipc_message_t m;
            if (wasmos_ipc_recv_message(g_fs_endpoint, &m) < 0) {
                continue;
            }
            if (fat_on_kernel_message(&m)) {
                continue;
            }
            type = m.type;
            if (type == FSMGR_IPC_BACKEND_INFO_REQ) {
                /* A pull may name the mount's owner (the trust rule), and
                 * nobody was told of this endpoint before the volume was
                 * advertised. One that arrives earlier is refused: there is
                 * no identified volume to describe, and its sender is not
                 * taken for the owner. */
                if (!g_advertised) {
                    (void)fat_send_reply(m.source,
                                         FS_IPC_ERROR,
                                         (uint32_t)m.request_id,
                                         WASMOS_ERR_FS_NOT_READY,
                                         0,
                                         0,
                                         0);
                    continue;
                }
                fsbt_info_t info;
                memset(&info, 0, sizeof(info));
                info.kind = FSBT_INFO_IPC;
                info.context = (uint32_t)wasmos_ipc_endpoint_owner(m.source);
                info.msg = m;
                (void)fsbt_backend_info(&g_trust, &info);
                continue;
            }
            if (type == WASMOS_IPC_SHUTDOWN_REQ) {
                fat_accept_shutdown(m.source, m.request_id, m.arg0);
                continue;
            }
            if (type == FS_IPC_READY_REQ) {
                (void)fat_send_reply(m.source, FS_IPC_RESP, (uint32_t)m.request_id, 0, 0, 0, 0);
                continue;
            }
            op = fat_op_alloc();
            if (!op) {
                (void)fat_send_reply(
                    m.source, FS_IPC_ERROR, (uint32_t)m.request_id, WASMOS_ERR_FS_BUSY, 0, 0, 0);
                continue;
            }
            op->type = type;
            op->op = fat_op_for_type(type);
            op->request_id = m.request_id;
            op->arg0 = m.arg0;
            op->arg1 = m.arg1;
            op->arg2 = m.arg2;
            op->arg3 = m.arg3;
            op->source = m.source;
            op->owner = wasmos_ipc_endpoint_owner(op->source);
            if (op->op == FAT_OP_READDIR) {
                /* READDIR carries a descriptor and the directory to list in
                 * the sender's buffer (arg0 = their size, arg2 = buffer id),
                 * and names the client's buffer the listing goes into
                 * (wasmos/fs_listing.h). Reading them here, before the op is
                 * queued, keeps the op steps free of buffer handling. An empty
                 * path would read as the mount root in fat_resolve_dir and list
                 * a directory the caller did not name, so it is refused. */
                uint32_t path_len = 0;
                int32_t rc = fs_listing_begin(&op->readdir.listing,
                                              op->arg2,
                                              op->arg0,
                                              op->owner,
                                              op->dir_name,
                                              (uint32_t)sizeof(op->dir_name),
                                              &path_len);
                if (rc == WASMOS_ERR_NONE && path_len == 0u) {
                    rc = WASMOS_ERR_FS_BAD_ARGS;
                }
                if (rc != WASMOS_ERR_NONE) {
                    /* Answered here rather than queued, and the op is given
                     * back: it never ran, and kept in use it would count
                     * against FAT_MAX_INFLIGHT forever. */
                    (void)fat_send_reply(op->source, FS_IPC_ERROR, op->request_id, rc, 0, 0, 0);
                    fat_op_free(op);
                    continue;
                }
            }
            fat_fifo_push(op);
        }
    }
    return 0;
}

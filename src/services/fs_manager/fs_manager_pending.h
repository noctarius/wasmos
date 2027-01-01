/* fs_manager_pending.h - the FS manager's table of requests in flight to backends
 *
 * fs-manager never waits for a backend. Every request it sends one is recorded
 * here, submitted on one of the backend's completion channels
 * (fs_manager_link.h), and the service returns to its loop; the submission's
 * callback completes or advances the record. A backend that holds a request
 * -- a filesystem waiting out a restart of its disk driver -- therefore holds
 * only that request, not the service: fs-manager keeps serving everyone else,
 * including the process manager's module reads that the restart itself
 * depends on (docs/architecture/18-filesystem-stack.md, "Deferred Replies").
 *
 * The table has no fixed size (docs/architecture/33-completion-ports.md,
 * "Plain IPC"): records come from the heap, and FSMGR_PENDING_PM_RESERVE of
 * them are set aside for the process manager, whose requests are never
 * answered WASMOS_NOMEM while the reserve lasts. An FS_IPC_* request sent as
 * plain IPC by any other process is refused at intake and gets no record
 * (fsmgr_pending_ipc_admit).
 *
 * Split out of fs_manager.c, which cannot be linked without IPC and transfer-
 * buffer stubs, so the table's bookkeeping is testable on its own.
 * tests/unit/test_fs_manager_pending.c links this translation unit alone.
 */
#ifndef WASMOS_FS_MANAGER_PENDING_H
#define WASMOS_FS_MANAGER_PENDING_H

#include <stdint.h>

#include "fs_manager_dispatch.h"
#include "fs_manager_sink.h"
#include "fs_manager_types.h"

/* Records set aside for the process manager: IPC_QUEUE_DEPTH (32) places on
 * each of its two reply endpoints to fs-manager (doc 33, "The Process
 * Manager"). */
#define FSMGR_PENDING_PM_RESERVE 64u
/* Stream READs (READs on sysfs descriptors) one context holds at fs-manager
 * before the next is answered WASMOS_ERR_FS_STREAM_LIMIT. */
#define FSMGR_CLIENT_STREAM_READS 16u
/* Resolving STATs of MOUNT and UNMOUNT one context other than the process
 * manager holds at fs-manager before its next MOUNT or UNMOUNT is answered
 * WASMOS_ERR_FS_MOUNT_PENDING (doc 33, "Plain IPC"). Per context, so one
 * process's lookups never refuse another's (the device manager's boot
 * mounts). */
#define FSMGR_CLIENT_RESOLVES 1u
/* fs-manager's deadline on a request of the process manager's, counted from
 * the turn fs-manager takes it and covering every backend step of it (doc 33,
 * "The Process Manager"). Equal to the process manager's own step deadline
 * (PM_FS_REPLY_TIMEOUT_MS), so it fails no step that succeeds within it, and
 * below WASMOS_BLOCK_HOLD_MS (30 s). Its purpose is the answer that frees the
 * process manager's place on its reply endpoint. */
#define FSMGR_PM_REQUEST_TIMEOUT_MS 15000u

/* What a record counts against at intake (fsmgr_pending_admit).
 *
 * FSMGR_COUNT_NONE counts nothing here: the process manager's records and
 * fs-manager's own; a channel client's records other than stream READs, which
 * its channel paces (doc 33, "Taking requests"); and an UNMOUNT's own record
 * (fsmgr_unmount_begin), at most one per mount.
 * FSMGR_COUNT_STREAM is a channel client's stream READ
 * (FSMGR_CLIENT_STREAM_READS per context); FSMGR_COUNT_RESOLVE a MOUNT's or
 * UNMOUNT's resolving STAT from a process other than the process manager
 * (FSMGR_CLIENT_RESOLVES per context). */
typedef enum {
    FSMGR_COUNT_NONE = 0,
    FSMGR_COUNT_STREAM = 1,
    FSMGR_COUNT_RESOLVE = 2,
} fsmgr_count_t;

/* What a record is waiting for, and so what its submission's end completes. */
typedef enum {
    /* A client request relayed as it came: the reply goes back to the client.
     * An OPEN's reply allocates the client fd, a CLOSE's releases it. */
    FSMGR_STEP_FORWARD = 1,
    /* READ_PATH is an open, a read and a close; the record carries the backend
     * fd and the outcome from one step to the next. */
    FSMGR_STEP_READ_PATH_OPEN,
    FSMGR_STEP_READ_PATH_READ,
    FSMGR_STEP_READ_PATH_CLOSE,
    /* READDIR of the client's working directory. */
    FSMGR_STEP_READDIR,
    /* The STAT that validates a CHDIR target; the target is committed on its
     * reply. */
    FSMGR_STEP_CHDIR_STAT,
    /* The STAT a READLINK resolves its path with; the redirect for the final
     * component carries the answer. */
    FSMGR_STEP_READLINK,
    /* The ancestors of a mount, made one at a time before the mount is
     * published (or after another registration). Nobody is answered. */
    FSMGR_STEP_MKDIR,
    /* The quiesce of a backend being unmounted. */
    FSMGR_STEP_UNMOUNT,
    /* The STAT, following every link, that resolves a MOUNT's path before the
     * mount is placed; a missing path resolves to the path reached so far. */
    FSMGR_STEP_MOUNT_RESOLVE,
    /* The same STAT for an UNMOUNT whose path, as written, is no mount. */
    FSMGR_STEP_UNMOUNT_RESOLVE,
    /* The STATs, not following the final component, that resolve a RENAME's
     * source and then its destination, so its mounts are compared as the
     * paths resolve; the RENAME itself is a FORWARD once both are resolved. */
    FSMGR_STEP_RENAME_SOURCE,
    FSMGR_STEP_RENAME_DEST,
} fsmgr_step_t;

struct fsmgr_sub;

typedef struct fsmgr_pending {
    struct fsmgr_pending* next; /* the table's list of records in flight */
    uint8_t in_use;
    uint8_t step;         /* fsmgr_step_t */
    uint8_t from_reserve; /* one of the process manager's reserved records */
    uint8_t count;        /* fsmgr_count_t */
    uint8_t chan_kind;    /* fsmgr_link_kind_t the record's requests ride */
    /* An abort or a step deadline cancelled the outstanding submission: its
     * CANCELLED callback ends the record with `abort_code`. */
    uint8_t aborting;
    /* UNMOUNT: the quiesce has been submitted. */
    uint8_t quiesce_sent;
    /* A request of the process manager's, carrying `deadline_ms`. */
    uint8_t pm;
    /* The client was answered WASMOS_TIMEOUT at the deadline
     * (fsmgr_pending_answered): the record waits only for its submission's
     * callback, which changes no client state (one exception: a late OPEN's
     * backend fd is closed again). */
    uint8_t answered;
    /* pm: fsmgr_now_ms() at which the record is answered WASMOS_TIMEOUT. */
    uint32_t deadline_ms;
    int32_t abort_code;
    /* The submission outstanding to the backend, or NULL between steps. The
     * record ends only in that submission's callback while it is set. */
    struct fsmgr_sub* sub;
    int32_t backend;
    /* Where the record's answer goes (fs_manager_sink.h): NONE for a request
     * fs-manager made of its own accord, orphaned once the client ended while
     * it was in flight (fsmgr_pending_orphan_client,
     * fsmgr_pending_orphan_context). */
    fsmgr_reply_sink_t sink;
    /* The client's context, which its state is keyed by; -1 for fs-manager's
     * own records and once the client ended. */
    int32_t context;
    /* A request taken off a client's channel: the channel, which outlives
     * the record (its handle keeps it), and how fs_manager_dispatch.h counted
     * it against `chan_context`, ended when the record is freed. */
    uint8_t from_chan;
    fsmgr_dispatch_req_t dispatch;
    int32_t chan_context;
    wasmos_sys_chan_svc_chan_t* svc_chan;
    /* A channel request's result target at the client (wasmos_sys_chan_req_t):
     * its kind (WASMOS_CHAN_RESULT_*), its offset and its capacity, the
     * declared result_max. client_buffer and client_grant hold the buffer
     * and fs-manager's borrow of it for a SLICE or ATTACHED target. */
    uint8_t target_kind;
    uint32_t target_offset;
    uint32_t result_max;
    int32_t type;      /* FORWARD: the request type relayed */
    int32_t client_fd; /* FORWARD of an fd op: the client's fd */
    /* The client's buffer: CHDIR's and READLINK's answer, READ_PATH's and
     * READDIR's and an fd READ's result target, a WRITE's data. */
    int32_t client_buffer;
    /* READ_PATH: the backend fd once opened; FORWARD of an fd op: the
     * backend fd it names (fsmgr_pm_time_out closes it for a CLOSE whose
     * deadline passed). */
    int32_t fd;
    int32_t read_cap; /* READ_PATH: bytes the read may return */
    /* READ_PATH: bytes read once the read succeeded, or the packed code the
     * client is answered with after the close. */
    int32_t result;
    /* A PATH REQUEST (pending_send_path in fs_manager.c): the request type sent
     * to the backend, and its arg1 for an OPEN (the O_* flags) or a STAT
     * (FS_PATH_NOFOLLOW). req_type is 0 for a record that carries none. */
    int32_t req_type;
    int32_t req_flags;
    /* Bytes of `path` (and `path2`) that the mount it routed to accounts for: 0
     * for the root mount, else the mount path's length. A redirect's consumed
     * count starts where they end. */
    int32_t mount_consumed;
    int32_t mount_consumed2;
    /* Symbolic links followed so far for this request. */
    int32_t hops;
    /* fs-manager's borrow of client_buffer: the grant the client lent it,
     * named as the backend request's upstream_borrow (fs_manager_link.h); -1
     * when there is none. fs-manager is its borrower and never unborrows it. */
    int32_t client_grant;
    /* MKDIR: the length of the ancestor of `path2` (the mount) the outstanding
     * step makes, and the backend whose mount is published once the last one
     * is answered (-1: nothing to publish). */
    int32_t mkdir_upto;
    int32_t publish_ep;
    /* The canonical absolute VFS path the request names, rewritten on each
     * symbolic-link hop, so on completion it is the path actually reached: a
     * CHDIR commits it, an OPEN records it with its fd. */
    char path[FSMGR_PATH_MAX];
    /* RENAME: the destination, routed like `path` (while it is resolved,
     * FSMGR_STEP_RENAME_DEST, the two are swapped and this holds the source).
     * SYMLINK: the link's target,
     * verbatim, never routed. MOUNT_RESOLVE: the volume's block id, empty for
     * a type without a device. */
    char path2[FSMGR_PATH_MAX];
    /* MOUNT_RESOLVE: the filesystem type placed, an index into fs-manager's
     * type table. */
    int32_t fstype;
    /* MOUNT_RESOLVE: the descriptor asked for a read-only mount (`ro=1`). */
    uint8_t read_only;
} fsmgr_pending_t;

/* Who a request is, for the records it takes: whether it is the process
 * manager's (`pm`), what its records count against at intake (`count`,
 * fsmgr_count_t), the backend channel its steps ride (`kind`,
 * fsmgr_link_kind_t), and, for the process manager's, the fsmgr_now_ms() at
 * which its records are answered WASMOS_TIMEOUT (`deadline_ms`, counted from
 * the turn fs-manager takes the request). */
typedef struct {
    uint8_t pm;
    uint8_t count;
    uint8_t kind;
    uint32_t deadline_ms;
} fsmgr_req_ident_t;

typedef struct {
    fsmgr_pending_t* live;    /* records in flight */
    fsmgr_pending_t* reserve; /* free reserved records */
    uint32_t reserve_free;
    uint32_t count;
    /* The request fs-manager is serving in this turn (fsmgr_pending_serve):
     * the identity fsmgr_pending_claim gives a record. A completion runs
     * outside its request's turn and claims through fsmgr_pending_follow. */
    fsmgr_req_ident_t serving;
} fsmgr_pending_table_t;

/* Memory for one record, or NULL when the heap is exhausted; and its return.
 * Provided by the linking unit: malloc and free in the service
 * (fs_manager.c), and a malloc that can be told to fail in the host test. */
void* fsmgr_pending_mem_alloc(uint32_t size);
void fsmgr_pending_mem_free(void* p);

/* Set the table up empty and set the process manager's reserve aside. Returns
 * the reserved records obtained (FSMGR_PENDING_PM_RESERVE unless the heap ran
 * out). */
uint32_t fsmgr_pending_init(fsmgr_pending_table_t* table);

/* Whether a request that arrived as plain IPC on fs-manager's service
 * endpoint is served (doc 33, "Plain IPC"): 0, or WASMOS_ERR_FS_NOT_AUTHORIZED
 * for an FS_IPC_* request (an opcode of the fs request range, 0x400 to 0x41F)
 * whose sender is not the process manager. `from_process_manager` is
 * fsmgr_link_is_process_manager's answer for the source endpoint's owner,
 * never anything the request names. Every other client sends FS_IPC_* on a
 * completion channel; fs-manager's own protocol (FSMGR_IPC_*) and every
 * other type are served as plain IPC from anyone. */
int32_t fsmgr_pending_ipc_admit(int32_t type, int from_process_manager);

/* Whether a request of `context` that counts as `count` may be taken: 0, or
 * WASMOS_ERR_FS_STREAM_LIMIT once `context` has FSMGR_CLIENT_STREAM_READS
 * stream READs in flight, or WASMOS_ERR_FS_MOUNT_PENDING once it has
 * FSMGR_CLIENT_RESOLVES resolving STATs in flight. A FSMGR_COUNT_NONE
 * request is always taken. */
int32_t fsmgr_pending_admit(const fsmgr_pending_table_t* table, int32_t context,
                            fsmgr_count_t count);

/* Claim a record for `step` at `backend`, with no client and no submission.
 * `pm` takes a reserved record first and the heap after; any other record
 * comes from the heap. Returns NULL when no memory is left. */
fsmgr_pending_t* fsmgr_pending_alloc(fsmgr_pending_table_t* table, fsmgr_step_t step,
                                     int32_t backend, int pm);

/* Name the request fs-manager takes next, at intake: the records
 * fsmgr_pending_claim gives it carry `ident`. */
void fsmgr_pending_serve(fsmgr_pending_table_t* table, const fsmgr_req_ident_t* ident);

/* Claim a record for `step` at `backend` for the request being served
 * (fsmgr_pending_serve), keyed by `context`: its PM flag, deadline, count
 * and channel kind are the request's, and the process manager's takes a
 * reserved record first. `held` is a record already allocated for the
 * request (a channel request's, fsmgr_chan_on_request) and is the one
 * returned; NULL allocates. Returns NULL when no memory is left. Admission
 * (fsmgr_pending_admit) is the caller's. */
fsmgr_pending_t* fsmgr_pending_claim(fsmgr_pending_table_t* table, fsmgr_step_t step,
                                     int32_t backend, int32_t context, fsmgr_pending_t* held);

/* Claim the record a request continues with at `backend` for `step` once
 * its record `from` completed (an UNMOUNT's quiesce after its resolving
 * STAT), counting as `count`. The request is `from`'s, never the one being
 * served: this runs from `from`'s completion, outside that request's turn.
 * So the record takes `from`'s PM flag, deadline (counted from the turn the
 * request was taken), channel kind and context, draws on the process
 * manager's reserve only for the process manager's request, and takes
 * `from`'s sink over (`from` holds none afterwards). The caller ends `from`.
 * Returns NULL when no memory is left, with `from` unchanged. */
fsmgr_pending_t* fsmgr_pending_follow(fsmgr_pending_table_t* table, fsmgr_pending_t* from,
                                      fsmgr_step_t step, int32_t backend, fsmgr_count_t count);

/* The first record at `backend` with no submission outstanding (between
 * steps), or NULL. A caller failing every such record of a backend that ended
 * frees each one it is handed before asking again. */
fsmgr_pending_t* fsmgr_pending_next_idle_for_backend(fsmgr_pending_table_t* table, int32_t backend);

/* The client endpoint `endpoint` ended: its records stay in flight, since their
 * submissions still end and what they name is still reborrowed, but nobody is
 * answered and no client state is touched when they complete. Marks every
 * record whose IPC sink names `endpoint`. Returns the number of records
 * affected. */
uint32_t fsmgr_pending_orphan_client(fsmgr_pending_table_t* table, int32_t endpoint);

/* The client context `context` ended (a context-watch hangup): MARK every
 * record whose sink names that context orphaned, completing nothing. Each
 * still ends once, in its submission's callback or where it is aborted; a
 * channel sink's completion then finds its channel dropped and writes nothing.
 * Returns the number of records affected. */
uint32_t fsmgr_pending_orphan_context(fsmgr_pending_table_t* table, int32_t context);

/* The first record of the process manager's, not yet answered, whose deadline
 * is at or before `now_ms` (wrapping millisecond clock), or NULL. A caller
 * answers each one it is handed (fsmgr_pending_answered) before asking
 * again. */
fsmgr_pending_t* fsmgr_pending_next_overdue(fsmgr_pending_table_t* table, uint32_t now_ms);

/* The earliest deadline among the process manager's records not yet answered,
 * in *out_ms. Returns 1, or 0 when there is none. */
int fsmgr_pending_next_deadline(const fsmgr_pending_table_t* table, uint32_t now_ms,
                                uint32_t* out_ms);

/* Mark `entry` answered and take it out of the process manager's reserve: a
 * reserved record is replaced in the reserve by one from the heap and goes to
 * the heap when it is freed, so records held by a backend that never answers
 * do not use up the reserve. A heap that has nothing to give leaves the
 * record in the reserve. */
void fsmgr_pending_answered(fsmgr_pending_table_t* table, fsmgr_pending_t* entry);

/* Records in flight. */
uint32_t fsmgr_pending_count(const fsmgr_pending_table_t* table);

/* Return `entry` to the table: a reserved record to the reserve, any other to
 * the heap. The caller has ended its submission; the table touches no channel
 * or grant. A heap record is freed exactly once (its memory is gone after the
 * call); freeing a reserved record that is already back in the reserve is a
 * no-op. */
void fsmgr_pending_free(fsmgr_pending_table_t* table, fsmgr_pending_t* entry);

#endif

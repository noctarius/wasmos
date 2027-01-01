/* fs_manager.c - VFS multiplexer service ("fs.vfs"): routes file operations to
 * the FS backend drivers (fs-fat, fs-init, ...) by mount-name prefix, with
 * per-context client state tracked in a growable table of fixed-size chunks
 * (fs_manager_clients.h) allocated with libc malloc. Backends are found by
 * subscribing to the FSMGR_BACKEND_CLASS service class; fs-manager reaches
 * each one only over completion channels it opens at the backend's first
 * sighting (fs_manager_link.h; docs/architecture/33-completion-ports.md, "The
 * backend link"), so the set is rebuilt on (re)start. */
#include "wasmos/args.h"
#include <stdint.h>
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "sys/stat.h" /* S_IFMT / S_IFDIR, for validating a chdir target */
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"
#include "fs_manager_types.h"
#include "fs_manager_path.h"
#include "fs_manager_backends.h"
#include "fs_manager_clients.h"
#include "fs_manager_link.h"
#include "fs_manager_budget.h"
#include "fs_manager_dispatch.h"
#include "fs_manager_pending.h"
#include "fs_manager_read_path.h"
#include "fs_manager_sink.h"
#include "fs_manager_units.h"
#include "fs_manager_sysfs.h"

/* Retries a reply to the process manager gets while its endpoint stays full
 * (reply_to_client). Every other client's reply is one send. */
#define FSMGR_REPLY_SEND_RETRIES 8192
/* Messages taken per receive host call. A batch that comes back short means the
 * queue is empty, so a drain ends without a receive that finds nothing. */
#define FSMGR_RECV_BATCH 8
/* The main loop's `ready` when the park named no endpoint: take from every one,
 * or from none. Endpoint ids are non-negative. */
#define FSMGR_READY_ANY (-1)
#define FSMGR_READY_NONE (-2)
/* How soon the main loop turns again while a discovery request to the process
 * manager is owed because its endpoint was full: nothing else wakes it. */
#define FSMGR_DISCOVERY_RETRY_MS 20

/* Symbolic links one request may follow before it fails with
 * WASMOS_ERR_FS_SYMLINK_LOOP: Linux's MAXSYMLINKS. A cycle reaches it, and a
 * chain that long is not meant. */
#define FSMGR_SYMLINK_HOPS 40

/* Scratch for one request at a time. The service handles one message at a time
 * and never yields mid-handler, so a static buffer is never shared by two live
 * uses. Every FSMGR_PATH_MAX-sized path -- these, and the function-local ones,
 * which are static for the same reason -- stays off the shadow stack, which is
 * the 4 KiB link default (linker.metadata sets none); a path array there
 * overflows it, and the overflow traps as "Could not extend linear memory". */
static char g_req_path[FSMGR_PATH_MAX];
static char g_req_path2[FSMGR_PATH_MAX];
static char g_join[FSMGR_PATH_MAX];
static char g_tail[FSMGR_PATH_MAX];
static char g_tail2[FSMGR_PATH_MAX];
static char g_target[FSMGR_PATH_MAX];
/* One backend request's payload, up to the backend channels' max_request
 * (FSMGR_LINK_MAX_REQUEST): a path record, a wasmos_fs_path_req_t and two
 * paths, or a WRITE whose bytes ride the record (doc 33, "Request
 * payloads"). */
static uint8_t g_payload[FSMGR_LINK_MAX_REQUEST];
/* A client's INLINE result is inline on the backend hop too, on every
 * channel kind (doc 33, "Params"). */
_Static_assert(FSMGR_CHAN_LIMIT_INLINE_BYTES <= FSMGR_LINK_STREAM_INLINE,
               "a client's inline result fits a stream channel's inline bytes");
_Static_assert(sizeof(wasmos_fs_path_req_t) + 2u * FSMGR_PATH_MAX <= FSMGR_LINK_MAX_REQUEST,
               "a path record fits the payload scratch");
/* A client's WRITE whose bytes ride its record is copied, under the same
 * wasmos_fs_write_req_t header, into g_payload: the client hop's max_request
 * must never exceed the scratch. */
_Static_assert(FSMGR_CHAN_LIMIT_MAX_REQUEST <= sizeof(g_payload),
               "a client WRITE carried in its record fits the payload scratch");

static int32_t g_proc_endpoint = -1;
/* The context owning g_proc_endpoint: a request whose source endpoint this
 * context owns is the process manager's (fsmgr_link_is_process_manager). */
static int32_t g_proc_owner = -1;
static int32_t g_fs_endpoint = -1;
/* Where the process manager answers the class subscription and lookup, and
 * where every backend's end arrives as a WASMOS_IPC_HANGUP (the channel
 * library's peer await). No backend answers here: answers return in the
 * channels' CQs (fsmgr_reply_drain). */
static int32_t g_reply_endpoint = -1;
/* g_fs_endpoint, g_reply_endpoint, the sysfs owner endpoint, the channel
 * client's doorbell and the channel service's, so the main loop parks on all
 * of them. Required: a
 * service that cannot wait for a backend's answer alongside its clients'
 * requests cannot defer, so fs-manager parks for good when the set cannot be
 * created. */
static int32_t g_main_select = -1;
/* Requests in flight to backends (fs_manager_pending.h). */
static fsmgr_pending_table_t g_pending;
/* The channel client core every backend channel belongs to, and the links
 * (fs_manager_link.h). */
static wasmos_sys_chan_client_t g_cl;
static fsmgr_links_t g_links;
static fs_backend_t g_backends[FS_BACKEND_CAP];
/* The mount_id the next backend to take a slot is given. */
static uint32_t g_next_mount_id = 0;

static fs_client_table_t g_clients;

/* The request fsmgr_handle_request is serving -- whether it is the process
 * manager's, what its record counts against, and the channel it rides -- is
 * g_pending.serving (fsmgr_pending_serve).
 *
 * The channel request fsmgr_chan_on_request is serving, or NULL for a
 * plain-IPC one, and the record it allocated for it before decoding it: a
 * channel request whose record cannot be had is deferred, never answered
 * WASMOS_NOMEM (docs/architecture/33-completion-ports.md, "Taking requests"),
 * so pending_for_client takes this one rather than allocating. */
static const wasmos_sys_chan_req_t* g_req_chan;
static fsmgr_pending_t* g_req_entry;

/* fs-manager's channel service: the channels clients open to fs.vfs
 * (doc 33, "How fs-manager serves channels"), the budget for the windows
 * they map (fs_manager_budget.h), and the pacing of their records
 * (fs_manager_dispatch.h). */
static wasmos_sys_chan_service_t g_svc;
static fsmgr_budget_t g_budget;
static fsmgr_dispatch_t g_dispatch;

/* The client table's memory comes from libc's heap, which owns linear memory
 * from __heap_base and which every library linked here (list_t among them)
 * allocates from too; it grows linear memory with memory.grow up to the
 * module's max_memory (linker.metadata). */
void* fsmgr_clients_alloc_chunk(uint32_t size) {
    return malloc(size);
}

/* Request records come from the same heap. */
void* fsmgr_pending_mem_alloc(uint32_t size) {
    return malloc(size);
}

void fsmgr_pending_mem_free(void* p) {
    free(p);
}

/* Per-context pacing state too. */
void* fsmgr_dispatch_mem_alloc(uint32_t size) {
    return malloc(size);
}

void fsmgr_dispatch_mem_free(void* p) {
    free(p);
}

static void log_msg(const char* s) {
    if (!s)
        return;
    (void)printf("%s", s);
}

/* Find or create per-context state for context_id. Returns NULL only if the
 * heap is exhausted. */
static fs_client_state_t* client_state(int32_t context_id) {
    return fsmgr_client_get(&g_clients, context_id);
}

static int fsmgr_is_fd_op_type(int32_t type) {
    return type == FS_IPC_READ_REQ || type == FS_IPC_WRITE_REQ || type == FS_IPC_CLOSE_REQ ||
           type == FS_IPC_SEEK_REQ;
}

/* Whether `endpoint` serves sysfs. Every READ on a sysfs descriptor is a
 * stream READ, which may wait without end (docs/architecture/33-completion-
 * ports.md, "Streams are classified by backend"). */
static int fsmgr_backend_is_sysfs(int32_t endpoint) {
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (g_backends[i].in_use && g_backends[i].endpoint == endpoint &&
            g_backends[i].fs_type == FS_TYPE_SYSFS) {
            return 1;
        }
    }
    return 0;
}

/* Register or update a backend at endpoint.  The caller sets the mount name from
 * what the backend reported; none is assigned here, because nothing on this side
 * knows where a backend belongs and a default could only be a guess.  `slot` is
 * the per-kind ordinal, kept for diagnostics.  Idempotent for an endpoint that is
 * already registered.  Returns NULL when all FS_BACKEND_CAP slots are taken. */
static fs_backend_t* backend_register(uint8_t kind, int32_t endpoint) {
    fs_backend_t* slot = 0;
    uint8_t kind_slot = 0;
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (g_backends[i].in_use && g_backends[i].endpoint == endpoint) {
            slot = &g_backends[i];
            break;
        }
        if (g_backends[i].in_use && g_backends[i].kind == kind && g_backends[i].slot >= kind_slot) {
            kind_slot = (uint8_t)(g_backends[i].slot + 1u);
        }
    }
    if (!slot) {
        for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
            if (!g_backends[i].in_use) {
                slot = &g_backends[i];
                slot->in_use = 1;
                slot->slot = kind_slot;
                slot->mount_id = g_next_mount_id++;
                break;
            }
        }
    }
    if (!slot) {
        return 0;
    }
    slot->kind = kind;
    slot->endpoint = endpoint;
    slot->source_id[0] = '\0';
    return slot;
}

/* Reply to a client with ONE message: every request is answered with one --
 * a listing goes into the client's buffer, not out as a message per entry --
 * so this service never fills a client's endpoint by itself.
 *
 * A reply to any process but the process manager is one send (doc 33,
 * "Deadlock freedom on the channel path"): one that finds the client's
 * endpoint full is lost, and fs-manager's time is never spent waiting for a
 * client to drain. Every client of fs-manager's own protocol receives the
 * answers on an endpoint of its own (the mount and umount utilities, lsof,
 * the device manager, the partition manager's and appreg's fs-manager reply
 * endpoints, kernel init). Such an endpoint is not private: any context may
 * send to any message endpoint, and endpoint ids are small numbers (doc 09),
 * so what reaches it is the answers to its owner's requests plus whatever
 * other processes send there. A client that drains has room unless another
 * process keeps its endpoint full, and loses the answer then; the partition
 * manager's mount check and appreg's mount wait bound that with a deadline
 * of their own (doc 33). One that does not drain loses only its own answers.
 *
 * A reply to the process manager, recognised by the owner of the endpoint
 * it goes to (fsmgr_link_is_process_manager), is retried while that
 * endpoint is full, with a yield between tries, up to
 * FSMGR_REPLY_SEND_RETRIES. The process manager never has more requests
 * outstanding than its endpoints hold, but a queued hangup can take the slot
 * an answer needs until its next drain (doc 33, "The Process Manager").
 *
 * TODO(#1087): a yield hands a lower priority the CPU only on the scheduler's
 * anti-starvation picks (doc 07), and the retry is bounded: a reply to the
 * process manager whose endpoint stays full past the retries is lost. A
 * guest service has no reserved reply (docs/architecture/09-process-and-ipc.md,
 * "Reserved Replies"), which is what the kernel-resident process manager
 * answers its own clients with.
 *
 * Returns 0 on success, or the send's status (WASMOS_FULL when the client's
 * endpoint is full, after the retries for the process manager). */
static int32_t reply_to_client(int32_t source, int32_t type, int32_t request_id, int32_t a0,
                               int32_t a1, int32_t a2, int32_t a3) {
    const int32_t rc = wasmos_ipc_send(source, g_fs_endpoint, type, request_id, a0, a1, a2, a3);
    if (rc != WASMOS_FULL ||
        !fsmgr_link_is_process_manager(wasmos_ipc_endpoint_owner(source), g_proc_owner)) {
        return rc;
    }
    return wasmos_sys_ipc_send_retry(
        source, g_fs_endpoint, type, request_id, a0, a1, a2, a3, FSMGR_REPLY_SEND_RETRIES);
}

/* The client context `context` lent fs-manager `buffer_id` with at least
 * `rights` (xfer_buffer_lent_by). fs-manager holds grants from every client, so
 * its own access to a buffer does not say whose it is: a request that names a
 * buffer but no grant passes this before fs-manager reads or writes the buffer,
 * and is answered WASMOS_ERR_FS_NOT_LENT when it fails. A request that also
 * names a grant passes client_grant_ok instead. */
static int client_lent(int32_t context, int32_t buffer_id, int32_t rights) {
    return context > 0 && buffer_id > 0 &&
           wasmos_xfer_buffer_lent_by(buffer_id, context, rights) == 0;
}

/* FSMGR_IPC_QUERY_MOUNTS_REQ: the mount table, written at offset 0 of
 * `buffer_id`, which the requesting context `context` lent WRITE. Returns
 * WASMOS_ERR_NONE with the listing's length in *out_len, or the packed reason
 * it could not be written. Sends nothing: the caller answers once, with the
 * listing or the reason. */
static wasmos_error_code_t fsmgr_write_mounts(int32_t context, int32_t buffer_id,
                                              int32_t* out_len) {
    /* Sized for every mount a default boot carries plus the runtime ones, each
     * now also naming its device. The loop stops appending when the next line
     * would not fit, so a buffer that is too small silently drops the mounts at
     * the end -- the ones a reader is most likely to have just created. */
    char mounts[768];
    uint32_t pos = 0;
    str_copy(mounts, sizeof(mounts), "mounts:\n");
    pos = (uint32_t)strlen(mounts);
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        const char* kind = "fs";
        int n = 0;
        if (!g_backends[i].in_use) {
            continue;
        }
        kind = fsmgr_backend_fs_name(&g_backends[i]);
        n = snprintf(
            mounts + pos, sizeof(mounts) - pos, "%s -> %s", g_backends[i].mount_path, kind);
        /* The device the filesystem sits on, when it has one. Named by canonical
         * id because that is the same string `blkinfo` prints and `mount -t` and
         * `fsck.wfs` take, so a reader can carry it between them without
         * translating. A memory-backed filesystem prints nothing here rather than
         * a placeholder: it is not that its device is unknown, it is that there
         * is none. */
        if (n > 0 && (uint32_t)n < sizeof(mounts) - pos && g_backends[i].source_id[0] != '\0') {
            int m = snprintf(mounts + pos + (uint32_t)n,
                             sizeof(mounts) - (pos + (uint32_t)n),
                             " on %s",
                             g_backends[i].source_id);
            if (m > 0) {
                n += m;
            }
        }
        if (n > 0 && pos + (uint32_t)n + 1u < sizeof(mounts)) {
            mounts[pos + (uint32_t)n] = '\n';
            mounts[pos + (uint32_t)n + 1u] = '\0';
            n += 1;
        }
        if (n <= 0) {
            continue;
        }
        pos += (uint32_t)n;
        if (pos + 1u >= sizeof(mounts)) {
            break;
        }
    }
    if (buffer_id <= 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (!client_lent(context, buffer_id, WASMOS_BUFFER_GRANT_WRITE)) {
        return WASMOS_ERR_FS_NOT_LENT;
    }
    if (wasmos_sys_buffer_write(buffer_id, mounts, (int32_t)pos, 0) != 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    *out_len = (int32_t)pos;
    return WASMOS_ERR_NONE;
}

/* `reason` is a packed WASMOS_ERR_FS_* code, or a code relayed unchanged from a
 * backend reply. */
static void send_fs_error(int32_t source, int32_t request_id, wasmos_error_code_t reason) {
    /* Sent as every reply is (reply_to_client): once to a client, retried
     * only to the process manager. */
    (void)reply_to_client(source, FS_IPC_ERROR, request_id, reason, 0, 0, 0);
}

/* How a reply sink (fs_manager_sink.h) reaches a plain-IPC client --
 * reply_to_client -- and a channel client: a completion on fs-manager's
 * service. */
static int32_t sink_send(void* user, int32_t endpoint, int32_t type, int32_t request_id, int32_t a0,
                         int32_t a1, int32_t a2, int32_t a3) {
    (void)user;
    return reply_to_client(endpoint, type, request_id, a0, a1, a2, a3);
}

static int32_t sink_complete(void* user, wasmos_sys_chan_req_ref_t ref, int32_t status,
                             const uint32_t reply[4], const void* result, uint32_t length) {
    (void)user;
    return wasmos_sys_chan_complete(&g_svc, ref, status, reply, result, length);
}

static int32_t sink_handle_live(void* user, wasmos_sys_chan_req_ref_t ref) {
    (void)user;
    return wasmos_sys_chan_req_live(&g_svc, ref);
}

static const fsmgr_sink_ops_t g_sink_ops = {sink_send, sink_complete, sink_handle_live, 0};

/* Refuse the request `sink` names with the packed `code`. Returns as
 * fsmgr_sink_error. */
static int32_t sink_error(fsmgr_reply_sink_t* sink, wasmos_error_code_t code) {
    return fsmgr_sink_error(&g_sink_ops, sink, (int32_t)code);
}

/* Answer the request `sink` names with `type` and the reply words a0..a3. On
 * a channel the result is `length` bytes of `result`, or, with `result`
 * NULL, the `length` bytes a backend placed in the request's target (an
 * INLINE request reports what fsmgr_result_inline wrote). Returns as
 * fsmgr_sink_ok. */
static int32_t sink_reply(fsmgr_reply_sink_t* sink, int32_t type, int32_t a0, int32_t a1,
                          int32_t a2, int32_t a3, const void* result, uint32_t length) {
    const uint32_t words[4] = {(uint32_t)a0, (uint32_t)a1, (uint32_t)a2, (uint32_t)a3};
    return fsmgr_sink_ok(&g_sink_ops, sink, type, words, result, length);
}

/* Whether an answer to `sink` would reach anyone (fsmgr_sink_live). */
static int sink_live(const fsmgr_reply_sink_t* sink) {
    return fsmgr_sink_live(&g_sink_ops, sink);
}

/* The endpoint a plain-IPC sink answers, or -1 when it answers nobody. */
static int32_t sink_ipc_endpoint(const fsmgr_reply_sink_t* sink) {
    return sink->kind == FSMGR_SINK_IPC && !sink->orphaned ? sink->endpoint : -1;
}

/* Take the record's sink to answer it: the record holds none afterwards, so
 * pending_end does not answer it a second time. */
static fsmgr_reply_sink_t pending_take_sink(fsmgr_pending_t* entry) {
    fsmgr_reply_sink_t sink = entry->sink;
    entry->sink = fsmgr_sink_none();
    return sink;
}

/* End a record and free it. A record with a submission outstanding ends only
 * in that submission's callback (pending_on_done), so this runs from there or
 * where no submission is outstanding. The library undoes the reborrow of a
 * client's buffer before the callback runs, so a client answered after this
 * finds no grant of fs-manager's beneath its buffer.
 *
 * A channel request's handle is completed exactly once: by its answer, or
 * here when its record ends unanswered (its client ended or closed the
 * channel, and the completion writes nothing), since only a completion frees
 * the handle and the channel's close acknowledgement waits for its last one.
 * A channel record's end gives its place back to fs_manager_dispatch.h, and
 * the service is resumed when the context had a record deferred, or when any
 * record was deferred for want of memory. */
static void pending_end(fsmgr_pending_t* entry) {
    int resume = 0;
    if (entry->sink.kind == FSMGR_SINK_CHAN) {
        (void)sink_error(&entry->sink, WASMOS_ERR_CHAN_CLOSED);
    }
    if (entry->from_chan) {
        resume = fsmgr_dispatch_end(&g_dispatch, (uint32_t)entry->chan_context, &entry->dispatch);
    }
    fsmgr_pending_free(&g_pending, entry);
    resume |= fsmgr_dispatch_record_freed(&g_dispatch);
    if (resume) {
        wasmos_sys_chan_service_resume(&g_svc);
    }
}

/* End a record whose step is abandoned -- an abort, a step deadline: at once
 * when no submission is outstanding, else by cancelling it, so the record ends
 * once, in the CANCELLED callback (pending_on_done), with `code` for its
 * client if it still has one. The backend's later completion is discarded by
 * the library and reaches no record. */
static void pending_abort(fsmgr_pending_t* entry, wasmos_error_code_t code);

static void pending_cancel_or_end(fsmgr_pending_t* entry, wasmos_error_code_t code) {
    if (!entry->sub) {
        pending_abort(entry, code);
        return;
    }
    entry->aborting = 1;
    entry->abort_code = code;
    (void)fsmgr_link_cancel(entry->sub);
}

/* End a record and answer its client, if it still has one, with `code`. */
static void pending_abort(fsmgr_pending_t* entry, wasmos_error_code_t code) {
    fsmgr_reply_sink_t sink = pending_take_sink(entry);
    pending_end(entry);
    (void)sink_error(&sink, code);
}

/* Claim a record for the request being served, whose answer goes to `sink`
 * and whose state is keyed by `context`; the record takes the sink over
 * (`*sink` is NONE afterwards). A channel client's stream READ past its cap
 * is answered WASMOS_ERR_FS_STREAM_LIMIT; a plain-IPC request's record that
 * cannot be allocated is answered WASMOS_NOMEM -- the process manager's only
 * once its reserve and the heap are both spent (fs_manager_pending.h). A
 * channel request takes the record fsmgr_chan_on_request allocated for it,
 * with its result target. Returns NULL when it answered. */
static fsmgr_pending_t* pending_for_client(fsmgr_step_t step, int32_t backend,
                                           fsmgr_reply_sink_t* sink, int32_t context) {
    int32_t rc = fsmgr_pending_admit(&g_pending, context, (fsmgr_count_t)g_pending.serving.count);
    fsmgr_pending_t* entry;
    if (rc != 0) {
        (void)sink_error(sink, (wasmos_error_code_t)rc);
        return 0;
    }
    entry = fsmgr_pending_claim(&g_pending, step, backend, context, g_req_entry);
    g_req_entry = 0;
    if (!entry) {
        (void)sink_error(sink, WASMOS_NOMEM);
        return 0;
    }
    entry->sink = *sink;
    *sink = fsmgr_sink_none();
    return entry;
}

/* A record fs-manager makes for itself: no client, the control channel.
 * Returns NULL when no memory is left. */
static fsmgr_pending_t* pending_own(fsmgr_step_t step, int32_t backend) {
    fsmgr_pending_t* entry = fsmgr_pending_alloc(&g_pending, step, backend, 0);
    if (entry) {
        entry->chan_kind = (uint8_t)FSMGR_LINK_CONTROL;
    }
    return entry;
}

static void pending_on_done(void* user, int32_t status, const uint32_t reply[4],
                            const uint8_t* result, uint32_t result_length);

/* Submit `opcode` with `payload` for the record to its backend, on the
 * record's channel: the result into `target` (a client's range, named by
 * fs-manager's borrow of it) or, with none, back to the callback (at most
 * `result_max` bytes). Never waits; the submission's end completes the record
 * (pending_on_done). Returns 0, or the packed code the record is answered
 * with: WASMOS_ERR_FS_BACKEND_IPC when the backend's link is not up,
 * WASMOS_ERR_FS_BUSY when the target overlaps a range one of the client's
 * outstanding requests holds (final: nothing is forwarded), WASMOS_NOMEM, or
 * WASMOS_ERR_FS_REBORROW when the client's grant cannot be reborrowed. */
static int32_t pending_submit(fsmgr_pending_t* entry, uint32_t opcode, const void* payload,
                              uint32_t length, uint32_t result_max,
                              const wasmos_sys_chan_target_t* target, uint32_t flags) {
    fsmgr_link_t* link =
        entry->backend >= 0 ? fsmgr_link_find(&g_links, (uint32_t)entry->backend) : 0;
    int32_t rc = 0;
    entry->sub = fsmgr_link_submit(link,
                                   (fsmgr_link_kind_t)entry->chan_kind,
                                   opcode,
                                   payload,
                                   length,
                                   result_max,
                                   target,
                                   flags,
                                   pending_on_done,
                                   entry,
                                   &rc);
    if (entry->sub) {
        return 0;
    }
    /* A range another request of the client holds (an overlapping target
     * its library did not refuse), or a direction the buffer's held reborrow
     * lacks, is answered
     * WASMOS_ERR_FS_BUSY, final for this request: nothing retries it, and
     * the reborrow is never widened to the other direction (least
     * privilege).
     * TODO(#1177): a target of the other direction than a held reborrow of
     * the same client buffer fails FS_BUSY until the kernel can serve both
     * directions of one lent buffer without over-granting. */
    switch (rc) {
    case WASMOS_ERR_CHAN_NOT_ATTACHED:
    case WASMOS_ERR_CHAN_RIGHTS_BUSY:
        return WASMOS_ERR_FS_BUSY;
    case WASMOS_ERR_CHAN_NO_CAPACITY:
        return WASMOS_ERR_FS_RANGE;
    case WASMOS_NOMEM:
        return WASMOS_NOMEM;
    case WASMOS_ERR_FS_BACKEND_IPC:
    case WASMOS_ERR_CHAN_CLOSED:
        return WASMOS_ERR_FS_BACKEND_IPC;
    default:
        return target ? WASMOS_ERR_FS_REBORROW : WASMOS_ERR_FS_BACKEND_IPC;
    }
}

/* A target in a client's buffer for the backend to write (or, `rights` READ,
 * to read: an input target): the buffer, fs-manager's borrow of it and the
 * client context that lent it, `capacity` bytes from `offset`. The library
 * confirms with the kernel that `grant` is `context`'s grant of `buffer_id`
 * before it reborrows it, with `rights` alone: the backend gets what this
 * request needs, never everything the client lent fs-manager. */
static wasmos_sys_chan_target_t client_target(int32_t buffer_id, int32_t context, int32_t grant,
                                              uint32_t offset, uint32_t capacity, uint32_t rights) {
    wasmos_sys_chan_target_t t;
    t.buffer_id = (uint32_t)buffer_id;
    t.upstream_borrow = (uint32_t)grant;
    t.offset = offset;
    t.capacity = capacity;
    t.rights = rights;
    t.lender = context > 0 ? (uint32_t)context : 0u;
    return t;
}

/* `client_borrow` is the grant through which the client `state` lent
 * fs-manager `buffer_id` with at least `rights` (xfer_buffer_lent_borrow).
 * fs-manager holds grants from every client, so neither its own access to a
 * buffer nor a borrow id a client names says whose it is: a request that names
 * a buffer and a grant passes this check before fs-manager reads, writes or
 * reborrows the buffer; one that names a buffer alone passes client_lent. */
static int client_grant_ok(const fs_client_state_t* state, int32_t buffer_id, int32_t client_borrow,
                           int32_t rights) {
    if (!state || state->context_id <= 0 || buffer_id <= 0 || client_borrow <= 0) {
        return 0;
    }
    return wasmos_xfer_buffer_lent_borrow(buffer_id, state->context_id, rights) == client_borrow;
}

/* `want` bytes of a client's buffer, clamped to what the buffer holds: the
 * object behind fs-manager's borrow of it bounds every range. */
static uint32_t client_capacity(int32_t grant, int32_t want) {
    int32_t size = grant > 0 ? wasmos_xfer_buffer_borrow_size(grant) : 0;
    if (want < 0) {
        return 0;
    }
    if (size > 0 && want > size) {
        return (uint32_t)size;
    }
    return (uint32_t)want;
}

/* Where the backend places the record's result (a READ's bytes, a READDIR's
 * listing, a READ_PATH's file), `ipc_cap` bytes at most for a plain-IPC
 * client. A plain-IPC client's buffer, from offset 0, through its grant. A
 * channel request's SLICE or ATTACHED target forwarded as the backend's
 * target: fs-manager's borrow of the client's result buffer or attached
 * buffer reborrowed WRITE, at the request's offset, result_max bytes (doc
 * 33, "Zero copy"). A channel request's INLINE result has no target: the
 * backend's completion carries it back (*out_result_max bytes at most, no
 * more than inline_bytes) and fsmgr_result_inline writes it into the
 * request's slot. Returns the target, or NULL for none. */
static const wasmos_sys_chan_target_t* pending_result_dest(const fsmgr_pending_t* entry,
                                                           int32_t ipc_cap,
                                                           wasmos_sys_chan_target_t* out,
                                                           uint32_t* out_result_max) {
    *out_result_max = 0;
    if (!entry->from_chan) {
        *out = client_target(entry->client_buffer,
                             entry->context,
                             entry->client_grant,
                             0,
                             client_capacity(entry->client_grant, ipc_cap),
                             WASMOS_SYS_CHAN_WRITE);
        return out;
    }
    if (entry->target_kind == WASMOS_CHAN_RESULT_INLINE) {
        *out_result_max = entry->result_max;
        return 0;
    }
    *out = client_target(entry->client_buffer,
                         entry->chan_context,
                         entry->client_grant,
                         entry->target_offset,
                         entry->result_max,
                         WASMOS_SYS_CHAN_WRITE);
    return out;
}

/* A channel request's INLINE result that its backend returned in the
 * completion: written into the request's slot, to be reported by its
 * completion (sink_reply with no result). Only the record's result step
 * (an fd READ, a READDIR, a READ_PATH's READ) has one. */
static void fsmgr_result_inline(const fsmgr_pending_t* entry, const uint8_t* result,
                                uint32_t length) {
    if (!entry->from_chan || entry->target_kind != WASMOS_CHAN_RESULT_INLINE ||
        entry->sink.kind != FSMGR_SINK_CHAN || !result || length == 0u ||
        length > entry->result_max) {
        return;
    }
    if (entry->step != FSMGR_STEP_READDIR && entry->step != FSMGR_STEP_READ_PATH_READ &&
        !(entry->step == FSMGR_STEP_FORWARD && entry->type == FS_IPC_READ_REQ)) {
        return;
    }
    (void)wasmos_sys_chan_result_write(&g_svc, entry->sink.req, 0, result, length);
}

/* Close `backend_fd` at `backend` for nobody: the file of an OPEN whose client
 * ended, or had no fd left, before the answer arrived. An induced CLOSE on the
 * backend's control channel (fsmgr_link_close_fd). */
static void pending_discard_close(int32_t backend, int32_t backend_fd) {
    if (backend < 0 || backend_fd < 0) {
        return;
    }
    fsmgr_link_close_fd(fsmgr_link_find(&g_links, (uint32_t)backend), (uint32_t)backend_fd);
}

/* Defined below, next to the rest of the routing; declared here because the
 * backend a client's directory resolves to is answered by routing it. */
static int32_t route_absolute_path(const char* path, char* out_path, int32_t out_cap,
                                   int32_t* out_path_len, int32_t* out_backend);

/* The backend serving the client's working directory.
 *
 * `state->backend_endpoint` is a CACHE, filled in on chdir, and it is not the
 * authority: a client that has never chdir'd stands at "/" with the cache unset,
 * and every client starts that way. So an unset cache is answered by routing the
 * working directory, which is where the answer comes from in the first place.
 *
 * Regression: 2026-08-31-readdir-without-chdir. Trusting the cache made `ls` fail
 * with BACKEND_IPC as the first command of a session -- a request cannot be sent
 * to a negative endpoint -- and it was invisible while "/" was not a mount, because
 * READDIR at the root was short-circuited into the virtual mount-table listing
 * and never reached the forward path.
 *
 * There is deliberately no FALLBACK here. This used to answer -1 with "the boot
 * backend", which turned "this client is not in any mount" into a plausible
 * reply: a relative name typed in /wfs was handed to the FAT driver, which
 * answered NOT_FOUND, and the driver that actually held the file was never asked.
 * Routing the cwd is not that: it asks the same question chdir asked, of the same
 * mount table, and answers -1 when nothing owns it.
 *
 * Returns the backend, or -1 when no mount owns the client's directory -- which
 * on a system with a root filesystem means only that the directory is gone. */
static int32_t resolve_backend_for_state(const fs_client_state_t* state) {
    static char tail[FSMGR_PATH_MAX];
    int32_t tail_len = 0;
    int32_t backend = -1;

    if (!state) {
        return -1;
    }
    if (state->backend_endpoint >= 0) {
        return state->backend_endpoint;
    }
    if (!route_absolute_path(state->cwd, tail, (int32_t)sizeof(tail), &tail_len, &backend)) {
        return -1;
    }
    return backend;
}

/* A client request naming a path that fs-manager relays as a path request
 * (handle_path_req). RENAME and SYMLINK carry a second string. */
static int is_path_op_type(int32_t type) {
    return type == FS_IPC_OPEN_REQ || type == FS_IPC_STAT_REQ || type == FS_IPC_UNLINK_REQ ||
           type == FS_IPC_MKDIR_REQ || type == FS_IPC_RMDIR_REQ || type == FS_IPC_RENAME_REQ ||
           type == FS_IPC_SYMLINK_REQ;
}

static int32_t route_path_to_backend(const uint8_t* path_bytes, int32_t path_len, char* out_path,
                                     int32_t out_path_cap, int32_t* out_path_len,
                                     int32_t* out_backend) {
    const char* mount_paths[FS_BACKEND_CAP];
    int32_t mount_endpoints[FS_BACKEND_CAP];
    int32_t mount_count = 0;
    int32_t mount_index = -1;
    int32_t routed = 0;

    if (!path_bytes || path_len <= 0 || !out_path || !out_path_len || !out_backend) {
        return 0;
    }
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (!g_backends[i].in_use) {
            continue;
        }
        mount_paths[mount_count] = g_backends[i].mount_path;
        mount_endpoints[mount_count] = g_backends[i].endpoint;
        mount_count++;
    }
    if (mount_count <= 0) {
        return 0;
    }
    routed = fsmgr_route_path_for_mounts((const char*)path_bytes,
                                         path_len,
                                         mount_paths,
                                         mount_count,
                                         &mount_index,
                                         out_path,
                                         out_path_cap,
                                         out_path_len);
    if (!routed || mount_index < 0 || mount_index >= mount_count) {
        return 0;
    }
    *out_backend = mount_endpoints[mount_index];
    return 1;
}

/* Route an absolute VFS path to the backend that serves it, and report the path
 * that backend should see, with the owning mount stripped. The caller ends up with
 * a backend and a path that backend can resolve on its own, which is what keeps a
 * client's working directory out of the backends.
 *
 * The owner is the LONGEST mount path prefixing the request on a whole-segment
 * boundary, so `/mnt/usb` is its own filesystem inside `/mnt` and `/wfs` does not
 * own `/wfsx`. `/` prefixes every path, so once a root filesystem is mounted
 * every absolute path routes somewhere and the root is the owner of last resort.
 *
 * With NO root filesystem mounted, a path matching no other mount is not served
 * and the caller reports WASMOS_ERR_FS_NOT_FOUND. That is not a fallback rule:
 * the root is an ordinary mount that happens to prefix everything, whereas the
 * fallback this replaced sent unmatched paths to the BOOT volume, which made
 * `/system/utils/ip` a second name for `/boot/system/utils/ip` that appeared in
 * no listing. A second fallback of the same shape, keyed on the client rather
 * than the path, had already hidden broken working-directory inheritance (see
 * resolve_backend_for_state).
 *
 * Returns 1 with *out_backend and out_path set, 0 when no backend can serve it. */
static int32_t route_absolute_path(const char* path, char* out_path, int32_t out_cap,
                                   int32_t* out_path_len, int32_t* out_backend) {
    int32_t path_len = (int32_t)strlen(path);

    if (path_len <= 0 || path[0] != '/' || !out_path || out_cap < 2 || !out_path_len ||
        !out_backend) {
        return 0;
    }
    if (route_path_to_backend(
            (const uint8_t*)path, path_len, out_path, out_cap, out_path_len, out_backend) &&
        *out_backend >= 0) {
        return 1;
    }
    return 0;
}

/* Bytes of the absolute `path` that its mount accounts for, given the tail
 * route_absolute_path produced: 0 for the root mount, whose tail is the whole
 * path, and the whole path for one that IS its mount, whose tail is "/". */
static int32_t route_mount_consumed(const char* path, int32_t tail_len) {
    int32_t path_len = (int32_t)strlen(path);
    if (tail_len == 1 && path_len > 1) {
        return path_len;
    }
    return path_len - tail_len;
}

/* Route `path` the way a mount point's MKDIR is: through its PARENT, since a
 * mount registered at `path` itself is what the directory is made for, not
 * where it is made. The tail is the parent's mount-relative path with the last
 * component appended. Returns 1 with *out_backend set, 0 when nothing serves
 * the parent, for "/" or a path ending in '/', and for a result that does not
 * fit `out_cap`. */
static int32_t route_in_parent(const char* path, char* out_path, int32_t out_cap,
                               int32_t* out_path_len, int32_t* out_backend) {
    static char parent[FSMGR_PATH_MAX];
    const char* leaf = strrchr(path, '/');
    int32_t cut;
    int32_t len;

    if (!leaf || path[0] != '/' || leaf[1] == '\0') {
        return 0;
    }
    cut = (int32_t)(leaf - path);
    if (cut >= (int32_t)sizeof(parent)) {
        return 0;
    }
    memcpy(parent, path, (uint32_t)cut);
    parent[cut] = '\0';
    if (cut == 0) {
        parent[0] = '/';
        parent[1] = '\0';
    }
    if (!route_absolute_path(parent, out_path, out_cap, out_path_len, out_backend)) {
        return 0;
    }
    len = *out_path_len == 1 ? 0 : *out_path_len; /* a mount's own root: "/" */
    if (len + (int32_t)strlen(leaf) >= out_cap) {
        return 0;
    }
    str_copy(out_path + len, (size_t)(out_cap - len), leaf);
    *out_path_len = len + (int32_t)strlen(leaf);
    return 1;
}

/* Send the record's PATH REQUEST to the backend its path routes to.
 *
 * `path` (and RENAME's `path2`) is routed, and the mount-relative tail travels
 * in the SQ record (wasmos_fs_path_req_t, docs/architecture/33-completion-
 * ports.md, "Request payloads"): the tail, then for RENAME and SYMLINK a NUL
 * and the second string (RENAME's destination tail, SYMLINK's target
 * verbatim). OPEN carries its O_* flags and the opener (the client's context,
 * 0 for fs-manager's own), STAT FS_PATH_NOFOLLOW or nothing. The request
 * declares FSMGR_PATH_MAX bytes of result in fs-manager's result buffer, so a
 * walk that meets a symbolic link completes WASMOS_ERR_FS_SYMLINK_REDIRECT
 * with the target as its result (fsmgr_on_redirect); a resend after a
 * redirect goes to whichever backend the new path routes to, since a target
 * may name another mount.
 *
 * A RENAME whose two paths route to different mounts is refused with
 * WASMOS_ERR_FS_TRANSLATE: moving data between filesystems is a copy no backend
 * can express, and this layer does not fake one.
 *
 * The routes compared are those of the paths as they stand. A RENAME has both
 * resolved first (FSMGR_STEP_RENAME_SOURCE, _DEST), so by its first send here
 * each is physical up to its final component, or up to the first component
 * that does not exist; a link made meanwhile is still followed on the resend,
 * and refused there if it leads onto another mount.
 *
 * A mount point's MKDIR (FSMGR_STEP_MKDIR) is routed through its parent
 * (route_in_parent).
 *
 * Returns 0, or a negative packed code; the caller ends the record on one. */
static int32_t pending_send_path(fsmgr_pending_t* entry) {
    wasmos_fs_path_req_t req;
    int32_t tail_len = 0;
    int32_t second_len = 0;
    int32_t backend = -1;
    const char* second = 0;
    uint32_t length;

    const int32_t routed =
        entry->step == FSMGR_STEP_MKDIR
            ? route_in_parent(entry->path, g_tail, (int32_t)sizeof(g_tail), &tail_len, &backend)
            : route_absolute_path(
                  entry->path, g_tail, (int32_t)sizeof(g_tail), &tail_len, &backend);
    if (!routed || backend < 0) {
        return WASMOS_ERR_FS_NOT_FOUND;
    }
    entry->mount_consumed = route_mount_consumed(entry->path, tail_len);
    memset(&req, 0, sizeof(req));
    if (entry->req_type == FS_IPC_RENAME_REQ) {
        int32_t backend2 = -1;
        if (!route_absolute_path(
                entry->path2, g_tail2, (int32_t)sizeof(g_tail2), &second_len, &backend2) ||
            backend2 < 0) {
            return WASMOS_ERR_FS_NOT_FOUND;
        }
        if (backend2 != backend) {
            return WASMOS_ERR_FS_TRANSLATE;
        }
        entry->mount_consumed2 = route_mount_consumed(entry->path2, second_len);
        second = g_tail2;
    } else if (entry->req_type == FS_IPC_SYMLINK_REQ) {
        second = entry->path2;
        second_len = (int32_t)strlen(entry->path2);
    } else if (entry->req_type == FS_IPC_OPEN_REQ || entry->req_type == FS_IPC_STAT_REQ) {
        req.flags = (uint32_t)entry->req_flags;
    }
    if (tail_len <= 0 || tail_len >= FSMGR_PATH_MAX || second_len >= FSMGR_PATH_MAX) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    req.path_len = (uint32_t)tail_len;
    req.second_len = second ? (uint32_t)second_len : 0u;
    /* The opener travels with an OPEN, so a backend that serves its files per
     * process -- a sysfs stream such as tty -- knows whom the open is for;
     * every request reaches it from fs-manager. A record fs-manager made for
     * itself names no opener (0). */
    if (entry->req_type == FS_IPC_OPEN_REQ) {
        req.opener_context = entry->context > 0 ? (uint32_t)entry->context : 0u;
    }
    memcpy(g_payload, &req, sizeof(req));
    length = (uint32_t)sizeof(req);
    memcpy(g_payload + length, g_tail, (uint32_t)tail_len);
    length += (uint32_t)tail_len;
    if (second) {
        g_payload[length++] = 0;
        memcpy(g_payload + length, second, (uint32_t)second_len);
        length += (uint32_t)second_len;
    }
    entry->backend = backend;
    return pending_submit(
        entry, (uint32_t)entry->req_type, g_payload, length, FSMGR_PATH_MAX, 0, 0);
}

/* Resolve the record's `path` through symbolic links: a STAT sent as any path
 * request is (pending_send_path), whose redirects fsmgr_on_redirect splices
 * into `path` and follows, at most FSMGR_SYMLINK_HOPS times. With `nofollow`
 * the final component is reported itself (FS_PATH_NOFOLLOW) and only the
 * components before it are followed. Once answered, `path` is the physical
 * path -- up to the first component that does not exist, when one does not.
 * The answer completes `step`. This is the one way fs-manager resolves a path
 * before acting on it: CHDIR, READLINK, MOUNT, UNMOUNT and RENAME.
 * Returns 0, or a negative packed code; the caller ends the record on one. */
static int32_t pending_resolve(fsmgr_pending_t* entry, fsmgr_step_t step, int32_t nofollow) {
    entry->step = (uint8_t)step;
    entry->req_type = FS_IPC_STAT_REQ;
    entry->req_flags = nofollow ? (int32_t)FS_PATH_NOFOLLOW : 0;
    entry->hops = 0;
    return pending_send_path(entry);
}

/* Where a request's strings are: in the buffer a plain-IPC client names
 * (`buffer_id`), or in a channel request's payload after its record header
 * (`bytes`, `bytes_len`; doc 33, "Request payloads"). */
typedef struct {
    int32_t buffer_id;
    const uint8_t* bytes;
    uint32_t bytes_len;
} fsmgr_req_bytes_t;

/* Copy `len` bytes at `offset` of the request's strings into `out`. A
 * plain-IPC client's buffer is read only when that client itself lent it
 * READ (xfer_buffer_lent_by), never one another client lent, and is never
 * written. Returns 0; WASMOS_ERR_FS_NOT_LENT; WASMOS_ERR_FS_PATH_TOO_LONG past
 * a transfer buffer; WASMOS_ERR_FS_BAD_ARGS past a channel payload;
 * WASMOS_ERR_FS_BUFFER for a read that failed. */
static int32_t req_bytes_read(const fs_client_state_t* state, const fsmgr_req_bytes_t* in,
                              int32_t offset, int32_t len, void* out) {
    if (offset < 0 || len < 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (in->bytes) {
        if ((uint64_t)(uint32_t)offset + (uint32_t)len > in->bytes_len) {
            return WASMOS_ERR_FS_BAD_ARGS;
        }
        memcpy(out, in->bytes + offset, (uint32_t)len);
        return 0;
    }
    if (!state || !client_lent(state->context_id, in->buffer_id, WASMOS_BUFFER_GRANT_READ)) {
        return WASMOS_ERR_FS_NOT_LENT;
    }
    if (offset + len > wasmos_xfer_buffer_size()) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    if (len != 0 && wasmos_xfer_buffer_read(in->buffer_id, (uint8_t*)out, len, offset) != 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    return 0;
}

/* Read `len` bytes of a client's path at `offset` of the request's strings
 * (req_bytes_read) and join it onto the client's working directory into `out`
 * (FSMGR_PATH_MAX bytes). Returns 0 or a negative packed code. */
static int32_t client_path_join(const fs_client_state_t* state, const fsmgr_req_bytes_t* in,
                                int32_t len, int32_t offset, char* out) {
    int32_t rc;
    if (len <= 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (!in->bytes &&
        (!state || !client_lent(state->context_id, in->buffer_id, WASMOS_BUFFER_GRANT_READ))) {
        return WASMOS_ERR_FS_NOT_LENT;
    }
    if (len >= FSMGR_PATH_MAX) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    rc = req_bytes_read(state, in, offset, len, g_req_path);
    if (rc != 0) {
        return rc;
    }
    g_req_path[len] = '\0';
    if (!fsmgr_cwd_join(state ? state->cwd : "/", g_req_path, out, FSMGR_PATH_MAX)) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    return 0;
}

/* A client request naming a path: OPEN, STAT, UNLINK, MKDIR, RMDIR, RENAME,
 * SYMLINK. a0 = path length, the path at offset 0 of the request's strings
 * (`in`: a plain-IPC client's buffer, arg2, or a channel request's payload).
 * RENAME and SYMLINK carry a second string at a0 + 1, a1 bytes long; OPEN
 * carries its O_* flags in a1 and STAT FS_PATH_NOFOLLOW or nothing.
 *
 * Every path is joined onto the client's working directory and kept in the
 * record; the backend receives it in the SQ record (pending_send_path), so
 * the client's buffer is read and never written or reborrowed. A SYMLINK's target is kept verbatim:
 * it is resolved when the link is followed, against the link's directory, not against the
 * creator's.
 *
 * The VFS root itself names no file a backend can create, open or remove, and is
 * refused with WASMOS_ERR_FS_TRANSLATE. */
static void handle_path_req(fs_client_state_t* state, fsmgr_reply_sink_t* sink,
                            const fsmgr_req_bytes_t* in, int32_t type, int32_t a0, int32_t a1) {
    int32_t second = type == FS_IPC_RENAME_REQ || type == FS_IPC_SYMLINK_REQ;
    int32_t flags = 0;
    int32_t rc;
    fsmgr_pending_t* entry;

    if (!in->bytes && in->buffer_id <= 0) {
        (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    if (type == FS_IPC_OPEN_REQ) {
        flags = a1; /* the backend validates the O_* set it implements */
    } else if (type == FS_IPC_STAT_REQ) {
        if ((a1 & ~(int32_t)FS_PATH_NOFOLLOW) != 0) {
            (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
            return;
        }
        flags = a1;
    }
    rc = client_path_join(state, in, a0, 0, g_join);
    if (rc == 0 && g_join[1] == '\0') {
        rc = WASMOS_ERR_FS_TRANSLATE;
    }
    if (rc == 0 && type == FS_IPC_RENAME_REQ) {
        rc = client_path_join(state, in, a1, a0 + 1, g_req_path2);
        if (rc == 0 && g_req_path2[1] == '\0') {
            rc = WASMOS_ERR_FS_TRANSLATE;
        }
    } else if (rc == 0 && type == FS_IPC_SYMLINK_REQ) {
        if (a1 <= 0) {
            rc = WASMOS_ERR_FS_BAD_ARGS;
        } else if (a1 >= FSMGR_PATH_MAX) {
            rc = WASMOS_ERR_FS_PATH_TOO_LONG;
        } else {
            rc = req_bytes_read(state, in, a0 + 1, a1, g_req_path2);
            g_req_path2[rc == 0 ? a1 : 0] = '\0';
            /* A target is text, and a NUL inside it would end it early on the
             * backend's side and make the stored link differ from the request. */
            if (rc == 0 && (int32_t)strlen(g_req_path2) != a1) {
                rc = WASMOS_ERR_FS_BAD_ARGS;
            }
        }
    }
    if (rc != 0) {
        (void)sink_error(sink, (wasmos_error_code_t)rc);
        return;
    }

    entry = pending_for_client(FSMGR_STEP_FORWARD, -1, sink, state->context_id);
    if (!entry) {
        return;
    }
    entry->type = type;
    entry->req_type = type;
    entry->req_flags = flags;
    str_copy(entry->path, sizeof(entry->path), g_join);
    if (second) {
        str_copy(entry->path2, sizeof(entry->path2), g_req_path2);
    }
    /* A RENAME's mounts are those its paths RESOLVE onto, which the paths as
     * written do not tell: both are resolved before the mounts are compared
     * (fsmgr_resolve_done). */
    if (type == FS_IPC_RENAME_REQ) {
        rc = pending_resolve(entry, FSMGR_STEP_RENAME_SOURCE, 1);
    } else {
        rc = pending_send_path(entry);
    }
    if (rc != 0) {
        pending_abort(entry, (wasmos_error_code_t)rc);
    }
}

/* Register a backend from its pulled info. `reported_mount` is what the backend
 * reported, already read out of the caller-owned buffer; normalizing it into the
 * absolute mount PATH fs-manager holds belongs to fsmgr_mount_path_from_reported,
 * which also decides which reports name no mount at all.
 *
 * `fs_type` is the backend's FS_TYPE_*; `kind` distinguishes block-backed from
 * pseudo and cannot stand in for it. A backend that reports FS_TYPE_UNKNOWN is
 * registered as such rather than assumed.
 *
 * A backend whose name yields no mount is not registered, and in particular
 * takes no slot: a backend seated under an empty name is reachable by no path,
 * since no path has an empty mount as its prefix.
 *
 * Shared by the initial class enumeration and ADD events. */
static void fsmgr_apply_backend_info(int32_t backend_endpoint, int32_t kind, int32_t fs_type,
                                     const char* reported_mount, const char* source_id) {
    fs_backend_t* registered;
    /* Sized off the field it ends up in, so the two cannot drift. */
    char mount[sizeof(((fs_backend_t*)0)->mount_path)];

    if (!fsmgr_mount_path_from_reported(reported_mount, mount, (uint32_t)sizeof(mount))) {
        printf("[fs-manager] backend reported no usable mount path; not registered\n");
        return;
    }
    registered = backend_register((uint8_t)kind, backend_endpoint);
    if (!registered) {
        /* The table is full, so this filesystem is simply not in the namespace.
         * Said out loud because the alternative is a mount that was requested,
         * started, and is serving nobody, with no path leading to it. */
        printf(
            "[fs-manager] backend table full (%d); %s not mounted\n", (int)FS_BACKEND_CAP, mount);
        return;
    }
    registered->fs_type = (uint32_t)fs_type;
    str_copy(registered->mount_path, sizeof(registered->mount_path), mount);
    str_copy(registered->source_id, sizeof(registered->source_id), source_id ? source_id : "");
}

/* Make the next ancestor of the mount `path2` after the first `mkdir_upto`
 * bytes, shallowest first ("/mnt", then "/mnt/usb"), each in the filesystem
 * covering its PARENT -- the ancestor may itself be a mount -- through a path
 * request (pending_send_path), so a symbolic link on the way is followed as
 * any request's is. One step at a time: a channel keeps no order, and "/mnt"
 * must exist before "/mnt/usb" is made in it. An ancestor whose parent no
 * filesystem covers yet, and any refusal (EXISTS is the usual answer, since
 * this runs for every mount on every registration; a read-only backend
 * refuses), skip to the next: a missing mount point costs an entry in a
 * listing, not the mount. After the mount point itself the record ends, and
 * the mount of `publish_ep`, if set, is published (fsmgr_publish). */
static void fsmgr_publish(int32_t endpoint);

static void fsmgr_mkdir_next(fsmgr_pending_t* entry) {
    const char* mount = entry->path2;
    int32_t len = (int32_t)strlen(mount);

    while (entry->mkdir_upto < len) {
        int32_t end = entry->mkdir_upto + 1; /* past the separator */
        while (end < len && mount[end] != '/') {
            end++;
        }
        entry->mkdir_upto = end;
        memcpy(entry->path, mount, (uint32_t)end);
        entry->path[end] = '\0';
        entry->req_type = FS_IPC_MKDIR_REQ;
        entry->hops = 0;
        if (pending_send_path(entry) == 0) {
            return;
        }
    }
    int32_t publish = entry->publish_ep;
    pending_end(entry);
    if (publish >= 0) {
        fsmgr_publish(publish);
    }
}

/* Start making the mount point of `mount` (fsmgr_mkdir_next), publishing the
 * mount of `publish_ep` (-1: none) once it is made. Without a record the
 * mount is published at once: the point is made on the next registration. */
static void fsmgr_mount_point_make(const char* mount, int32_t publish_ep) {
    fsmgr_pending_t* entry;

    if (!mount || mount[0] != '/' || mount[1] == '\0') {
        /* The root itself is nobody's mount point. */
        if (publish_ep >= 0) {
            fsmgr_publish(publish_ep);
        }
        return;
    }
    entry = pending_own(FSMGR_STEP_MKDIR, -1);
    if (!entry) {
        printf("[fs-manager] no record free to create mount point %s\n", mount);
        if (publish_ep >= 0) {
            fsmgr_publish(publish_ep);
        }
        return;
    }
    str_copy(entry->path2, sizeof(entry->path2), mount);
    entry->publish_ep = publish_ep;
    entry->mkdir_upto = 0;
    fsmgr_mkdir_next(entry);
}

/* Make every published mount PATH exist as a directory in the filesystem that
 * covers it, so a mount point is an ordinary entry in an ordinary listing.
 *
 * This is what retires the invented root listing: `ls /` forwards to the root
 * filesystem and finds `boot`, `user` and `wfs` there because they were created,
 * rather than because fs-manager appended the mount table to the reply.
 *
 * Runs after EVERY publication and is idempotent, because the order backends
 * register in is not ours to choose: a volume can mount before the root
 * filesystem does, and its mount point has to appear once the root arrives.
 * A new mount itself is published only once its own point is made
 * (fsmgr_on_link_up), so no request can observe a mount whose point a listing
 * of its parent would still miss (doc 33, "Mount and unmount order"). */
static void fsmgr_ensure_mount_points(void) {
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (g_backends[i].in_use) {
            fsmgr_mount_point_make(g_backends[i].mount_path, -1);
        }
    }
}

/* ------------------------------------------------------------ mount waits */

/* FSMGR_IPC_MOUNT_WAIT_REQ callers whose mount does not exist yet: kernel init
 * (/wasmos) and the app registry (/user, /examples) at boot, and a wait for a
 * volume the machine does not have stays for the life of its caller. The table
 * grows when every entry is in use (FSMGR_MOUNT_WAITS_FIRST entries first,
 * doubling); heap exhaustion is the only refusal (#1278). Entries are never
 * released, only marked free. */
#define FSMGR_MOUNT_WAITS_FIRST 4u

_Static_assert(FSMGR_MOUNT_WAIT_PATH_MAX + 1u == FSMGR_MOUNT_PATH_MAX,
               "a mount wait names a path the mount table can hold");

typedef struct {
    uint8_t in_use;
    int32_t source; /* the endpoint the deferred reply goes to */
    int32_t request_id;
    char path[FSMGR_MOUNT_PATH_MAX];
} fsmgr_mount_wait_t;

static fsmgr_mount_wait_t* g_mount_waits;
static uint32_t g_mount_waits_len;

/* A free entry of g_mount_waits, growing the table when none is; NULL when the
 * heap refuses the growth. */
static fsmgr_mount_wait_t* fsmgr_mount_wait_slot(void) {
    for (uint32_t i = 0; i < g_mount_waits_len; ++i) {
        if (!g_mount_waits[i].in_use) {
            return &g_mount_waits[i];
        }
    }
    const uint32_t len = g_mount_waits_len ? g_mount_waits_len * 2u : FSMGR_MOUNT_WAITS_FIRST;
    fsmgr_mount_wait_t* grown =
        (fsmgr_mount_wait_t*)realloc(g_mount_waits, (size_t)len * sizeof(*grown));
    if (!grown) {
        return 0;
    }
    memset(&grown[g_mount_waits_len], 0, (size_t)(len - g_mount_waits_len) * sizeof(*grown));
    fsmgr_mount_wait_t* slot = &grown[g_mount_waits_len];
    g_mount_waits = grown;
    g_mount_waits_len = len;
    return slot;
}

static void fsmgr_mount_pending_complete(void);

/* The backend mounted at canonical `path`, or NULL when none is. */
static fs_backend_t* fsmgr_backend_at_mount(const char* path) {
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (g_backends[i].in_use && strcmp(g_backends[i].mount_path, path) == 0) {
            return &g_backends[i];
        }
    }
    return 0;
}

static int fsmgr_mount_exists(const char* path) {
    return fsmgr_backend_at_mount(path) != 0;
}

/* Answers every wait whose mount now exists. Run after each registration. */
static void fsmgr_mount_waits_fire(void) {
    for (uint32_t i = 0; i < g_mount_waits_len; ++i) {
        fsmgr_mount_wait_t* w = &g_mount_waits[i];
        if (w->in_use && fsmgr_mount_exists(w->path)) {
            w->in_use = 0;
            (void)reply_to_client(w->source, FSMGR_IPC_MOUNT_WAIT_RESP, w->request_id, 0, 0, 0, 0);
        }
    }
}

/* A waiter's process ended: nobody is left to answer. */
static void fsmgr_mount_waits_drop(int32_t dead_endpoint) {
    for (uint32_t i = 0; i < g_mount_waits_len; ++i) {
        if (g_mount_waits[i].in_use && g_mount_waits[i].source == dead_endpoint) {
            g_mount_waits[i].in_use = 0;
        }
    }
}

/* Answers every wait for the mount at `path` with `code`: the backend that
 * would have served it failed to open its channels. */
static void fsmgr_mount_waits_fail(const char* path, wasmos_error_code_t code) {
    for (uint32_t i = 0; i < g_mount_waits_len; ++i) {
        fsmgr_mount_wait_t* w = &g_mount_waits[i];
        if (w->in_use && strcmp(w->path, path) == 0) {
            w->in_use = 0;
            send_fs_error(w->source, w->request_id, code);
        }
    }
}

/* FSMGR_IPC_MOUNT_WAIT_REQ: arg0=buffer_id arg1=offset arg2=size of a
 * wasmos_fsmgr_mount_wait_desc_t the requesting context `context` lent READ.
 * The path is copied out here; the reply is deferred until the mount exists
 * (fsmgr_mount_waits_fire). */
static void handle_mount_wait_req(int32_t source, int32_t context, int32_t request_id,
                                  int32_t buffer_id, int32_t offset, int32_t size) {
    wasmos_fsmgr_mount_wait_desc_t desc;
    fsmgr_mount_wait_t* slot = 0;

    if (!client_lent(context, buffer_id, WASMOS_BUFFER_GRANT_READ)) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_LENT);
        return;
    }
    if (size < (int32_t)sizeof(desc) || offset < 0 ||
        wasmos_xfer_buffer_read(buffer_id, &desc, (int32_t)sizeof(desc), offset) != 0) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BUFFER);
        return;
    }
    if (desc.version != FSMGR_MOUNT_WAIT_DESC_VERSION || desc.path_len == 0u ||
        desc.path_len > FSMGR_MOUNT_WAIT_PATH_MAX) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    desc.path[desc.path_len] = '\0';
    if (desc.path[0] != '/') {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_ABSOLUTE);
        return;
    }
    if (fsmgr_mount_exists(desc.path)) {
        (void)reply_to_client(source, FSMGR_IPC_MOUNT_WAIT_RESP, request_id, 0, 0, 0, 0);
        return;
    }
    slot = fsmgr_mount_wait_slot();
    if (!slot) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NO_CLIENT_SLOT);
        return;
    }
    slot->in_use = 1;
    slot->source = source;
    slot->request_id = request_id;
    memcpy(slot->path, desc.path, desc.path_len + 1u);
}

/* Bytes of listing written per FSMGR_IPC_LIST_OPEN_REQ answer. A caller's buffer
 * may be larger; the reply's cursor lets it ask again for the rest. */
#define FSMGR_LIST_OPEN_CHUNK 2048u

/* FSMGR_IPC_LIST_OPEN_REQ: write the open files the descriptor names into the
 * caller's buffer and answer at once; nothing here waits on a backend. The
 * buffer holds the descriptor and receives the listing, so the caller's
 * context lent it READ and WRITE. A caller may list its own context's files;
 * any other context's, or every one, needs fs.inspect, since a path names what
 * another process is working on. */
static void handle_list_open_req(int32_t source, int32_t source_owner, int32_t request_id,
                                 int32_t buffer_id, int32_t offset, int32_t size) {
    static uint8_t listing[FSMGR_LIST_OPEN_CHUNK];
    wasmos_fsmgr_list_open_desc_t desc;
    uint32_t records = 0;
    uint32_t next = 0;

    if (!client_lent(
            source_owner, buffer_id, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE)) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_LENT);
        return;
    }
    if (size < (int32_t)sizeof(desc) || offset < 0 ||
        wasmos_xfer_buffer_read(buffer_id, &desc, (int32_t)sizeof(desc), offset) != 0) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BUFFER);
        return;
    }
    if (desc.version != FSMGR_LIST_OPEN_DESC_VERSION) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    int own = !desc.all && source_owner > 0 && (int32_t)desc.context_id == source_owner;
    if (!own && wasmos_ipc_endpoint_has_cap(source, WASMOS_CAP_FS_INSPECT) != 1) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_AUTHORIZED);
        return;
    }
    uint32_t cap = (uint32_t)size < FSMGR_LIST_OPEN_CHUNK ? (uint32_t)size : FSMGR_LIST_OPEN_CHUNK;
    uint32_t written = 0;
    if (fsmgr_clients_list_open(&g_clients,
                                (int32_t)desc.context_id,
                                desc.all != 0,
                                desc.cursor,
                                listing,
                                cap,
                                &written,
                                &records,
                                &next) != 0) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_SPAN_TOO_SMALL);
        return;
    }
    if (written != 0 &&
        wasmos_xfer_buffer_write(buffer_id, listing, (int32_t)written, offset) != 0) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BUFFER);
        return;
    }
    (void)reply_to_client(source,
                          FSMGR_IPC_LIST_OPEN_RESP,
                          request_id,
                          0,
                          (int32_t)written,
                          (int32_t)records,
                          (int32_t)next);
}

static int handle_clone_cwd_req(int32_t source, int32_t source_owner, int32_t request_id,
                                int32_t arg0, int32_t arg1f) {
    fs_client_state_t* src_state = 0;
    fs_client_state_t* dst_state = 0;
    int32_t src_context_id = arg0;
    int32_t dst_context_id = arg1f;
    int32_t proc_owner = wasmos_ipc_endpoint_owner(g_proc_endpoint);
    /* Cloning another context's cwd is process-manager only. */
    if (source_owner < 0 || proc_owner < 0 || source_owner != proc_owner) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_AUTHORIZED);
        return 1;
    }
    if (src_context_id <= 0 || dst_context_id <= 0) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BAD_ARGS);
        return 1;
    }
    src_state = client_state(src_context_id);
    dst_state = client_state(dst_context_id);
    if (!src_state || !dst_state) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NO_CLIENT_SLOT);
        return 1;
    }
    dst_state->mount = src_state->mount;
    dst_state->backend_endpoint = src_state->backend_endpoint;
    /* The working directory is the full VFS path, so that is what is cloned. A
     * child that inherited only (mount, depth) landed at the mount root, which
     * is not where its spawner stood. */
    str_copy(dst_state->cwd, sizeof(dst_state->cwd), src_state->cwd);
    (void)reply_to_client(source, FSMGR_IPC_CLONE_CWD_RESP, request_id, 0, 0, 0, 0);
    return 1;
}

/* READ_PATH: open+read+close the file named by the path in the client's buffer,
 * with the backend writing the blob straight back into that buffer.
 *
 * Owner-push: the client owns buffer_id and granted fs-manager R|W (client_borrow
 * = arg3). fs-manager reads/routes the path by buffer_id (its grant), reborrows
 * to the backend so the backend can read the path and write the blob directly,
 * and unborrows that reborrow before replying so the client's release()
 * succeeds. `capacity` bounds the read to the client buffer size (0 = full
 * transfer size). No relay copy.
 *
 * On a channel the path is in the request's payload and the file goes to
 * the request's result target, result_max bytes at most (`capacity`;
 * pending_result_dest).
 *
 * This is how the process manager reads every module it spawns, a restarted
 * driver's included, so it must never wait behind a backend: the open is sent
 * here, and each answer sends the next step (fsmgr_read_path_step). */
static int handle_read_path_req(fs_client_state_t* state, fsmgr_reply_sink_t* sink,
                                const fsmgr_req_bytes_t* in, int32_t path_len, int32_t capacity,
                                int32_t client_borrow) {
    fsmgr_pending_t* entry;
    const int32_t buffer_id = in->buffer_id;
    int32_t fs_buf_size = wasmos_xfer_buffer_size();
    int32_t read_cap = (capacity > 0 && capacity < fs_buf_size) ? capacity : fs_buf_size;
    int32_t rc;

    if (g_req_chan) {
        read_cap = capacity;
    }
    if ((!g_req_chan && buffer_id <= 0) || path_len <= 0 || read_cap <= 0) {
        (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
        return 1;
    }
    /* The file goes into the client's buffer through the grant reborrowed
     * below: it must be the client's own WRITE grant on the buffer it names. A
     * channel request's target was checked by the channel library. */
    if (!g_req_chan &&
        !client_grant_ok(state, buffer_id, client_borrow, WASMOS_BUFFER_GRANT_WRITE)) {
        (void)sink_error(sink, WASMOS_ERR_FS_NOT_LENT);
        return 1;
    }
    /* Resolved against the client's working directory, same as every other path
     * op: READ_PATH is a fused open+read+close, not a different namespace. The
     * open is a path request like any other (pending_send_path), so it follows
     * symbolic links; only the READ uses the client's buffer. */
    rc = client_path_join(state, in, path_len, 0, g_join);
    if (rc == 0 && g_join[1] == '\0') {
        rc = WASMOS_ERR_FS_TRANSLATE;
    }
    if (rc != 0) {
        (void)sink_error(sink, (wasmos_error_code_t)rc);
        return 1;
    }
    entry = pending_for_client(FSMGR_STEP_READ_PATH_OPEN, -1, sink, state ? state->context_id : -1);
    if (!entry) {
        return 1;
    }
    if (!g_req_chan) {
        entry->client_buffer = buffer_id;
        entry->client_grant = client_borrow;
    }
    /* client_borrow (b1) is the client's grant to fs-manager; fs-manager is its
     * BORROWER and never unborrows it (the client releases it). The READ step
     * names it as its target's upstream_borrow, so the library reborrows it to
     * the backend and undoes that before the step's callback runs. */
    entry->read_cap = read_cap;
    entry->req_type = FS_IPC_OPEN_REQ;
    str_copy(entry->path, sizeof(entry->path), g_join);
    rc = pending_send_path(entry);
    if (rc != 0) {
        pending_abort(entry, (wasmos_error_code_t)rc);
    }
    return 1;
}

/* Answer a READ_PATH with the outcome its record carries: the bytes read, or the
 * packed reason it failed. */
static void fsmgr_read_path_finish(fsmgr_pending_t* entry) {
    fsmgr_reply_sink_t sink = pending_take_sink(entry);
    int32_t result = entry->result;

    /* The library dropped the reborrow before the step's callback; the client's
     * own grant stays until the client releases the buffer. */
    pending_end(entry);
    (void)fsmgr_read_path_answer(&g_sink_ops, &sink, result);
}

/* Close the file a READ_PATH opened, whatever its read came to: the outcome is
 * already in the record and is answered once the close is. A close that cannot be
 * sent is answered at once. */
static void fsmgr_read_path_close(fsmgr_pending_t* entry) {
    wasmos_fs_fd_req_t req = {(uint32_t)entry->fd, 0, 0, 0};
    entry->step = FSMGR_STEP_READ_PATH_CLOSE;
    if (pending_submit(entry, FS_IPC_CLOSE_REQ, &req, (uint32_t)sizeof(req), 0, 0, 0) != 0) {
        fsmgr_read_path_finish(entry);
    }
}

/* Advance a READ_PATH on the answer to its current step. */
static void fsmgr_read_path_step(fsmgr_pending_t* entry, int32_t type, int32_t r0) {
    if (entry->step == FSMGR_STEP_READ_PATH_OPEN) {
        if (type != FS_IPC_RESP || r0 < 0) {
            /* Relay the backend's own reason when it sent one -- it names the
             * failure better than anything this relay could substitute. */
            pending_abort(entry, r0 < 0 ? (wasmos_error_code_t)r0 : WASMOS_ERR_FS_BACKEND_IPC);
            return;
        }
        entry->fd = r0;
        entry->step = FSMGR_STEP_READ_PATH_READ;
        /* The backend writes the file into the CLIENT's buffer: the target
         * names fs-manager's borrow of it, and its capacity is the count. */
        const wasmos_fs_fd_req_t req = {(uint32_t)entry->fd, 0, 0, 0};
        wasmos_sys_chan_target_t target;
        uint32_t result_max = 0;
        const wasmos_sys_chan_target_t* dest =
            pending_result_dest(entry, entry->read_cap, &target, &result_max);
        const int32_t rc = pending_submit(
            entry, FS_IPC_READ_REQ, &req, (uint32_t)sizeof(req), result_max, dest, 0);
        if (rc != 0) {
            entry->result = rc;
            fsmgr_read_path_close(entry);
        }
        return;
    }
    if (entry->step == FSMGR_STEP_READ_PATH_READ) {
        entry->result = fsmgr_read_path_outcome(type, r0, entry->read_cap);
        fsmgr_read_path_close(entry);
        return;
    }
    /* The close's own answer changes nothing: the file was read, or was not. */
    fsmgr_read_path_finish(entry);
}

/* Write the client's resulting working directory back into the buffer it
 * supplied and return its length, or 0 when it could not be written.
 *
 * fs-manager canonicalizes the path, so it is the only party that knows what the
 * directory ended up being: a client that derived its own answer would drift
 * from this one on "..", on redundant slashes, and on a refused chdir. Reporting
 * it back leaves exactly one authority. Written only into a buffer the client
 * itself lent WRITE (client_lent); a client that lent only READ gets 0 and
 * keeps its own idea.
 *
 * Reported in arg1, not arg0: arg0 of an FS_IPC_RESP is the operation status and
 * a client reads any non-zero value there as a failure. */
static int32_t chdir_report_cwd(const fs_client_state_t* state, int32_t buffer_id) {
    int32_t len = (int32_t)strlen(state->cwd);

    if (buffer_id <= 0 || len <= 0 || len >= wasmos_xfer_buffer_size() ||
        !client_lent(state->context_id, buffer_id, WASMOS_BUFFER_GRANT_WRITE)) {
        return 0;
    }
    if (wasmos_xfer_buffer_write(buffer_id, (const uint8_t*)state->cwd, len, 0) != 0) {
        return 0;
    }
    return len;
}

/* CHDIR: move the client's working directory.
 *
 * The working directory is a full VFS path and fs-manager owns it, so the
 * incoming name is joined onto the current cwd, canonicalized, and then routed
 * to a mount. Nothing is committed until the backend confirms the directory
 * exists, so a failed chdir leaves the client exactly where it was.
 *
 * The backend is asked with FS_IPC_STAT_REQ, which is the whole of what a chdir
 * needs to know and moves nothing; the target is committed when the answer
 * arrives (fsmgr_chdir_done), not here. Symbolic links on the way are followed,
 * so what is committed and reported back is the resolved path.
 *
 * `/` is an ordinary mount now, so it needs no case of its own: it routes to the
 * root filesystem like any other path. The one exception is a system with NO root
 * filesystem mounted, where `cd /` still has to work -- a client must be able to
 * stand somewhere it can name other mounts from -- so the client is placed at the
 * root with no backend and a listing there finds nothing.
 *
 * On a channel the path is in the request's payload and the resolved path is
 * the request's result; one longer than result_max completes
 * WASMOS_ERR_CHAN_RESULT_TOO_LARGE before the working directory changes.
 *
 * Always answers the client; the return value is 1 so the caller stops. */
static int handle_chdir_mount(fs_client_state_t* state, fsmgr_reply_sink_t* sink,
                              const fsmgr_req_bytes_t* in, int32_t path_len) {
    static uint8_t requested[FSMGR_PATH_MAX];
    static char target[FSMGR_PATH_MAX];
    static char tail[FSMGR_PATH_MAX];
    int32_t tail_len = 0;
    int32_t backend = -1;
    int32_t rc;
    fsmgr_pending_t* entry;
    const int32_t buffer_id = in->buffer_id;

    if ((!in->bytes && buffer_id <= 0) || path_len < 0 || path_len >= (int32_t)sizeof(requested) ||
        path_len >= wasmos_xfer_buffer_size()) {
        (void)sink_error(sink, WASMOS_ERR_FS_PATH_TOO_LONG);
        return 1;
    }
    /* A zero-length target is how a client says "the VFS root"; anything else is
     * a path to be resolved against where the client currently stands. */
    if (path_len == 0) {
        requested[0] = '/';
        requested[1] = '\0';
    } else {
        rc = req_bytes_read(state, in, 0, path_len, requested);
        if (rc != 0) {
            (void)sink_error(sink, (wasmos_error_code_t)rc);
            return 1;
        }
        requested[path_len] = '\0';
    }

    if (!fsmgr_cwd_join(state->cwd, (const char*)requested, target, (int32_t)sizeof(target))) {
        (void)sink_error(sink, WASMOS_ERR_FS_PATH_TOO_LONG);
        return 1;
    }
    if (!route_absolute_path(target, tail, (int32_t)sizeof(tail), &tail_len, &backend)) {
        /* Nothing owns it. For the root that means no root filesystem is
         * mounted, and standing there is still legal; for anything else the
         * directory does not exist. */
        if (target[1] != '\0') {
            (void)sink_error(sink, WASMOS_ERR_FS_NOT_FOUND);
            return 1;
        }
        if (g_req_chan && g_req_chan->result_max < 1u) {
            (void)sink_error(sink, WASMOS_ERR_CHAN_RESULT_TOO_LARGE);
            return 1;
        }
        state->mount = FS_MOUNT_ROOT;
        state->backend_endpoint = -1;
        state->cwd[0] = '/';
        state->cwd[1] = '\0';
        if (g_req_chan) {
            (void)sink_reply(sink, FS_IPC_RESP, 0, 1, 0, 0, state->cwd, 1u);
        } else {
            (void)sink_reply(sink, FS_IPC_RESP, 0, chdir_report_cwd(state, buffer_id), 0, 0, 0, 0);
        }
        return 1;
    }
    entry = pending_for_client(FSMGR_STEP_CHDIR_STAT, backend, sink, state->context_id);
    if (!entry) {
        return 1;
    }
    if (!g_req_chan) {
        entry->client_buffer = buffer_id;
    }
    /* A STAT that follows every symbolic link, the final one included, so the
     * record's path is the PHYSICAL directory once it is answered: the
     * working directory fs-manager keeps is the resolved path, as a kernel's
     * is, and a shell that wants the logical one keeps it itself. */
    str_copy(entry->path, sizeof(entry->path), target);
    rc = pending_resolve(entry, FSMGR_STEP_CHDIR_STAT, 0);
    if (rc != 0) {
        pending_abort(entry, (wasmos_error_code_t)rc);
    }
    return 1;
}

/* The STAT a CHDIR sent was answered: commit the target if it is a directory.
 * A client that ended meanwhile has no state left to commit it to. */
static void fsmgr_chdir_done(fsmgr_pending_t* entry, int32_t type, int32_t r0, int32_t mode) {
    fs_client_state_t* state;
    fsmgr_reply_sink_t sink;
    int32_t reported;

    if (type != FS_IPC_RESP) {
        /* The backend's reason, not a substituted one: NOT_FOUND reads very
         * differently from a backend that never answered. */
        pending_abort(entry, r0 < 0 ? (wasmos_error_code_t)r0 : WASMOS_ERR_FS_BACKEND_IPC);
        return;
    }
    /* The mode's type field is what distinguishes a directory from a file that
     * happens to exist at that path; NOT_DIR for a file the client tried to
     * stand in is the answer, and NOT_FOUND would be wrong. */
    if (((uint32_t)mode & S_IFMT) != S_IFDIR) {
        pending_abort(entry, WASMOS_ERR_FS_NOT_DIR);
        return;
    }
    state = entry->context >= 0 ? fsmgr_client_lookup(&g_clients, entry->context) : 0;
    if (!state || !sink_live(&entry->sink)) {
        pending_end(entry);
        return;
    }
    /* A channel client is told where it now stands in the result, and a
     * path its target cannot hold is refused BEFORE anything is committed,
     * as a plain-IPC client's buffer is below. */
    if (entry->from_chan) {
        reported = (int32_t)strlen(entry->path);
        if ((uint32_t)reported > entry->result_max) {
            pending_abort(entry, WASMOS_ERR_CHAN_RESULT_TOO_LARGE);
            return;
        }
        str_copy(state->cwd, sizeof(state->cwd), entry->path);
        state->mount = FS_MOUNT_BACKEND;
        state->backend_endpoint = entry->backend;
        sink = pending_take_sink(entry);
        pending_end(entry);
        (void)sink_reply(&sink, FS_IPC_RESP, 0, reported, 0, 0, state->cwd, (uint32_t)reported);
        return;
    }
    /* A client that lent WRITE is told where it now stands, and is told BEFORE
     * anything is committed: a link can make the physical path longer than the
     * one the client sent, and a buffer too small for it is refused with
     * SPAN_TOO_SMALL rather than leaving fs-manager somewhere the client was
     * never told. A client that lent only READ keeps its own idea and gets 0. */
    reported = 0;
    if (entry->client_buffer > 0 && state->context_id > 0 &&
        wasmos_xfer_buffer_lent_borrow(
            entry->client_buffer, state->context_id, WASMOS_BUFFER_GRANT_WRITE) > 0) {
        reported = (int32_t)strlen(entry->path);
        if (wasmos_xfer_buffer_write(
                entry->client_buffer, (const uint8_t*)entry->path, reported, 0) != 0) {
            pending_abort(entry, WASMOS_ERR_FS_SPAN_TOO_SMALL);
            return;
        }
    }
    /* Committed only now: a refused chdir leaves the client exactly where it
     * was, rather than somewhere the backend never confirmed. */
    str_copy(state->cwd, sizeof(state->cwd), entry->path);
    state->mount = FS_MOUNT_BACKEND;
    state->backend_endpoint = entry->backend;
    sink = pending_take_sink(entry);
    pending_end(entry);
    (void)sink_reply(&sink, FS_IPC_RESP, 0, reported, 0, 0, 0, 0);
}

/* Filesystem types fs-manager can place, and the driver implementing each.
 *
 * The module path is ABSOLUTE and names the root the module actually ships
 * under, because the two roots do not hold the same set: fs_tmpfs is in initfs
 * only, fs_sysfs on the ESP only, and fs_fat and fs_wfs in both. initfs is
 * preferred where both hold a module, since it is always present and needs no
 * disk; for fs_wfs it is required, because the system volume /wasmos is WFS and
 * a restarted fs_wfs@/wasmos cannot read its package from the volume it serves
 * (docs/architecture/42-system-volumes-and-search-paths.md, "The Bootstrap
 * Set").
 *
 * Naming the root rather than probing for it is deliberate. Probing meant
 * spawning under the first root and treating ANY failure as "wrong root", which
 * misreported every other cause: a spawn that failed for want of a process slot
 * came back as "/boot/system/drivers/fs_tmpfs.wap does not exist" -- a file that
 * is not supposed to exist, about a mount that failed for an unrelated reason.
 * It also cost a failed spawn and an alarming log line on every wfs mount. A
 * module that is not where this table says is a packaging error, and now says
 * so.
 *
 * `needs_source` says the filesystem has a device. Those drivers accept
 * `id=<canonical block id>`, so naming the volume is possible; requiring it is a
 * decision, not a limitation -- see handle_mount_req.
 *
 * `read_only` says the driver honours `ro=1`, refusing every write with
 * WASMOS_ERR_FS_READ_ONLY. A read-only mount of a type without it is refused
 * rather than placed writable. */
typedef struct {
    const char* type;
    const char* module;
    int32_t needs_source;
    int32_t read_only;
} fsmgr_fstype_t;

static const fsmgr_fstype_t g_fstypes[] = {
    {"tmpfs", "/init/system/drivers/fs_tmpfs.wap", 0, 0},
    {"fat", "/init/system/drivers/fs_fat.wap", 1, 1},
    {"wfs", "/init/system/drivers/fs_wfs.wap", 1, 0},
    {"sysfs", "/wasmos/system/drivers/fs_sysfs.wap", 0, 0},
};

/* Request ids of what fs-manager asks the supervisor and the process manager
 * about mounts: the supervisor's lookup and each unit's SUBMIT and RETRACT. They
 * are sent from the service endpoint, so they share no id space with the
 * discovery requests sent from the reply endpoint. */
#define FSMGR_SV_LOOKUP_REQUEST_ID 0x5F00
static int32_t g_sv_request_id = FSMGR_SV_LOOKUP_REQUEST_ID + 1;

/* Longest mount descriptor accepted. The descriptor's tokens become the
 * backend's startup arguments, of which libc keeps WASMOS_STARTUP_ARGS_MAX
 * bytes (wasmos/startup.h), so a longer one could not be delivered anyway. */
#define FSMGR_MOUNT_DESC_MAX 256

/* How long a mount waits for its backend to register once the supervisor has
 * accepted its unit. It spans the supervisor's first restarts of a backend that
 * fails to start; a mount not up by then is refused and its unit retracted. */
#define FSMGR_MOUNT_TIMEOUT_MS 15000

/* Copy the value of `key` out of a whitespace-separated `key=value` descriptor.
 *
 * Matches only at the start of a token, so `source=` cannot be found inside
 * `nosource=`. Returns 1 when the key is present and its value fits. */
static int32_t desc_token(const char* desc, const char* key, char* out, uint32_t out_cap) {
    uint32_t i = 0;
    uint32_t klen = 0;

    if (!desc || !key || !out || out_cap == 0u) {
        return 0;
    }
    out[0] = '\0';
    while (key[klen] != '\0') {
        klen++;
    }
    while (desc[i] != '\0') {
        uint32_t j = 0;
        while (desc[i] == ' ' || desc[i] == '\t') {
            i++;
        }
        if (desc[i] == '\0') {
            break;
        }
        if (strncmp(desc + i, key, klen) == 0) {
            i += klen;
            while (desc[i] != '\0' && desc[i] != ' ' && desc[i] != '\t') {
                if (j + 1u >= out_cap) {
                    /* Refuse rather than truncate: a shortened path or device id
                     * names something other than what the caller asked for. */
                    out[0] = '\0';
                    return 0;
                }
                out[j++] = desc[i++];
            }
            out[j] = '\0';
            return j > 0u ? 1 : 0;
        }
        while (desc[i] != '\0' && desc[i] != ' ' && desc[i] != '\t') {
            i++;
        }
    }
    return 0;
}

/* The `ro=` key of a mount descriptor (docs/architecture/18-filesystem-stack.md,
 * "Read-Only Mounts"): sets *read_only to 1 for `ro=1`, to 0 for `ro=0` or no
 * key. Returns 0, or WASMOS_ERR_FS_BAD_ARGS for any other value, an empty one
 * included, so a misspelt key never mounts a volume writable. */
static int32_t desc_read_only(const char* desc, int32_t* read_only) {
    uint32_t i = 0;

    *read_only = 0;
    while (desc[i] != '\0') {
        while (desc[i] == ' ' || desc[i] == '\t') {
            i++;
        }
        if (strncmp(desc + i, "ro=", 3) == 0) {
            const char v = desc[i + 3u];
            const char end = v != '\0' ? desc[i + 4u] : 'x';
            if ((v != '0' && v != '1') || (end != '\0' && end != ' ' && end != '\t')) {
                return WASMOS_ERR_FS_BAD_ARGS;
            }
            *read_only = v == '1';
            return 0;
        }
        while (desc[i] != '\0' && desc[i] != ' ' && desc[i] != '\t') {
            i++;
        }
    }
    return 0;
}

static const fsmgr_fstype_t* fsmgr_fstype_find(const char* type) {
    for (uint32_t i = 0; i < sizeof(g_fstypes) / sizeof(g_fstypes[0]); ++i) {
        if (strcmp(g_fstypes[i].type, type) == 0) {
            return &g_fstypes[i];
        }
    }
    return 0;
}

/* A mount request waiting on its backend.
 *
 * ONE at a time. A second MOUNT while this is occupied is refused
 * WASMOS_ERR_FS_MOUNT_PENDING, final for that request: nothing retries it, and
 * a later MOUNT may succeed (abi/errors.yaml). */
typedef struct {
    int32_t in_use;
    int32_t client;
    int32_t request_id;
    const char* module;
    char mount[FSMGR_MOUNT_PATH_MAX];
    char args[FSMGR_MOUNT_DESC_MAX];
    /* The unit submitted for it; NULL until the supervisor is known. */
    fsmgr_unit_t* unit;
    /* The supervisor accepted the unit; the reply waits for its backend to
     * register, until deadline_ms. */
    int32_t awaiting_backend;
    uint32_t deadline_ms;
} fsmgr_pending_mount_t;

static fsmgr_pending_mount_t g_pending_mount;
/* The units fs-manager submitted (fs_manager_units.h). */
static fsmgr_unit_t g_units[FSMGR_UNIT_CAP];
/* The supervisor's endpoint, from the one lookup sent at startup; -1 until it is
 * answered, and for good when it fails. */
static int32_t g_supervisor_endpoint = -1;
static int32_t g_supervisor_lookup_done = 0;

/* The main loop's clock: read once per turn of the loop, at the first use after
 * fsmgr_clock_turn, and the same for every deadline that turn sets or tests. A
 * turn begins after the loop's park returns and never blocks, so the reading is at
 * most one turn's work old; deadlines are hundreds of milliseconds and up. */
static uint32_t g_turn_now_ms;
static int g_turn_now_valid;

static void fsmgr_clock_turn(void) {
    g_turn_now_valid = 0;
}

static uint32_t fsmgr_now_ms(void) {
    if (!g_turn_now_valid) {
        g_turn_now_ms = (uint32_t)wasmos_sched_ticks() * (1000u / WASMOS_SCHED_TICK_HZ);
        g_turn_now_valid = 1;
    }
    return g_turn_now_ms;
}

/* Look the supervisor up WITHOUT waiting; the answer reaches the main loop
 * (fsmgr_on_supervisor_lookup). Sent once: the supervisor registers its name
 * before it spawns fs-manager and is never restarted, so the one answer stands. */
static void fsmgr_lookup_supervisor(void) {
    int32_t name[4];
    wasmos_ipc_pack_name16("supervisor", name);
    if (wasmos_ipc_send(g_proc_endpoint,
                        g_fs_endpoint,
                        SVC_IPC_LOOKUP_REQ,
                        FSMGR_SV_LOOKUP_REQUEST_ID,
                        name[0],
                        name[1],
                        name[2],
                        name[3]) != 0) {
        log_msg("[fs-manager] supervisor lookup could not be sent; mounts are refused\n");
        g_supervisor_lookup_done = 1;
    }
}

/* Send `type` about `unit` to the supervisor from the service endpoint, with
 * `desc` staged in a buffer fs-manager owns and lends the supervisor READ. The
 * request id and the buffer are recorded on the unit; the answer reaches the
 * main loop (fsmgr_on_supervisor_reply), which releases the buffer. Returns 0,
 * or a negative packed code with nothing outstanding. */
static int32_t fsmgr_supervisor_send(fsmgr_unit_t* unit, int32_t type, const void* desc,
                                     int32_t size) {
    int32_t bid;
    if (g_supervisor_endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    bid = wasmos_xfer_stage(desc, size);
    if (bid < 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    if (wasmos_xfer_buffer_borrow(g_supervisor_endpoint, bid, WASMOS_BUFFER_GRANT_READ) < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_BUFFER;
    }
    unit->request_id = g_sv_request_id++;
    if (wasmos_ipc_send(
            g_supervisor_endpoint, g_fs_endpoint, type, unit->request_id, bid, 0, size, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_BACKEND_IPC;
    }
    unit->buffer_id = bid;
    return 0;
}

/* Answer the unmount waiting on `unit`, if one is. */
static void fsmgr_unit_answer_unmount(fsmgr_unit_t* unit) {
    if (unit->client >= 0) {
        (void)reply_to_client(
            unit->client, FSMGR_IPC_UNMOUNT_RESP, unit->client_request_id, 0, 0, 0, 0);
    }
}

/* Withdraw `unit` from the supervisor (SUPERVISOR_IPC_RETRACT_REQ). Its answer
 * decides the unmount waiting on it (fsmgr_on_supervisor_reply). A retraction
 * that cannot be sent is tried again shortly: the supervisor still holds the
 * unit, and with it the name and the path. */
static void fsmgr_unit_retract(fsmgr_unit_t* unit) {
    static wasmos_supervisor_unit_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = SUPERVISOR_UNIT_DESC_VERSION;
    desc.name_len = (uint32_t)strlen(unit->name);
    str_copy(desc.name, sizeof(desc.name), unit->name);
    unit->state = FSMGR_UNIT_RETRACTING;
    if (fsmgr_supervisor_send(unit, SUPERVISOR_IPC_RETRACT_REQ, &desc, (int32_t)sizeof(desc)) !=
        0) {
        fsmgr_unit_retract_unsent(unit, fsmgr_now_ms());
    }
}

/* Take over the answer of an unmount whose quiesce is still unanswered, when
 * its deadline passes: the record is ended, so a late DONE completes nothing,
 * and the unit answers the client once it is retracted. */
static void fsmgr_unit_take_unmount(fsmgr_unit_t* unit) {
    for (fsmgr_pending_t* entry = g_pending.live; entry; entry = entry->next) {
        if (entry->step == FSMGR_STEP_UNMOUNT && entry->backend == unit->backend &&
            !entry->aborting) {
            const fsmgr_reply_sink_t sink = pending_take_sink(entry);
            unit->client = sink_ipc_endpoint(&sink);
            unit->client_request_id = sink.request_id;
            pending_cancel_or_end(entry, WASMOS_TIMEOUT);
            break;
        }
    }
    unit->quiesced = 1;
}

/* Retract every unmounted unit whose backend has ended, or whose deadline has
 * passed.
 *
 * Waiting for the end is what frees the unit's name for the next mount at that
 * path: the supervisor keeps a retracted unit's name until its instance has
 * ended. It always has by the time fs-manager sees the endpoint ownerless,
 * because the kernel posts the supervisor's exit notice before it releases the
 * process's endpoints, and the supervisor reads that notice and this request
 * from one queue, in order. The backend ends itself after an unmount's quiesce;
 * one that does not is killed by the retraction once the deadline passes. */
static void fsmgr_units_retire(void) {
    uint32_t now = fsmgr_now_ms();
    for (uint32_t i = 0; i < FSMGR_UNIT_CAP; ++i) {
        fsmgr_unit_t* unit = &g_units[i];
        int32_t alive;
        if (unit->state != FSMGR_UNIT_RETIRING && unit->state != FSMGR_UNIT_ENDING) {
            continue;
        }
        alive = wasmos_ipc_endpoint_owner(unit->backend) >= 0;
        switch (fsmgr_unit_due(unit, now, alive)) {
        case FSMGR_UNIT_DO_RETRACT:
            if (!unit->quiesced) {
                printf("[fs-manager] unmount: %s did not quiesce in time\n", unit->name);
                fsmgr_unit_take_unmount(unit);
            }
            fsmgr_unit_retract(unit);
            break;
        case FSMGR_UNIT_DO_ANSWER:
            fsmgr_unit_answer_unmount(unit);
            fsmgr_unit_release(unit);
            break;
        default:
            break;
        }
    }
}

static void fsmgr_mount_pending_clear(void) {
    g_pending_mount.in_use = 0;
    g_pending_mount.unit = 0;
    g_pending_mount.awaiting_backend = 0;
}

static void fsmgr_mount_pending_fail(wasmos_error_code_t code) {
    int32_t client = g_pending_mount.client;
    int32_t request_id = g_pending_mount.request_id;
    fsmgr_mount_pending_clear();
    send_fs_error(client, request_id, code);
}

/* Answers the pending mount once its backend is in the table, with the
 * backend's pid; called when the supervisor accepts the unit and after every
 * registration. */
static void fsmgr_mount_pending_complete(void) {
    int32_t client = g_pending_mount.client;
    int32_t request_id = g_pending_mount.request_id;
    int32_t pid = 0;
    if (!g_pending_mount.in_use || !g_pending_mount.awaiting_backend ||
        !fsmgr_mount_exists(g_pending_mount.mount)) {
        return;
    }
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (g_backends[i].in_use && strcmp(g_backends[i].mount_path, g_pending_mount.mount) == 0) {
            pid = g_backends[i].pid;
        }
    }
    fsmgr_mount_pending_clear();
    (void)reply_to_client(client, FSMGR_IPC_MOUNT_RESP, request_id, 0, pid, 0, 0);
}

/* A pending mount whose backend did not register in time is refused, and its
 * unit retracted so that nothing keeps restarting a backend nobody waits for. */
static void fsmgr_mount_pending_expire(void) {
    fsmgr_unit_t* unit = g_pending_mount.unit;
    if (!g_pending_mount.in_use || !g_pending_mount.awaiting_backend ||
        !fsmgr_deadline_passed(fsmgr_now_ms(), g_pending_mount.deadline_ms)) {
        return;
    }
    printf("[fs-manager] mount %s: its backend did not register\n", g_pending_mount.mount);
    fsmgr_mount_pending_fail(WASMOS_ERR_FS_NOT_READY);
    if (unit && unit->state == FSMGR_UNIT_HELD) {
        unit->client = -1;
        fsmgr_unit_retract(unit);
    }
}

/* Milliseconds until the nearest deadline a mount or an unmount waits on, or -1
 * when none does. The main loop bounds its wait with it, since nothing else
 * wakes it when a backend simply never arrives or never ends. */
/* Answer every request of the process manager's past FSMGR_PM_REQUEST_TIMEOUT_MS
 * with WASMOS_TIMEOUT (doc 33, "The Process Manager"). The answer and the mark
 * come BEFORE the cancel, because the cancel runs the submission's callback
 * inside it for a request still waiting and for one admitted without a target
 * range: the callback finds the record answered and only frees it, so exactly
 * one answer reaches the process manager. A timed-out CLOSE frees the process
 * manager's descriptor slot here, so a backend that never answers cannot use
 * up its slots; when the cancel took that CLOSE out of the backlog, the
 * backend never saw it, and its descriptor is closed for nobody instead. */
static void fsmgr_pm_time_out(fsmgr_pending_t* entry) {
    fsmgr_reply_sink_t sink = pending_take_sink(entry);
    const int closing = entry->type == FS_IPC_CLOSE_REQ && entry->fd >= 0;
    const int32_t backend = entry->backend;
    const int32_t backend_fd = entry->fd;
    fs_client_state_t* state =
        entry->context >= 0 ? fsmgr_client_lookup(&g_clients, entry->context) : 0;
    fsmgr_sub_t* sub = entry->sub;

    fsmgr_pending_answered(&g_pending, entry);
    if (closing && entry->client_fd >= 0 && state) {
        fsmgr_client_fd_close(state, entry->client_fd);
    }
    (void)sink_error(&sink, WASMOS_TIMEOUT);
    if (!sub) {
        pending_end(entry);
        return;
    }
    if (fsmgr_link_cancel(sub) && closing) {
        pending_discard_close(backend, backend_fd);
    }
}

static void fsmgr_pm_deadlines(void) {
    fsmgr_pending_t* entry;
    while ((entry = fsmgr_pending_next_overdue(&g_pending, fsmgr_now_ms())) != 0) {
        fsmgr_pm_time_out(entry);
    }
}

static int32_t fsmgr_next_deadline_ms(void) {
    uint32_t now = fsmgr_now_ms();
    int32_t best = -1;
    if (g_pending_mount.in_use && g_pending_mount.awaiting_backend) {
        int32_t left = (int32_t)(g_pending_mount.deadline_ms - now);
        best = left > 0 ? left : 0;
    }
    for (uint32_t i = 0; i < FSMGR_UNIT_CAP; ++i) {
        if (g_units[i].state == FSMGR_UNIT_RETIRING || g_units[i].state == FSMGR_UNIT_ENDING) {
            int32_t left = (int32_t)(g_units[i].deadline_ms - now);
            left = left > 0 ? left : 0;
            if (best < 0 || left < best) {
                best = left;
            }
        }
    }
    uint32_t pm_deadline = 0;
    if (fsmgr_pending_next_deadline(&g_pending, now, &pm_deadline)) {
        int32_t left = (int32_t)(pm_deadline - now);
        left = left > 0 ? left : 0;
        if (best < 0 || left < best) {
            best = left;
        }
    }
    return best;
}

/* Submit the pending mount's backend to the supervisor as a unit
 * (SUPERVISOR_IPC_SUBMIT_REQ), named for the mount and restart=on-failure, with
 * the mount's arguments as its startup arguments. The answer reaches the main
 * loop (fsmgr_on_supervisor_reply).
 *
 * Not waiting is the whole point. The supervisor spawns the backend through the
 * process manager, which READS the module through fs-manager, so an fs-manager
 * that blocked on any part of this would be the one service unable to answer.
 *
 * A unit already recorded for the path refuses the mount as BUSY: its backend is
 * restarting, or the previous mount there is still being retracted. A full
 * unit table refuses it WASMOS_NOMEM.
 *
 * TODO(#1181): the unit table is fixed at FSMGR_UNIT_CAP, so a MOUNT past it
 * is refused NOMEM although nothing else stops it. */
static void fsmgr_mount_submit(void) {
    static wasmos_supervisor_submit_desc_t desc;
    char name[SUPERVISOR_UNIT_NAME_MAX + 1];
    fsmgr_unit_t* unit;
    int32_t rc;

    if (g_supervisor_endpoint < 0) {
        fsmgr_mount_pending_fail(WASMOS_ERR_FS_NOT_READY);
        return;
    }
    rc = fsmgr_unit_name(g_pending_mount.module, g_pending_mount.mount, name, sizeof(name));
    if (rc < 0) {
        fsmgr_mount_pending_fail((wasmos_error_code_t)rc);
        return;
    }
    memset(&desc, 0, sizeof(desc));
    desc.version = SUPERVISOR_SUBMIT_DESC_VERSION;
    rc = fsmgr_unit_spec(
        name, g_pending_mount.module, g_pending_mount.args, desc.spec, sizeof(desc.spec));
    if (rc < 0) {
        fsmgr_mount_pending_fail((wasmos_error_code_t)rc);
        return;
    }
    desc.spec_len = (uint32_t)rc;
    unit = fsmgr_unit_claim(g_units, FSMGR_UNIT_CAP, name, g_pending_mount.mount, &rc);
    if (!unit) {
        fsmgr_mount_pending_fail((wasmos_error_code_t)rc);
        return;
    }
    rc = fsmgr_supervisor_send(unit, SUPERVISOR_IPC_SUBMIT_REQ, &desc, (int32_t)sizeof(desc));
    if (rc != 0) {
        fsmgr_unit_release(unit);
        fsmgr_mount_pending_fail((wasmos_error_code_t)rc);
        return;
    }
    g_pending_mount.unit = unit;
}

/* The process manager answered the supervisor's lookup. A mount that arrived
 * before it is submitted now. */
static void fsmgr_on_supervisor_lookup(int32_t endpoint) {
    g_supervisor_lookup_done = 1;
    if ((uint32_t)endpoint == 0xFFFFFFFFu || endpoint < 0) {
        log_msg("[fs-manager] no supervisor registered; mounts are refused\n");
    } else {
        g_supervisor_endpoint = endpoint;
    }
    if (g_pending_mount.in_use && !g_pending_mount.unit) {
        fsmgr_mount_submit();
    }
}

/* The supervisor answered a unit's SUBMIT or RETRACT; `code` is its packed code
 * on a refusal. The supervisor has copied the request before it answers, so the
 * buffer is released here, which also revokes its loan.
 *
 * An accepted SUBMIT holds the unit, and the pending mount then waits for the
 * backend to register; a refused one fails the mount with the supervisor's code.
 * A RETRACT's answer decides the unmount waiting on it (fsmgr_unit_retracted):
 * it is answered at once when no instance was left to kill or the unit was
 * already gone, after the killed instance has ended otherwise, and with the
 * supervisor's refusal -- keeping the unit, which the supervisor still holds --
 * when it was refused. */
static void fsmgr_on_supervisor_reply(int32_t type, int32_t request_id, int32_t code,
                                      int32_t pid_killed) {
    fsmgr_unit_t* unit = fsmgr_unit_by_request(g_units, FSMGR_UNIT_CAP, request_id);
    if (!unit) {
        return;
    }
    if (unit->buffer_id >= 0) {
        (void)wasmos_xfer_buffer_release(unit->buffer_id);
        unit->buffer_id = -1;
    }
    if (unit->state == FSMGR_UNIT_SUBMITTING) {
        int32_t pending = g_pending_mount.in_use && g_pending_mount.unit == unit;
        if (type != SUPERVISOR_IPC_RESP) {
            printf("[fs-manager] the supervisor refused %s\n", unit->name);
            fsmgr_unit_release(unit);
            if (pending) {
                fsmgr_mount_pending_fail((wasmos_error_code_t)code);
            }
            return;
        }
        unit->state = FSMGR_UNIT_HELD;
        if (pending) {
            g_pending_mount.awaiting_backend = 1;
            g_pending_mount.deadline_ms = fsmgr_now_ms() + FSMGR_MOUNT_TIMEOUT_MS;
            fsmgr_mount_pending_complete();
        }
        return;
    }
    switch (
        fsmgr_unit_retracted(unit, type == SUPERVISOR_IPC_RESP, code, pid_killed, fsmgr_now_ms())) {
    case FSMGR_UNIT_DO_ANSWER:
        fsmgr_unit_answer_unmount(unit);
        fsmgr_unit_release(unit);
        break;
    case FSMGR_UNIT_DO_REFUSE:
        printf("[fs-manager] the supervisor refused to retract %s\n", unit->name);
        if (unit->client >= 0) {
            send_fs_error(unit->client, unit->client_request_id, (wasmos_error_code_t)unit->result);
            unit->client = -1;
        }
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------- backend links */

/* A backend's identity from its BACKEND_INFO answer, held on its link until
 * the mount is published (fsmgr_publish). */
typedef struct {
    int32_t kind;
    int32_t fs_type;
    int32_t pid;
    char mount[FSMGR_MOUNT_PATH_MAX];
    char source[BLOCK_DESCRIPTOR_ID_MAX];
} fsmgr_backend_ident_t;

/* The class request ids discovery sends from g_reply_endpoint. */
#define FSMGR_DISCOVER_SUBSCRIBE_ID 3
#define FSMGR_DISCOVER_LOOKUP_ID 4
/* Providers one class lookup lists; a larger answer is truncated, and every
 * provider is also sighted by its ADD event. */
#define FSMGR_DISCOVER_ENTRIES 16

/* Discovery's progress: a request owed to the process manager because its
 * endpoint was full, or outstanding with a buffer lent. */
typedef enum {
    FSMGR_DISCOVER_IDLE = 0,
    FSMGR_DISCOVER_SUBSCRIBE_OWED,
    FSMGR_DISCOVER_SUBSCRIBING,
    FSMGR_DISCOVER_LOOKUP_OWED,
    FSMGR_DISCOVER_LOOKING_UP,
    FSMGR_DISCOVER_DONE,
} fsmgr_discover_state_t;

static fsmgr_discover_state_t g_discover = FSMGR_DISCOVER_IDLE;
static int32_t g_discover_buffer = -1;

/* The BACKEND_INFO answer on the control channel: reply {kind, fs_type,
 * name_len, source_len}, the mount name then the device id as the result
 * (doc 33, "Request payloads").
 *
 * A backend that names no mount is not registered: nothing else knows where it
 * belongs, so there is no default to fall back to; its link is failed, and its
 * endpoint is not opened again. A device id is OPTIONAL -- a memory-backed
 * filesystem has none -- and is diagnostic: losing it costs a column in
 * `mount`, not a mount. */
static void fsmgr_backend_info_cb(void* user, int32_t status, const uint32_t reply[4],
                                  const uint8_t* result, uint32_t result_length) {
    fsmgr_link_t* link = (fsmgr_link_t*)user;
    fsmgr_backend_ident_t* ident = (fsmgr_backend_ident_t*)link->user;
    static char reported[FSMGR_MOUNT_PATH_MAX];
    uint32_t name_len = reply[2];
    uint32_t source_len = reply[3];

    if (!ident) {
        return;
    }
    if (status != 0) {
        printf("[fs-manager] backend endpoint %u did not answer BACKEND_INFO: %s\n",
               (unsigned)link->endpoint,
               wasmos_strerror((wasmos_error_code_t)status));
        fsmgr_link_fail(link, status);
        return;
    }
    if (name_len == 0u || name_len >= sizeof(reported) || name_len > result_length) {
        printf("[fs-manager] backend named no mount; not registered\n");
        fsmgr_link_fail(link, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    memcpy(reported, result, name_len);
    reported[name_len] = '\0';
    if (!fsmgr_mount_path_from_reported(reported, ident->mount, (uint32_t)sizeof(ident->mount))) {
        printf("[fs-manager] backend reported no usable mount path; not registered\n");
        fsmgr_link_fail(link, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    ident->kind = (int32_t)reply[0];
    ident->fs_type = (int32_t)reply[1];
    ident->source[0] = '\0';
    if (source_len > 0u && source_len < sizeof(ident->source) &&
        name_len + source_len <= result_length) {
        memcpy(ident->source, result + name_len, source_len);
        ident->source[source_len] = '\0';
    }
    (void)fsmgr_link_open_rest(link);
}

/* Publish the mount of the backend at `endpoint`: register it from its
 * identity, publish it under /sys, answer the mount waits and the pending
 * mount it satisfies, and make the mount points the new filesystem covers. Its
 * own mount point exists already (fsmgr_on_link_event). */
static void fsmgr_publish(int32_t endpoint) {
    fsmgr_link_t* link = fsmgr_link_find(&g_links, (uint32_t)endpoint);
    fsmgr_backend_ident_t* ident = link ? (fsmgr_backend_ident_t*)link->user : 0;

    if (!ident || link->state != FSMGR_LINK_UP) {
        return;
    }
    fsmgr_apply_backend_info(endpoint, ident->kind, ident->fs_type, ident->mount, ident->source);
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (g_backends[i].in_use && g_backends[i].endpoint == endpoint) {
            g_backends[i].pid = ident->pid;
            fsmgr_sysfs_publish(&g_backends[i]);
        }
    }
    /* The table changed, so the mount points may be incomplete: an earlier
     * backend's point could not be made until the filesystem covering it
     * registered. */
    fsmgr_ensure_mount_points();
    fsmgr_mount_waits_fire();
    fsmgr_mount_pending_complete();
}

/* Defined with the rest of the deferred-reply handling, below the request
 * handlers whose records it completes. */
static void fsmgr_pending_fail_backend(int32_t backend);
static void fsmgr_unmount_quiesce(int32_t backend);

/* What a backend's link reports (fs_manager_link.h). */
static void fsmgr_on_link_event(void* user, fsmgr_link_t* link, fsmgr_link_event_t ev,
                                int32_t status) {
    fsmgr_backend_ident_t* ident = (fsmgr_backend_ident_t*)link->user;
    (void)user;
    switch (ev) {
    case FSMGR_LINK_EV_CONTROL_UP: {
        int32_t rc = 0;
        if (!fsmgr_link_submit(link,
                               FSMGR_LINK_CONTROL,
                               FSMGR_IPC_BACKEND_INFO_REQ,
                               0,
                               0,
                               (uint32_t)(FSMGR_MOUNT_PATH_MAX + BLOCK_DESCRIPTOR_ID_MAX),
                               0,
                               0,
                               fsmgr_backend_info_cb,
                               link,
                               &rc)) {
            fsmgr_link_fail(link, rc);
        }
        break;
    }
    case FSMGR_LINK_EV_UP:
        /* The mount point is made before the mount is published, so no
         * request can observe the mount while a listing of its parent misses
         * it (doc 33, "Mount and unmount order"). */
        fsmgr_mount_point_make(ident ? ident->mount : 0, (int32_t)link->endpoint);
        break;
    case FSMGR_LINK_EV_FAILED:
        printf("[fs-manager] backend endpoint %u: channel open failed: %s\n",
               (unsigned)link->endpoint,
               wasmos_strerror((wasmos_error_code_t)status));
        /* The mount this backend named is never published: a MOUNT and every
         * MOUNT_WAIT waiting for it are answered now (doc 33, "An open that
         * fails"). A control open that failed named no path; a MOUNT waiting
         * for that backend ends at its deadline. */
        if (ident && ident->mount[0]) {
            if (g_pending_mount.in_use && g_pending_mount.awaiting_backend &&
                strcmp(g_pending_mount.mount, ident->mount) == 0) {
                fsmgr_mount_pending_fail(WASMOS_ERR_FS_NO_BACKEND);
            }
            fsmgr_mount_waits_fail(ident->mount, WASMOS_ERR_FS_NO_BACKEND);
        }
        break;
    case FSMGR_LINK_EV_IDLE:
        fsmgr_unmount_quiesce((int32_t)link->endpoint);
        break;
    case FSMGR_LINK_EV_SLOW_OPEN:
        printf("[fs-manager] backend endpoint %u has not accepted its channels in %u ms\n",
               (unsigned)link->endpoint,
               (unsigned)FSMGR_LINK_OPEN_LOG_MS);
        break;
    }
}

static uint32_t fsmgr_link_now(void* user) {
    (void)user;
    return fsmgr_now_ms();
}

static void fsmgr_on_close_refused(void* user, fsmgr_link_t* link, uint32_t backend_fd,
                                   int32_t status) {
    (void)user;
    printf("[fs-manager] backend endpoint %u refused an ended client's close of fd %u: %s\n",
           (unsigned)link->endpoint,
           (unsigned)backend_fd,
           wasmos_strerror((wasmos_error_code_t)status));
}

static const fsmgr_link_ops_t g_link_ops = {
    fsmgr_on_link_event,
    fsmgr_link_now,
    fsmgr_on_close_refused,
};

/* A provider of FSMGR_BACKEND_CLASS was sighted, by the class lookup or by its
 * ADD event: open its channels, once per endpoint (fsmgr_link_sight). The
 * answer to BACKEND_INFO on the control channel names its mount, and the
 * mount is published once every channel is open (fsmgr_on_link_event). */
static void fsmgr_backend_sight(int32_t backend_endpoint, int32_t pid) {
    int32_t rc = 0;
    fsmgr_link_t* link;
    fsmgr_backend_ident_t* ident;

    if (backend_endpoint < 0) {
        return;
    }
    if (fsmgr_link_find(&g_links, (uint32_t)backend_endpoint)) {
        (void)fsmgr_link_sight(&g_links, (uint32_t)backend_endpoint, pid, &rc);
        return;
    }
    ident = (fsmgr_backend_ident_t*)calloc(1, sizeof(*ident));
    if (!ident) {
        printf("[fs-manager] no memory to open backend %d; not registered\n",
               (int)backend_endpoint);
        return;
    }
    ident->pid = pid;
    link = fsmgr_link_sight(&g_links, (uint32_t)backend_endpoint, pid, &rc);
    if (!link) {
        free(ident);
        printf("[fs-manager] no memory to open backend %d; not registered\n",
               (int)backend_endpoint);
        return;
    }
    link->user = ident;
    if (rc != 0) {
        printf("[fs-manager] backend endpoint %d: channel open refused: %s\n",
               (int)backend_endpoint,
               wasmos_strerror((wasmos_error_code_t)rc));
    }
}

/* Close a released client's file at its backend: an induced CLOSE on the
 * backend's control channel (fsmgr_link_close_fd). A backend that is gone took
 * the file with it. */
static void fsmgr_release_close(void* user, int32_t backend_endpoint, int32_t backend_fd) {
    (void)user;
    pending_discard_close(backend_endpoint, backend_fd);
}

/* Release the state held for `context_id`, whose process has ended.
 *
 * Driven by WASMOS_IPC_HANGUP, which the kernel delivers when a process that had
 * sent to this endpoint -- or that the process manager watched for it, because
 * fs-manager holds a copied working directory for it -- has ended. Scoped by
 * construction: this service hears about its own clients and nothing else, and
 * there is nothing to subscribe to.
 *
 * Its working directory is dropped and its slot freed at once; its open files
 * are closed on their backends by induced CLOSEs, at most
 * FSMGR_RELEASE_CLOSES_MAX in flight per backend and the rest queued. */
static void fsmgr_release_client(int32_t context_id) {
    fsmgr_client_release(&g_clients, context_id, fsmgr_release_close, 0);
}

/* Forget every cached reference to `endpoint` in the client table.
 *
 * fs_client_state_t caches the backend serving its working directory, and an fd
 * records the backend that issued it. Both outlive the backend if nothing clears
 * them, and a stale endpoint is worse than an absent one: forwarding to it either
 * reaches whatever reused the id or fails with a transport error that says
 * nothing about the mount having gone. Clearing the cache is enough for the cwd,
 * because an unset cache is answered by routing; an fd cannot be re-derived, so
 * it is released and the client's next use of it is a clean BAD_FD.
 *
 * Applies to a provider that DIED as much as to one that was unmounted -- the
 * table entry goes either way, and the caches have to follow it. */
static void fsmgr_forget_backend_in_clients(int32_t endpoint) {
    fs_client_chunk_t* chunk = g_clients.chunks;

    while (chunk) {
        for (uint32_t i = 0; i < chunk->used; ++i) {
            fs_client_state_t* state = &chunk->slots[i];
            if (!state->in_use) {
                continue;
            }
            if (state->backend_endpoint == endpoint) {
                state->mount = FS_MOUNT_ROOT;
                state->backend_endpoint = -1;
            }
            for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
                if (state->fds[f].in_use && state->fds[f].backend_endpoint == endpoint) {
                    state->fds[f].in_use = 0;
                    state->fds[f].backend_endpoint = -1;
                    state->fds[f].backend_fd = -1;
                }
            }
        }
        chunk = chunk->next;
    }
}

/* Why `mount_path` cannot be unmounted yet, or WASMOS_ERR_NONE when it can.
 *
 * Four things count as standing in a mount, and all four are the namespace
 * saying someone is still there rather than a shortage to retry:
 *
 *  - a DEEPER mount inside it. Removing the outer one first would leave the
 *    inner one addressable only through a path whose prefix no longer routes.
 *    This is also what normally makes "/" unremovable, since every other mount
 *    is inside it.
 *  - an OPEN FILE on it. The fd names a backend that would stop existing, and
 *    the client cannot re-derive it.
 *  - an ended client's file whose CLOSE is still owed to it
 *    (fsmgr_link_closes_owed): that file is open on the backend until the
 *    CLOSE is answered.
 *  - a client whose WORKING DIRECTORY is under it, which is the same rule Linux
 *    applies. The requesting client counts: `umount .` refuses, and so does
 *    unmounting the directory the shell is standing in.
 *
 * The working-directory rule is sound only because every entry this walks
 * belongs to a live process: WASMOS_IPC_HANGUP releases a client's state when its
 * process ends (fsmgr_release_client). A directory left behind by an exited
 * process would refuse the unmount forever -- one `cat` run inside a mount would
 * make it permanently unremovable. That covers a client that never sent
 * fs-manager anything too: a child whose directory the process manager copied
 * (FSMGR_IPC_CLONE_CWD) is released through the watch the process manager
 * registers for it (ipc_context_watch).
 */
static wasmos_error_code_t fsmgr_mount_busy_reason(const fs_backend_t* mount) {
    fs_client_chunk_t* chunk = g_clients.chunks;

    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (!g_backends[i].in_use || &g_backends[i] == mount) {
            continue;
        }
        if (fsmgr_path_is_within(mount->mount_path, g_backends[i].mount_path)) {
            return WASMOS_ERR_FS_MOUNT_BUSY;
        }
    }
    if (fsmgr_link_closes_owed(fsmgr_link_find(&g_links, (uint32_t)mount->endpoint)) != 0u) {
        return WASMOS_ERR_FS_MOUNT_BUSY;
    }
    while (chunk) {
        for (uint32_t i = 0; i < chunk->used; ++i) {
            fs_client_state_t* state = &chunk->slots[i];
            if (!state->in_use) {
                continue;
            }
            if (fsmgr_path_is_within(mount->mount_path, state->cwd)) {
                return WASMOS_ERR_FS_MOUNT_BUSY;
            }
            for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
                if (state->fds[f].in_use && state->fds[f].backend_endpoint == mount->endpoint) {
                    return WASMOS_ERR_FS_MOUNT_BUSY;
                }
            }
        }
        chunk = chunk->next;
    }
    return WASMOS_ERR_NONE;
}

/* Drop a backend that left its class (provider died / unregistered) or ended:
 * take it out of the namespace, take its link down, and fail the requests it
 * held between steps. A request with a submission outstanding ends in that
 * submission's callback, which the link's going down runs. */
static void fsmgr_backend_remove(int32_t backend_endpoint) {
    fsmgr_link_t* link = fsmgr_link_find(&g_links, (uint32_t)backend_endpoint);
    for (uint32_t i = 0; i < FS_BACKEND_CAP; ++i) {
        if (g_backends[i].in_use && g_backends[i].endpoint == backend_endpoint) {
            fsmgr_sysfs_retire(&g_backends[i]);
            g_backends[i].in_use = 0;
        }
    }
    fsmgr_forget_backend_in_clients(backend_endpoint);
    if (link) {
        free(link->user);
        link->user = 0;
        fsmgr_link_down(link);
    }
    fsmgr_pending_fail_backend(backend_endpoint);
}

/* Send the discovery request owed to the process manager from g_reply_endpoint,
 * WITHOUT waiting: subscribe to FSMGR_BACKEND_CLASS first, so a backend that
 * registers between the two still fires an ADD event, then look the class up,
 * which captures the current set (and rebuilds it after an fs-manager
 * restart). Each answer reaches the main loop (fsmgr_on_discovery). A
 * provider sighted twice is opened once (fsmgr_backend_sight).
 *
 * fs-manager owns the buffer each request lends: the class name in, the
 * lookup's entries out; released when the answer arrives. A full endpoint
 * leaves the request owed, and the main loop turns again shortly
 * (FSMGR_DISCOVERY_RETRY_MS); any other failure ends discovery, and the
 * backends are then sighted by their ADD events alone. */
static void fsmgr_discover_pump(void) {
    char cn[WASMOS_SVC_CLASS_MAX];
    int32_t rc;
    int lookup;

    if (g_discover != FSMGR_DISCOVER_SUBSCRIBE_OWED && g_discover != FSMGR_DISCOVER_LOOKUP_OWED) {
        return;
    }
    lookup = g_discover == FSMGR_DISCOVER_LOOKUP_OWED;
    if (g_discover_buffer < 0) {
        int32_t size = lookup ? (int32_t)(FSMGR_DISCOVER_ENTRIES * sizeof(svc_class_entry_t))
                              : (int32_t)sizeof(cn);
        if (size < (int32_t)sizeof(cn)) {
            size = (int32_t)sizeof(cn);
        }
        str_copy(cn, sizeof(cn), FSMGR_BACKEND_CLASS);
        g_discover_buffer = wasmos_xfer_buffer_acquire(size);
        if (g_discover_buffer < 0 ||
            wasmos_xfer_buffer_write(g_discover_buffer, cn, (int32_t)strlen(cn) + 1, 0) != 0) {
            log_msg("[fs-manager] class discovery could not stage its request\n");
            if (g_discover_buffer >= 0) {
                (void)wasmos_xfer_buffer_release(g_discover_buffer);
            }
            g_discover_buffer = -1;
            g_discover = FSMGR_DISCOVER_DONE;
            return;
        }
    }
    if (lookup) {
        rc = wasmos_ipc_send(g_proc_endpoint,
                             g_reply_endpoint,
                             SVC_IPC_LOOKUP_CLASS_REQ,
                             FSMGR_DISCOVER_LOOKUP_ID,
                             g_discover_buffer,
                             FSMGR_DISCOVER_ENTRIES,
                             0,
                             0);
    } else {
        rc = wasmos_ipc_send(g_proc_endpoint,
                             g_reply_endpoint,
                             SVC_IPC_SUBSCRIBE_CLASS_REQ,
                             FSMGR_DISCOVER_SUBSCRIBE_ID,
                             g_fs_endpoint,
                             g_discover_buffer,
                             0,
                             0);
    }
    if (rc == WASMOS_FULL) {
        return;
    }
    if (rc != 0) {
        log_msg("[fs-manager] class discovery could not be sent\n");
        (void)wasmos_xfer_buffer_release(g_discover_buffer);
        g_discover_buffer = -1;
        g_discover = FSMGR_DISCOVER_DONE;
        return;
    }
    g_discover = lookup ? FSMGR_DISCOVER_LOOKING_UP : FSMGR_DISCOVER_SUBSCRIBING;
}

/* Whether a discovery request is owed because the process manager's endpoint
 * was full: the main loop then bounds its park by FSMGR_DISCOVERY_RETRY_MS. */
static int fsmgr_discover_owed(void) {
    return g_discover == FSMGR_DISCOVER_SUBSCRIBE_OWED || g_discover == FSMGR_DISCOVER_LOOKUP_OWED;
}

/* An answer on g_reply_endpoint from the process manager to a discovery
 * request. Returns 1 when `m` was one. */
static int fsmgr_on_discovery(const wasmos_ipc_message_t* m) {
    if (g_discover == FSMGR_DISCOVER_SUBSCRIBING && m->request_id == FSMGR_DISCOVER_SUBSCRIBE_ID) {
        (void)wasmos_xfer_buffer_release(g_discover_buffer);
        g_discover_buffer = -1;
        if (m->type != SVC_IPC_SUBSCRIBE_CLASS_RESP) {
            log_msg("[fs-manager] backend class subscription refused\n");
        }
        g_discover = FSMGR_DISCOVER_LOOKUP_OWED;
        fsmgr_discover_pump();
        return 1;
    }
    if (g_discover == FSMGR_DISCOVER_LOOKING_UP && m->request_id == FSMGR_DISCOVER_LOOKUP_ID) {
        static svc_class_entry_t entries[FSMGR_DISCOVER_ENTRIES];
        int32_t got = 0;
        if (m->type == SVC_IPC_LOOKUP_CLASS_RESP) {
            got = m->arg0 < (int32_t)FSMGR_DISCOVER_ENTRIES ? m->arg0
                                                            : (int32_t)FSMGR_DISCOVER_ENTRIES;
            if (got > 0 &&
                wasmos_xfer_buffer_read(
                    g_discover_buffer, entries, got * (int32_t)sizeof(svc_class_entry_t), 0) != 0) {
                got = 0;
            }
        }
        (void)wasmos_xfer_buffer_release(g_discover_buffer);
        g_discover_buffer = -1;
        g_discover = FSMGR_DISCOVER_DONE;
        for (int32_t i = 0; i < got; ++i) {
            fsmgr_backend_sight((int32_t)entries[i].endpoint, (int32_t)entries[i].pid);
        }
        return 1;
    }
    return 0;
}

static void fsmgr_discover_backends(void) {
    g_discover = FSMGR_DISCOVER_SUBSCRIBE_OWED;
    fsmgr_discover_pump();
}

/* FS_IPC_READDIR_REQ: list the client's working directory into the client's
 * buffer, from entry `cursor`, at most `cap` bytes (abi/opcodes.yaml).
 *
 * The two legs of this opcode carry different things, and deliberately so. From
 * a CLIENT it names no path: fs-manager owns the working directory, so a client
 * that supplied one could name a directory it is not standing in, and would need
 * to know a path fs-manager is the authority on. To the BACKEND it carries the
 * mount-relative path in the SQ record (wasmos_fs_readdir_req_t), and the
 * listing goes into the client's buffer, named by fs-manager's borrow of it
 * (the target's upstream_borrow), so the library reborrows it to the backend
 * WRITE and undoes the reborrow before the record's callback runs.
 *
 * That is what keeps a backend STATELESS about position. It previously listed
 * "whichever directory it currently holds", so fs-manager had to send a CHDIR
 * first to make that the right one -- a second round trip per listing, and a
 * correctness argument that only held because this service handles one request
 * at a time. A path in the request needs neither.
 *
 * The client's buffer must have been lent to fs-manager by the client itself
 * with WRITE, and arg3 must be that grant (xfer_buffer_lent_borrow):
 * fs-manager holds grants from every client, so neither its own access to a
 * buffer nor a borrow id a client names says whose it is. The backend's single FS_IPC_RESP
 * (bytes, entries, next cursor) is relayed as is (fsmgr_relay_done).
 *
 * On a channel the listing goes to the request's result target, `cap` its
 * result_max (pending_result_dest), whose buffer the channel library has
 * already checked. */
static void handle_readdir_req(fs_client_state_t* state, fsmgr_reply_sink_t* sink, int32_t cursor,
                               int32_t cap, int32_t client_buffer, int32_t client_borrow) {
    static char tail[FSMGR_PATH_MAX];
    int32_t tail_len = 0;
    int32_t backend = -1;
    int32_t rc;
    wasmos_fs_readdir_req_t req;
    wasmos_sys_chan_target_t target;
    const wasmos_sys_chan_target_t* dest;
    uint32_t result_max = 0;
    fsmgr_pending_t* entry;

    if (cursor < 0 || cap <= 0 || (!g_req_chan && client_buffer <= 0)) {
        (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    /* The grant reborrowed below is the one this check finds -- the client's
     * own WRITE borrow on the buffer it names -- and the client's arg3 must
     * name exactly it: a borrow id alone could be another client's grant. */
    if (!g_req_chan &&
        !client_grant_ok(state, client_buffer, client_borrow, WASMOS_BUFFER_GRANT_WRITE)) {
        (void)sink_error(sink, WASMOS_ERR_FS_NOT_LENT);
        return;
    }
    if (!route_absolute_path(state->cwd, tail, (int32_t)sizeof(tail), &tail_len, &backend)) {
        (void)sink_error(sink, WASMOS_ERR_FS_NO_BACKEND);
        return;
    }
    if (tail_len >= FSMGR_PATH_MAX) {
        (void)sink_error(sink, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    entry = pending_for_client(FSMGR_STEP_READDIR, backend, sink, state->context_id);
    if (!entry) {
        return;
    }
    if (!g_req_chan) {
        entry->client_buffer = client_buffer;
        entry->client_grant = client_borrow;
    }
    req.cursor = (uint32_t)cursor;
    req.path_len = (uint32_t)tail_len;
    memcpy(g_payload, &req, sizeof(req));
    memcpy(g_payload + sizeof(req), tail, (uint32_t)tail_len);
    dest = pending_result_dest(entry, cap, &target, &result_max);
    rc = pending_submit(entry,
                        FS_IPC_READDIR_REQ,
                        g_payload,
                        (uint32_t)(sizeof(req) + (uint32_t)tail_len),
                        result_max,
                        dest,
                        0);
    if (rc != 0) {
        pending_abort(entry, (wasmos_error_code_t)rc);
    }
}

static void fsmgr_mount_resolved(fsmgr_pending_t* entry, int32_t found, int32_t mode);
static void fsmgr_mount_place(int32_t source, int32_t request_id, const fsmgr_fstype_t* fstype,
                              const char* source_id, int32_t read_only, const char* mount);

/* FSMGR_IPC_MOUNT_REQ: establish a mount.
 *
 * fs-manager implements no filesystem. It validates the placement, asks the
 * process manager to spawn the driver for the requested type, and has it handed
 * `mount=` (plus `id=<source>` for a disk-backed one, and `ro=1` for a
 * read-only one) as startup arguments — the same contract a device-manager
 * rule's ENV{MOUNT} and ENV{RO} use, so placement is one mechanism whether a
 * mount comes from a boot rule or from a request.
 *
 * The descriptor is `key=value` text in a client-owned buffer rather than packed
 * arguments, because what a filesystem needs in order to be placed differs per
 * type and the set grows. Bare argument words would have to be reinterpreted per
 * type, which is the shape that makes an opcode outgrow itself.
 *
 * `source` is REQUIRED for a type that has a device, even though the drivers can
 * self-select a volume when given none: a mount that picks its own device is not
 * the mount the caller asked for, and the caller has no way to discover which one
 * it got. Conversely a source given for a memory-backed type is refused rather
 * than ignored, because silently dropping it would answer a different request.
 * `ro=1` is refused on the same terms for a type whose driver has no read-only
 * mode (WASMOS_ERR_FS_MOUNT_FSTYPE), and a value other than 0 or 1 is
 * WASMOS_ERR_FS_BAD_ARGS: either would place a writable mount the caller asked
 * to be read-only.
 *
 * The backend is the supervisor's to run: fs-manager submits it as a unit
 * (fsmgr_mount_submit), so a backend that dies is restarted and its mount comes
 * back when the successor registers. The reply is DEFERRED until the backend has
 * registered (fsmgr_mount_pending_complete), and bounded by
 * FSMGR_MOUNT_TIMEOUT_MS (fsmgr_mount_pending_expire). The mount POINT needs no
 * work: fsmgr_ensure_mount_points runs on every registration and creates it in
 * whichever filesystem covers it.
 *
 * The mount path is resolved through symbolic links before it is placed
 * (pending_resolve, then fsmgr_mount_resolved), so the table holds the
 * PHYSICAL path every lookup through a link arrives at, as a kernel resolves a
 * mount point. A path that does not exist yet resolves as far as it exists;
 * the mount point is made there. A path that is a mount as written is refused
 * at once, without asking a backend. */
static void handle_mount_req(fs_client_state_t* state, int32_t source, int32_t request_id,
                             int32_t desc_len, int32_t buffer_id) {
    uint8_t desc[FSMGR_MOUNT_DESC_MAX];
    char type[16];
    static char requested[FSMGR_PATH_MAX];
    static char target[FSMGR_PATH_MAX];
    char mount[FSMGR_MOUNT_PATH_MAX];
    char source_id[BLOCK_DESCRIPTOR_ID_MAX];
    const fsmgr_fstype_t* fstype;
    int32_t has_source;
    int32_t read_only = 0;
    int32_t rc;

    if (g_pending_mount.in_use) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_MOUNT_PENDING);
        return;
    }
    if (buffer_id <= 0 || desc_len <= 0 || desc_len >= (int32_t)sizeof(desc) ||
        desc_len >= wasmos_xfer_buffer_size()) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    if (!client_lent(state->context_id, buffer_id, WASMOS_BUFFER_GRANT_READ)) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_LENT);
        return;
    }
    if (wasmos_xfer_buffer_read(buffer_id, desc, desc_len, 0) != 0) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BUFFER);
        return;
    }
    desc[desc_len] = '\0';

    if (!desc_token((const char*)desc, "type=", type, (uint32_t)sizeof(type))) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_MOUNT_FSTYPE);
        return;
    }
    fstype = fsmgr_fstype_find(type);
    if (!fstype) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_MOUNT_FSTYPE);
        return;
    }
    has_source = desc_token((const char*)desc, "source=", source_id, (uint32_t)sizeof(source_id));
    if (has_source != fstype->needs_source) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_MOUNT_FSTYPE);
        return;
    }
    rc = desc_read_only((const char*)desc, &read_only);
    if (rc != 0) {
        send_fs_error(source, request_id, rc);
        return;
    }
    if (read_only && !fstype->read_only) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_MOUNT_FSTYPE);
        return;
    }
    if (!desc_token((const char*)desc, "mount=", requested, (uint32_t)sizeof(requested))) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    /* Resolved against the client's working directory, so `mount=scratch` means
     * the same thing here as every other path a client names. */
    if (!fsmgr_cwd_join(state->cwd, requested, target, (int32_t)sizeof(target))) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    if (!fsmgr_mount_path_from_reported(target, mount, (uint32_t)sizeof(mount))) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_ABSOLUTE);
        return;
    }
    if (fsmgr_mount_exists(mount)) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_MOUNT_EXISTS);
        return;
    }
    if (mount[1] == '\0') {
        fsmgr_mount_place(source, request_id, fstype, has_source ? source_id : 0, read_only, mount);
        return;
    }
    /* One resolving STAT per context other than the process manager's at a
     * time (FSMGR_CLIENT_RESOLVES): the next is answered
     * WASMOS_ERR_FS_MOUNT_PENDING (doc 33, "Plain IPC"). */
    g_pending.serving.count =
        (uint8_t)(g_pending.serving.pm ? FSMGR_COUNT_NONE : FSMGR_COUNT_RESOLVE);
    fsmgr_reply_sink_t sink = fsmgr_sink_ipc(source, request_id, state->context_id);
    fsmgr_pending_t* entry =
        pending_for_client(FSMGR_STEP_MOUNT_RESOLVE, -1, &sink, state->context_id);
    if (!entry) {
        return;
    }
    entry->fstype = (int32_t)(fstype - g_fstypes);
    entry->read_only = (uint8_t)read_only;
    str_copy(entry->path, sizeof(entry->path), mount);
    str_copy(entry->path2, sizeof(entry->path2), has_source ? source_id : "");
    rc = pending_resolve(entry, FSMGR_STEP_MOUNT_RESOLVE, 0);
    if (rc == WASMOS_ERR_FS_NOT_FOUND) {
        fsmgr_mount_resolved(entry, 0, 0); /* nothing serves it: placed as written */
    } else if (rc != 0) {
        pending_abort(entry, (wasmos_error_code_t)rc);
    }
}

/* A MOUNT's path resolved (fsmgr_resolve_done): to an existing entry when
 * `found`, with that entry's `mode`, else as far as it exists. The record ends
 * here; a client that ended meanwhile has nothing placed for it. */
static void fsmgr_mount_resolved(fsmgr_pending_t* entry, int32_t found, int32_t mode) {
    char mount[FSMGR_MOUNT_PATH_MAX];
    char source_id[BLOCK_DESCRIPTOR_ID_MAX];
    const int32_t client = sink_ipc_endpoint(&entry->sink);
    const int32_t request_id = entry->sink.request_id;
    const fsmgr_fstype_t* fstype = &g_fstypes[entry->fstype];
    const int32_t has_source = entry->path2[0] != '\0';
    const int32_t read_only = entry->read_only;

    if (found && ((uint32_t)mode & S_IFMT) != S_IFDIR) {
        pending_abort(entry, WASMOS_ERR_FS_NOT_DIR);
        return;
    }
    if (!fsmgr_mount_path_from_reported(entry->path, mount, (uint32_t)sizeof(mount))) {
        pending_abort(entry, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    str_copy(source_id, sizeof(source_id), entry->path2);
    pending_end(entry);
    if (client >= 0) {
        fsmgr_mount_place(client, request_id, fstype, has_source ? source_id : 0, read_only, mount);
    }
}

/* Place a mount of `fstype` at the canonical physical `mount`, on the volume
 * `source_id` (NULL for a type without a device), read-only when `read_only`:
 * refused while another is being placed or when the path is a mount already,
 * else submitted as a unit and answered once its backend registers
 * (fsmgr_mount_pending_complete). */
static void fsmgr_mount_place(int32_t source, int32_t request_id, const fsmgr_fstype_t* fstype,
                              const char* source_id, int32_t read_only, const char* mount) {
    if (g_pending_mount.in_use) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_MOUNT_PENDING);
        return;
    }
    if (fsmgr_mount_exists(mount)) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_MOUNT_EXISTS);
        return;
    }

    /* The driver's arguments (fsmgr_backend_args): `ro=1` first, then `id=`
     * and `mount=`. This is the unit spec's `-- args` text, which the
     * supervisor makes the driver's argument list: `mount=<path>` is quoted
     * where the path needs it, so it stays one argument. */
    char args[sizeof(g_pending_mount.args)];
    const int32_t args_len =
        fsmgr_backend_args(source_id, mount, read_only, args, (uint32_t)sizeof(args));
    if (args_len < 0) {
        send_fs_error(source, request_id, args_len);
        return;
    }

    g_pending_mount.in_use = 1;
    g_pending_mount.client = source;
    g_pending_mount.request_id = request_id;
    g_pending_mount.unit = 0;
    g_pending_mount.awaiting_backend = 0;
    g_pending_mount.module = fstype->module;
    str_copy(g_pending_mount.mount, sizeof(g_pending_mount.mount), mount);
    str_copy(g_pending_mount.args, sizeof(g_pending_mount.args), args);

    /* A mount that arrives before the supervisor's lookup is answered is
     * submitted by that answer (fsmgr_on_supervisor_lookup). */
    if (g_supervisor_lookup_done) {
        fsmgr_mount_submit();
    }
}

/* FSMGR_IPC_UNMOUNT_REQ: remove one mount from the namespace.
 *
 * The mount is named by PATH, not by backend endpoint or class instance: a
 * client knows where a filesystem is, not which process serves it, and the path
 * is what `mount` reports. The path arrives in the client's buffer (arg2, arg0 =
 * its length) because a mount path can grow past what an argument word carries;
 * it is resolved against the client's working directory and canonicalized
 * exactly as a registration path is, so "/WFS", "/wfs/" and "/wfs" all name the
 * same mount.
 *
 * The refusal cases are the whole point of the operation:
 *
 *  - nothing mounted at that path is WASMOS_ERR_FS_NO_BACKEND. A path that
 *    merely EXISTS inside some other mount is not a mount and is refused here,
 *    which is why the comparison is against the mount path rather than a route.
 *  - anything still standing in the mount is WASMOS_ERR_FS_MOUNT_BUSY. The
 *    requesting client counts: `umount` of the directory you are standing in
 *    fails, and "/" is normally unremovable because every client starts there.
 *
 * The backend is quiesced before it is dropped -- WASMOS_IPC_SHUTDOWN_REQ with
 * WASMOS_SHUTDOWN_REASON_UNMOUNT, the same sequence machine shutdown uses -- so
 * a filesystem with dirty state writes it while it still has a block device.
 * A backend that fails to answer is dropped anyway: the mount is going regardless
 * and leaving it in the table would make an unresponsive backend permanent.
 *
 * The mount POINT is left in place. It is a directory in the covering
 * filesystem, created when the mount was established, and it belongs to that
 * filesystem rather than to the mount -- removing it would delete a directory
 * fs-manager does not own, and would break re-mounting at the same path. What
 * reappears once the mount is gone is whatever the covering filesystem holds
 * there, which is the other half of shadowing.
 *
 * A mount fs-manager placed has a supervised unit (fsmgr_mount_submit). Its
 * backend ends itself after the quiesce, and the client is answered only once
 * that end has been seen and the unit retracted (fsmgr_units_retire), so the
 * path can be mounted again as soon as the answer arrives.
 *
 * A path that is no mount as written is resolved through symbolic links
 * (pending_resolve) and looked up again (fsmgr_unmount_resolved), so a mount
 * is named through a link as it is reached through one. The path as written is
 * tried first, so a mount whose backend no longer answers can still be
 * removed by its own path. */
static void fsmgr_unmount_done(fsmgr_pending_t* entry, int32_t type);
static void fsmgr_unmount_begin(fsmgr_pending_t* entry, fs_backend_t* victim);

static void handle_unmount_req(fs_client_state_t* state, int32_t source, int32_t request_id,
                               int32_t path_len, int32_t buffer_id) {
    static uint8_t requested[FSMGR_PATH_MAX];
    static char target[FSMGR_PATH_MAX];
    char mount[FSMGR_MOUNT_PATH_MAX];
    fs_backend_t* victim;
    fsmgr_pending_t* entry;

    if (buffer_id <= 0 || path_len <= 0 || path_len >= (int32_t)sizeof(requested) ||
        path_len >= wasmos_xfer_buffer_size()) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    if (!client_lent(state->context_id, buffer_id, WASMOS_BUFFER_GRANT_READ)) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_LENT);
        return;
    }
    if (wasmos_xfer_buffer_read(buffer_id, requested, path_len, 0) != 0) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_BUFFER);
        return;
    }
    requested[path_len] = '\0';
    if (!fsmgr_cwd_join(state->cwd, (const char*)requested, target, (int32_t)sizeof(target))) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    if (!fsmgr_mount_path_from_reported(target, mount, (uint32_t)sizeof(mount))) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NOT_ABSOLUTE);
        return;
    }
    victim = fsmgr_backend_at_mount(mount);
    if (victim) {
        const wasmos_error_code_t busy = fsmgr_mount_busy_reason(victim);
        if (busy != WASMOS_ERR_NONE) {
            send_fs_error(source, request_id, busy);
            return;
        }
        /* Claimed before anything changes, so a full table refuses the
         * unmount whole rather than dropping a mount it cannot quiesce. */
        fsmgr_reply_sink_t sink = fsmgr_sink_ipc(source, request_id, state->context_id);
        entry = pending_for_client(FSMGR_STEP_UNMOUNT, victim->endpoint, &sink, state->context_id);
        if (entry) {
            fsmgr_unmount_begin(entry, victim);
        }
        return;
    }
    /* One resolving STAT per context, as for MOUNT (handle_mount_req). */
    g_pending.serving.count =
        (uint8_t)(g_pending.serving.pm ? FSMGR_COUNT_NONE : FSMGR_COUNT_RESOLVE);
    fsmgr_reply_sink_t sink = fsmgr_sink_ipc(source, request_id, state->context_id);
    entry = pending_for_client(FSMGR_STEP_UNMOUNT_RESOLVE, -1, &sink, state->context_id);
    if (!entry) {
        return;
    }
    str_copy(entry->path, sizeof(entry->path), mount);
    const int32_t rc = pending_resolve(entry, FSMGR_STEP_UNMOUNT_RESOLVE, 0);
    if (rc != 0) {
        pending_abort(entry,
                      rc == WASMOS_ERR_FS_NOT_FOUND ? WASMOS_ERR_FS_NO_BACKEND
                                                    : (wasmos_error_code_t)rc);
    }
}

/* An UNMOUNT's path resolved (fsmgr_resolve_done): look the physical path up
 * in the mount table. The resolving record ends here; the UNMOUNT continues
 * with a record of its own (fsmgr_pending_follow), which counts against
 * nothing: fsmgr_unmount_begin takes the mount out of the table, so each of
 * the FS_BACKEND_CAP mounts has at most one. */
static void fsmgr_unmount_resolved(fsmgr_pending_t* entry) {
    char mount[FSMGR_MOUNT_PATH_MAX];
    fs_backend_t* victim = 0;
    fsmgr_pending_t* unmount;
    wasmos_error_code_t busy;

    if (sink_ipc_endpoint(&entry->sink) < 0) {
        pending_end(entry);
        return;
    }
    if (fsmgr_mount_path_from_reported(entry->path, mount, (uint32_t)sizeof(mount))) {
        victim = fsmgr_backend_at_mount(mount);
    }
    if (!victim) {
        pending_abort(entry, WASMOS_ERR_FS_NO_BACKEND);
        return;
    }
    busy = fsmgr_mount_busy_reason(victim);
    if (busy != WASMOS_ERR_NONE) {
        pending_abort(entry, busy);
        return;
    }
    /* Claimed before anything changes, as on the request's own turn. */
    unmount = fsmgr_pending_follow(
        &g_pending, entry, FSMGR_STEP_UNMOUNT, victim->endpoint, FSMGR_COUNT_NONE);
    if (!unmount) {
        pending_abort(entry, WASMOS_NOMEM);
        return;
    }
    pending_end(entry);
    fsmgr_unmount_begin(unmount, victim);
}

/* Remove the mount `victim`, nothing standing in it, for the UNMOUNT whose
 * record `entry` is: it is quiesced and dropped, and fsmgr_unmount_done
 * answers. */
static void fsmgr_unmount_begin(fsmgr_pending_t* entry, fs_backend_t* victim) {
    fsmgr_unit_t* unit;

    /* The table entry goes first: no request routed after this one may reach
     * the backend being quiesced. The client is answered once the backend
     * confirms (fsmgr_unmount_done), and, for a supervised backend, once its
     * unit is retracted. */
    unit = fsmgr_unit_by_mount(g_units, FSMGR_UNIT_CAP, victim->mount_path);
    if (unit && unit->state == FSMGR_UNIT_HELD) {
        unit->state = FSMGR_UNIT_RETIRING;
        unit->backend = victim->endpoint;
        unit->quiesced = 0;
        unit->deadline_ms = fsmgr_now_ms() + FSMGR_RETIRE_TIMEOUT_MS;
    }
    fsmgr_sysfs_retire(victim);
    victim->in_use = 0;
    fsmgr_forget_backend_in_clients(entry->backend);
    /* The quiesce goes once the backend's last request has ended
     * (fsmgr_unmount_quiesce): a channel keeps no order, so a SHUTDOWN sent
     * with requests outstanding could overtake them. */
    if (fsmgr_link_inflight(fsmgr_link_find(&g_links, (uint32_t)entry->backend)) == 0u) {
        fsmgr_unmount_quiesce(entry->backend);
    }
}

/* Send the quiesce of the unmount waiting on `backend`, if one waits: the
 * backend's link has no request outstanding (FSMGR_LINK_EV_IDLE, or none was
 * at the unmount). WASMOS_IPC_SHUTDOWN_REQ {WASMOS_SHUTDOWN_REASON_UNMOUNT} on
 * the control channel, not counted as a request of the link's. */
static void fsmgr_unmount_quiesce(int32_t backend) {
    for (fsmgr_pending_t* entry = g_pending.live; entry; entry = entry->next) {
        if (entry->step == FSMGR_STEP_UNMOUNT && entry->backend == backend && !entry->sub &&
            !entry->aborting && !entry->quiesce_sent) {
            const uint32_t reason = WASMOS_SHUTDOWN_REASON_UNMOUNT;
            entry->quiesce_sent = 1;
            entry->chan_kind = (uint8_t)FSMGR_LINK_CONTROL;
            if (pending_submit(entry,
                               WASMOS_IPC_SHUTDOWN_REQ,
                               &reason,
                               (uint32_t)sizeof(reason),
                               0,
                               0,
                               FSMGR_SUB_QUIESCE) != 0) {
                fsmgr_unmount_done(entry, FS_IPC_ERROR);
            }
            return;
        }
    }
}

/* The quiesce an unmount sent was answered, or its backend ended first.
 *
 * Either way the client is told the mount is gone, because it is: answering with
 * an error would describe a failure that did not happen. What the backend failed
 * to flush is the backend's loss to record, so it is reported, not returned. */
static void fsmgr_unmount_done(fsmgr_pending_t* entry, int32_t type) {
    int32_t client = sink_ipc_endpoint(&entry->sink);
    int32_t request_id = entry->sink.request_id;
    int32_t backend = entry->backend;

    fsmgr_link_t* link = fsmgr_link_find(&g_links, (uint32_t)backend);

    if (type != (int32_t)WASMOS_IPC_SHUTDOWN_DONE) {
        log_msg("[fs-manager] unmount: backend did not quiesce\n");
    }
    pending_end(entry);
    /* The backend serves nothing more: its channels close, and an endpoint
     * that is seen again belongs to a new mount. */
    if (link) {
        free(link->user);
        link->user = 0;
        fsmgr_link_down(link);
    }
    for (uint32_t i = 0; i < FSMGR_UNIT_CAP; ++i) {
        fsmgr_unit_t* unit = &g_units[i];
        if (unit->state == FSMGR_UNIT_RETIRING && !unit->quiesced && unit->backend == backend) {
            unit->quiesced = 1;
            unit->client = client;
            unit->client_request_id = request_id;
            unit->deadline_ms = fsmgr_now_ms() + FSMGR_RETIRE_TIMEOUT_MS;
            fsmgr_units_retire();
            return;
        }
    }
    if (client >= 0) {
        (void)reply_to_client(client, FSMGR_IPC_UNMOUNT_RESP, request_id, 0, 0, 0, 0);
    }
}

/* ---------------------------------------------------------- deferred replies */

/* The answer to a relayed request: a FORWARD, or a READDIR whose entries the
 * backend wrote into the client's buffer. An OPEN's answer allocates the client
 * fd, a CLOSE's releases it. */
static void fsmgr_relay_done(fsmgr_pending_t* entry, int32_t type, int32_t r0, int32_t r1,
                             int32_t r2, int32_t r3) {
    fs_client_state_t* state =
        entry->context >= 0 ? fsmgr_client_lookup(&g_clients, entry->context) : 0;
    fsmgr_reply_sink_t sink;
    int32_t opened_fd = -1;
    int32_t backend_fd = -1;
    const int32_t backend = entry->backend;
    uint32_t length = 0;

    if (entry->step == FSMGR_STEP_READDIR && type != FS_IPC_RESP) {
        pending_abort(entry, r0 < 0 ? (wasmos_error_code_t)r0 : WASMOS_ERR_FS_BACKEND_IPC);
        return;
    }
    if (entry->type == FS_IPC_OPEN_REQ && type == FS_IPC_RESP && r0 >= 0) {
        backend_fd = r0;
        /* A client that ended meanwhile, or has no fd left, cannot hold the
         * file, so it is closed again on the backend. */
        if (!state || !sink_live(&entry->sink) ||
            fsmgr_client_fd_open(state, backend, backend_fd, entry->path, &r0) != 0) {
            pending_abort(entry, WASMOS_ERR_FS_NO_FD);
            pending_discard_close(backend, backend_fd);
            return;
        }
        opened_fd = r0;
    }
    if (entry->type == FS_IPC_CLOSE_REQ && type == FS_IPC_RESP && r0 == 0 &&
        entry->client_fd >= 0 && state) {
        fsmgr_client_fd_close(state, entry->client_fd);
    }
    /* A channel request's result is the bytes the backend placed (doc 33,
     * "Completion encoding"): a READ's count, a READDIR's listing length. */
    if (type == FS_IPC_RESP) {
        if (entry->type == FS_IPC_READ_REQ && r0 > 0) {
            length = (uint32_t)r0;
        } else if (entry->step == FSMGR_STEP_READDIR && r1 > 0) {
            length = (uint32_t)r1;
        }
    }
    sink = pending_take_sink(entry);
    pending_end(entry);
    /* An OPEN nobody will hear of -- its channel closed while the answer was
     * on its way -- closes the new fd again, so the backend keeps no open
     * file nobody holds (doc 33, "Reply sinks"). */
    if (sink_reply(&sink, type, r0, r1, r2, r3, 0, length) == WASMOS_ERR_CHAN_CLOSED &&
        opened_fd >= 0 && state) {
        fsmgr_client_fd_close(state, opened_fd);
        pending_discard_close(backend, backend_fd);
    }
}

/* A record whose backend will never answer it: the backend ended, or left its
 * class. Ends the record on every path, which is what lets
 * fsmgr_pending_fail_backend walk the table by repeated lookup. Runs with no
 * submission outstanding. */
static void fsmgr_pending_fail(fsmgr_pending_t* entry, wasmos_error_code_t code) {
    switch ((fsmgr_step_t)entry->step) {
    case FSMGR_STEP_READ_PATH_CLOSE:
        /* The file was read, or was not, before the close went out. */
        fsmgr_read_path_finish(entry);
        return;
    case FSMGR_STEP_UNMOUNT:
        fsmgr_unmount_done(entry, FS_IPC_ERROR);
        return;
    case FSMGR_STEP_MKDIR:
        /* The ancestor is skipped, as a refused one is: the mount is still
         * published after the last. */
        fsmgr_mkdir_next(entry);
        return;
    case FSMGR_STEP_MOUNT_RESOLVE:
        /* A link that leads where nothing is mounted: placed there, as a path
         * nothing serves is on the first send (handle_mount_req). */
        if (code == WASMOS_ERR_FS_NOT_FOUND) {
            fsmgr_mount_resolved(entry, 0, 0);
            return;
        }
        pending_abort(entry, code);
        return;
    default:
        pending_abort(entry, code);
        return;
    }
}

/* `backend` ended or left its class: fail every request it held between
 * steps -- an unmount waiting to send its quiesce. A request with a submission
 * outstanding ends in that submission's callback, which the link's going down
 * or the backend's hangup runs, so a hangup and a class REMOVE that race end
 * each record once. */
static void fsmgr_pending_fail_backend(int32_t backend) {
    fsmgr_pending_t* entry;
    if (backend < 0) {
        return;
    }
    while ((entry = fsmgr_pending_next_idle_for_backend(&g_pending, backend)) != 0) {
        fsmgr_pending_fail(entry, WASMOS_ERR_FS_BACKEND_IPC);
    }
}

/* READLINK: resolve the path with a STAT that follows every component, and take
 * the answer from the redirect the FINAL one produces (fsmgr_on_redirect). No
 * backend implements READLINK itself; a link's target travels the way every
 * redirect's does. arg0 = path length, arg1 = the capacity of the client's
 * buffer, arg2 = the buffer, arg3 = the client's grant, which must include WRITE
 * because the target is written there. On a channel the path is in the
 * request's payload, the target is its result and `cap` its result_max. */
static void handle_readlink_req(fs_client_state_t* state, fsmgr_reply_sink_t* sink,
                                const fsmgr_req_bytes_t* in, int32_t path_len, int32_t cap,
                                int32_t client_borrow) {
    fsmgr_pending_t* entry;
    const int32_t buffer_id = in->buffer_id;
    int32_t rc;

    if ((!g_req_chan && buffer_id <= 0) || cap <= 0) {
        (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    /* The client's own WRITE grant on the buffer it names, as READDIR checks:
     * a borrow id alone could be another client's. */
    if (!g_req_chan &&
        !client_grant_ok(state, buffer_id, client_borrow, WASMOS_BUFFER_GRANT_WRITE)) {
        (void)sink_error(sink, WASMOS_ERR_FS_NOT_LENT);
        return;
    }
    rc = client_path_join(state, in, path_len, 0, g_join);
    if (rc == 0 && g_join[1] == '\0') {
        rc = WASMOS_ERR_FS_NOT_SYMLINK; /* the VFS root is a directory */
    }
    if (rc != 0) {
        (void)sink_error(sink, (wasmos_error_code_t)rc);
        return;
    }
    entry = pending_for_client(FSMGR_STEP_READLINK, -1, sink, state->context_id);
    if (!entry) {
        return;
    }
    if (!g_req_chan) {
        entry->client_buffer = buffer_id;
    }
    entry->read_cap = cap;
    str_copy(entry->path, sizeof(entry->path), g_join);
    rc = pending_resolve(entry, FSMGR_STEP_READLINK, 0);
    if (rc != 0) {
        pending_abort(entry, (wasmos_error_code_t)rc);
    }
}

/* A READLINK's path ended in a link whose target is g_target[0..len): write it
 * into the client's buffer and answer with its length. */
static void fsmgr_readlink_answer(fsmgr_pending_t* entry, int32_t len) {
    fsmgr_reply_sink_t sink;

    if (len > entry->read_cap) {
        pending_abort(entry,
                      entry->from_chan ? WASMOS_ERR_CHAN_RESULT_TOO_LARGE
                                       : WASMOS_ERR_FS_SPAN_TOO_SMALL);
        return;
    }
    if (entry->from_chan) {
        sink = pending_take_sink(entry);
        pending_end(entry);
        (void)sink_reply(&sink, FS_IPC_RESP, len, 0, 0, 0, g_target, (uint32_t)len);
        return;
    }
    if (sink_ipc_endpoint(&entry->sink) >= 0 &&
        wasmos_xfer_buffer_write(entry->client_buffer, (const uint8_t*)g_target, len, 0) != 0) {
        pending_abort(entry, WASMOS_ERR_FS_BUFFER);
        return;
    }
    sink = pending_take_sink(entry);
    pending_end(entry);
    (void)sink_reply(&sink, FS_IPC_RESP, len, 0, 0, 0, 0, 0);
}

/* A backend's walk met a symbolic link (FS_IPC_SYMLINK_REDIRECT): splice the
 * target into the path the record carries and send the request again, to
 * whichever backend the new path routes to (docs/architecture/18-filesystem-
 * stack.md, "Symbolic Links"). `consumed` is the bytes of the walked tail up to
 * and including the link, `target` and `target_len` the target the completion
 * returned as its result, `which` the path walked (1: RENAME's destination).
 *
 * A READLINK whose FINAL component is the link is answered with the target
 * instead. Every other request follows, at most FSMGR_SYMLINK_HOPS times.
 *
 * Only a path request can be redirected. A READDIR of the working directory
 * meeting a link means a directory on the way was replaced by one after the
 * client stood there, and is answered NOT_DIR; anything else that answers with a
 * redirect is a backend error. */
static void fsmgr_on_redirect(fsmgr_pending_t* entry, int32_t consumed, const uint8_t* target,
                              int32_t target_len, int32_t which) {
    char* path;
    int32_t mount_consumed;
    int32_t rc;

    if (entry->req_type == 0) {
        fsmgr_pending_fail(entry,
                           entry->step == FSMGR_STEP_READDIR ? WASMOS_ERR_FS_NOT_DIR
                                                             : WASMOS_ERR_FS_BACKEND_IPC);
        return;
    }
    if ((which != 0 && which != 1) || (which == 1 && entry->req_type != FS_IPC_RENAME_REQ)) {
        fsmgr_pending_fail(entry, WASMOS_ERR_FS_BACKEND_IPC);
        return;
    }
    if (target_len <= 0 || !target) {
        fsmgr_pending_fail(entry, WASMOS_ERR_FS_NOT_FOUND);
        return;
    }
    if (target_len >= FSMGR_PATH_MAX) {
        fsmgr_pending_fail(entry, WASMOS_ERR_FS_PATH_TOO_LONG);
        return;
    }
    memcpy(g_target, target, (uint32_t)target_len);
    g_target[target_len] = '\0';
    path = which ? entry->path2 : entry->path;
    mount_consumed = which ? entry->mount_consumed2 : entry->mount_consumed;

    if (entry->step == FSMGR_STEP_READLINK && mount_consumed + consumed == (int32_t)strlen(path)) {
        fsmgr_readlink_answer(entry, target_len);
        return;
    }
    if (++entry->hops > FSMGR_SYMLINK_HOPS) {
        fsmgr_pending_fail(entry, WASMOS_ERR_FS_SYMLINK_LOOP);
        return;
    }
    rc = fsmgr_symlink_splice(
        path, mount_consumed, consumed, g_target, target_len, g_join, (int32_t)sizeof(g_join));
    if (rc != 0) {
        fsmgr_pending_fail(entry, (wasmos_error_code_t)rc);
        return;
    }
    str_copy(path, FSMGR_PATH_MAX, g_join);
    rc = pending_send_path(entry);
    if (rc != 0) {
        fsmgr_pending_fail(entry, (wasmos_error_code_t)rc);
    }
}

/* Swap a RENAME record's two paths, so the destination can be resolved as
 * `path`, the one a STAT walks. */
static void pending_swap_paths(fsmgr_pending_t* entry) {
    str_copy(g_join, sizeof(g_join), entry->path);
    str_copy(entry->path, sizeof(entry->path), entry->path2);
    str_copy(entry->path2, sizeof(entry->path2), g_join);
}

/* A resolving STAT (pending_resolve) was answered. An entry that exists, or a
 * path that ends in one that does not (NOT_FOUND), is resolved: `path` is
 * physical as far as it exists. Any other answer ends the request with the
 * backend's reason. The step that asked then acts on the physical path. */
static void fsmgr_resolve_done(fsmgr_pending_t* entry, int32_t type, int32_t r0, int32_t mode) {
    const int32_t found = type == FS_IPC_RESP;
    int32_t rc;

    if (!found && r0 != WASMOS_ERR_FS_NOT_FOUND) {
        pending_abort(entry, r0 < 0 ? (wasmos_error_code_t)r0 : WASMOS_ERR_FS_BACKEND_IPC);
        return;
    }
    switch ((fsmgr_step_t)entry->step) {
    case FSMGR_STEP_MOUNT_RESOLVE:
        fsmgr_mount_resolved(entry, found, mode);
        return;
    case FSMGR_STEP_UNMOUNT_RESOLVE:
        if (!found) {
            pending_abort(entry, WASMOS_ERR_FS_NO_BACKEND);
            return;
        }
        fsmgr_unmount_resolved(entry);
        return;
    case FSMGR_STEP_RENAME_SOURCE:
        /* Only the destination may be missing: a source that is not there
         * leaves nothing to rename. */
        if (!found) {
            pending_abort(entry, WASMOS_ERR_FS_NOT_FOUND);
            return;
        }
        if (!sink_live(&entry->sink)) {
            pending_end(entry); /* nobody is left to rename for */
            return;
        }
        pending_swap_paths(entry);
        rc = pending_resolve(entry, FSMGR_STEP_RENAME_DEST, 1);
        break;
    case FSMGR_STEP_RENAME_DEST:
        /* Both resolved: the RENAME itself, whose routes compare the
         * physical paths (pending_send_path). */
        if (!sink_live(&entry->sink)) {
            pending_end(entry);
            return;
        }
        pending_swap_paths(entry);
        entry->step = FSMGR_STEP_FORWARD;
        entry->req_type = FS_IPC_RENAME_REQ;
        entry->req_flags = 0;
        entry->hops = 0;
        rc = pending_send_path(entry);
        break;
    default:
        pending_abort(entry, WASMOS_ERR_FS_BACKEND_IPC);
        return;
    }
    if (rc != 0) {
        pending_abort(entry, (wasmos_error_code_t)rc);
    }
}

/* Advance or end the record on its step's answer, in the IPC response's terms:
 * `type` FS_IPC_RESP (or WASMOS_IPC_SHUTDOWN_DONE for an unmount's quiesce)
 * with the reply words, or FS_IPC_ERROR with the packed code in r0. */
static void fsmgr_pending_complete(fsmgr_pending_t* entry, int32_t type, int32_t r0, int32_t r1,
                                   int32_t r2, int32_t r3) {
    switch ((fsmgr_step_t)entry->step) {
    case FSMGR_STEP_FORWARD:
    case FSMGR_STEP_READDIR:
        fsmgr_relay_done(entry, type, r0, r1, r2, r3);
        return;
    case FSMGR_STEP_READ_PATH_OPEN:
    case FSMGR_STEP_READ_PATH_READ:
    case FSMGR_STEP_READ_PATH_CLOSE:
        fsmgr_read_path_step(entry, type, r0);
        return;
    case FSMGR_STEP_CHDIR_STAT:
        fsmgr_chdir_done(entry, type, r0, r1);
        return;
    case FSMGR_STEP_READLINK:
        /* A STAT that came back without a redirect for its final component:
         * the path names something that is not a link. */
        pending_abort(entry,
                      type == FS_IPC_RESP ? WASMOS_ERR_FS_NOT_SYMLINK
                      : r0 < 0            ? (wasmos_error_code_t)r0
                                          : WASMOS_ERR_FS_BACKEND_IPC);
        return;
    case FSMGR_STEP_UNMOUNT:
        fsmgr_unmount_done(entry, type);
        return;
    case FSMGR_STEP_MOUNT_RESOLVE:
    case FSMGR_STEP_UNMOUNT_RESOLVE:
    case FSMGR_STEP_RENAME_SOURCE:
    case FSMGR_STEP_RENAME_DEST:
        fsmgr_resolve_done(entry, type, r0, r1);
        return;
    case FSMGR_STEP_MKDIR:
        fsmgr_mkdir_next(entry);
        return;
    default:
        pending_end(entry);
        return;
    }
}

/* The end of a record's outstanding submission (fs_manager_link.h): the one
 * place a record with a submission ends.
 *
 * The completion is read in the IPC response's terms (doc 33, "Completion
 * encoding"): status 0 is an FS_IPC_RESP with the reply words, an unmount's
 * SHUTDOWN a WASMOS_IPC_SHUTDOWN_DONE; WASMOS_ERR_FS_SYMLINK_REDIRECT carries
 * {consumed, target_len, which} and the target as its result
 * (fsmgr_on_redirect); a channel that closed or a backend that ended is
 * WASMOS_ERR_FS_BACKEND_IPC, as the backend's end was on IPC; any other code
 * is an FS_IPC_ERROR carrying it. A record an abort or a step deadline
 * cancelled (`aborting`) ends here with its abort code and nothing else: its
 * client state was handed on when it was cancelled. */
static void pending_on_done(void* user, int32_t status, const uint32_t reply[4],
                            const uint8_t* result, uint32_t result_length) {
    fsmgr_pending_t* entry = (fsmgr_pending_t*)user;
    const int32_t r0 = (int32_t)reply[0];
    const int32_t r1 = (int32_t)reply[1];
    const int32_t r2 = (int32_t)reply[2];
    const int32_t r3 = (int32_t)reply[3];

    entry->sub = 0;
    if (entry->answered) {
        /* The process manager was answered at the deadline; its descriptor
         * table may have changed since, so nothing of it is touched. Only a
         * late OPEN's backend fd is closed again, since nobody holds it. */
        if (status == 0 && entry->type == FS_IPC_OPEN_REQ && r0 >= 0) {
            pending_discard_close(entry->backend, r0);
        }
        pending_end(entry);
        return;
    }
    if (entry->aborting) {
        pending_abort(entry, (wasmos_error_code_t)entry->abort_code);
        return;
    }
    if (status == 0) {
        fsmgr_result_inline(entry, result, result_length);
        fsmgr_pending_complete(entry,
                               entry->step == FSMGR_STEP_UNMOUNT ? (int32_t)WASMOS_IPC_SHUTDOWN_DONE
                                                                 : (int32_t)FS_IPC_RESP,
                               r0,
                               r1,
                               r2,
                               r3);
        return;
    }
    if (status == WASMOS_ERR_FS_SYMLINK_REDIRECT) {
        int32_t target_len = r1;
        if (target_len < 0 || (uint32_t)target_len > result_length) {
            target_len = 0;
        }
        fsmgr_on_redirect(entry, r0, result, target_len, r2);
        return;
    }
    if (status == WASMOS_ERR_CHAN_CLOSED || status == WASMOS_PEER_GONE) {
        fsmgr_pending_fail(entry, WASMOS_ERR_FS_BACKEND_IPC);
        return;
    }
    fsmgr_pending_complete(entry, FS_IPC_ERROR, status, 0, 0, 0);
}

/* Take every message off the reply endpoint: a backend's end, which the
 * channel library's peer await delivers as a WASMOS_IPC_HANGUP naming the
 * endpoint that ended (arg0), and the process manager's answers to discovery.
 * The hangup ends the backend's channels first -- a submission the backend
 * completed before it ended runs its callback with that completion, every
 * other outstanding one with WASMOS_PEER_GONE -- and then the backend leaves
 * the namespace (fsmgr_backend_remove). */
static void fsmgr_reply_drain(void) {
    wasmos_ipc_message_t batch[FSMGR_RECV_BATCH];
    int32_t n;
    do {
        n = wasmos_ipc_try_recv_batch(g_reply_endpoint, batch, FSMGR_RECV_BATCH);
        for (int32_t i = 0; i < n; ++i) {
            const wasmos_ipc_message_t* m = &batch[i];
            if (m->type == WASMOS_IPC_HANGUP) {
                const wasmos_sys_chan_msg_t hup = {
                    (uint32_t)m->type,
                    (uint32_t)m->source,
                    (uint32_t)m->arg0,
                    (uint32_t)m->arg1,
                    (uint32_t)m->arg2,
                    (uint32_t)m->arg3,
                };
                (void)wasmos_sys_chan_client_on_message(&g_cl, &hup);
                fsmgr_link_on_hangup(&g_links, (uint32_t)m->arg0);
                fsmgr_backend_remove(m->arg0);
                continue;
            }
            if (fsmgr_on_discovery(m)) {
                continue;
            }
            printf("[fs-manager] dropped a message nothing awaits: type=0x%x id=%d\n",
                   (unsigned)m->type,
                   (int)m->request_id);
        }
    } while (n == FSMGR_RECV_BATCH);
}

static void fsmgr_handle_request(const wasmos_ipc_message_t* req);

/* Serve one batch of what is queued on the service endpoint. One batch, not a
 * drain: what the requests start is answered on the other endpoints, and the
 * loop's next turn serves those before more requests. */
/* What remains of a client's requests: the fd ops READ, WRITE, SEEK and
 * CLOSE, and READY, relayed to the backend that issued the fd (READY: the one
 * serving the working directory) as one submission, not waited for: its end
 * answers the client (fsmgr_relay_done), and this loop goes on serving
 * meanwhile.
 *
 * READ and WRITE carry the client's buffer in arg2 and the client's grant to
 * fs-manager in arg3 (client_borrow; fs-manager is its BORROWER, so it never
 * unborrows it -- the client tears it down on release). A READ's bytes go into
 * that buffer, named as the target with the grant as its upstream_borrow, so
 * the library reborrows it to the backend WRITE -- once for every request
 * outstanding on it -- and undoes the reborrow before the last request's
 * callback runs; its count, arg1, is the target's capacity. A WRITE's bytes
 * travel in the SQ record while 16 + length fits the channel's max_request,
 * and beyond that in the client's buffer, named the same way with READ
 * rights alone: an input target, lent READ to the backend whatever its size,
 * with no result (doc 33, "Request payloads", "Result targets"). Either way
 * the grant must be the client's own of that buffer with the rights the
 * direction needs (client_grant_ok), else WASMOS_ERR_FS_NOT_LENT. A target
 * overlapping a range one of the
 * client's outstanding requests holds is refused at submit, and the request is
 * answered WASMOS_ERR_FS_BUSY, final; nothing is forwarded.
 *
 * A READ on a sysfs descriptor -- a stream, which may wait for input without
 * end -- rides the backend's stream pool and, from a channel client, counts
 * against the context's stream cap. READ_APP, which no backend serves on a
 * channel, is refused WASMOS_ERR_FS_UNSUPPORTED.
 *
 * A channel client's READ names no buffer: its count is the request's
 * result_max and its bytes go to the request's result target
 * (pending_result_dest). Its WRITE (`cw`) carries the bytes in the payload
 * or names a buffer the client attached with READ; that buffer is forwarded
 * as an input target through fs-manager's own grant of it, found with
 * xfer_buffer_lent_borrow (WASMOS_ERR_FS_NOT_LENT without one). A SEEK's
 * arg2 travels in `buffer_id`. */
typedef struct {
    uint32_t length;         /* bytes to write */
    uint32_t data_buffer_id; /* 0: the bytes follow the record header */
    uint32_t data_offset;
    const uint8_t* data; /* the bytes after the header, `data_len` of them */
    uint32_t data_len;
} fsmgr_chan_write_t;

static void handle_fd_req(fs_client_state_t* state, fsmgr_reply_sink_t* sink, int32_t type,
                          int32_t arg0, int32_t arg1, int32_t buffer_id, int32_t client_borrow,
                          const fsmgr_chan_write_t* cw) {
    int32_t backend = resolve_backend_for_state(state);
    int32_t client_fd = -1;
    int32_t backend_fd = -1;
    int stream = 0;
    uint32_t length = 0;
    uint32_t result_max = 0;
    int32_t rc;
    wasmos_sys_chan_target_t target;
    const wasmos_sys_chan_target_t* use_target = 0;
    fsmgr_pending_t* entry;

    if (type == FS_IPC_READ_APP_REQ) {
        (void)sink_error(sink, WASMOS_ERR_FS_UNSUPPORTED);
        return;
    }
    if (fsmgr_is_fd_op_type(type)) {
        fsmgr_client_fd_t* fd_entry = fsmgr_client_fd(state, arg0);
        if (!fd_entry) {
            (void)sink_error(sink, WASMOS_ERR_FS_BAD_FD);
            return;
        }
        client_fd = arg0;
        backend_fd = fd_entry->backend_fd;
        backend = fd_entry->backend_endpoint;
    } else if (type != FS_IPC_READY_REQ) {
        (void)sink_error(sink, WASMOS_ERR_FS_UNSUPPORTED);
        return;
    }
    if (type == FS_IPC_READ_REQ) {
        stream = fsmgr_backend_is_sysfs(backend);
    }
    if (!g_req_chan) {
        if ((type == FS_IPC_READ_REQ || type == FS_IPC_WRITE_REQ) &&
            (buffer_id <= 0 || client_borrow <= 0 || arg1 < 0)) {
            (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
            return;
        }
        /* A READ's bytes go into the buffer (WRITE), a WRITE's come out of it
         * (READ), through the client's own grant only. */
        if ((type == FS_IPC_READ_REQ &&
             !client_grant_ok(state, buffer_id, client_borrow, WASMOS_BUFFER_GRANT_WRITE)) ||
            (type == FS_IPC_WRITE_REQ &&
             !client_grant_ok(state, buffer_id, client_borrow, WASMOS_BUFFER_GRANT_READ))) {
            (void)sink_error(sink, WASMOS_ERR_FS_NOT_LENT);
            return;
        }
        g_pending.serving.kind = (uint8_t)fsmgr_link_choose(g_pending.serving.pm, stream);
        g_pending.serving.count = FSMGR_COUNT_NONE;
    } else if (type == FS_IPC_WRITE_REQ) {
        if (cw->data_buffer_id == 0u ? cw->data_len != cw->length : cw->data_len != 0u) {
            (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
            return;
        }
        if (cw->data_buffer_id != 0u) {
            buffer_id = (int32_t)cw->data_buffer_id;
            client_borrow = wasmos_xfer_buffer_lent_borrow(
                buffer_id, state->context_id, WASMOS_BUFFER_GRANT_READ);
            if (client_borrow <= 0) {
                (void)sink_error(sink, WASMOS_ERR_FS_NOT_LENT);
                return;
            }
        }
    }
    entry = pending_for_client(FSMGR_STEP_FORWARD, backend, sink, state->context_id);
    if (!entry) {
        return;
    }
    entry->type = type;
    entry->client_fd = client_fd;
    entry->fd = backend_fd;
    if (!g_req_chan) {
        entry->client_buffer = buffer_id;
        entry->client_grant = client_borrow;
    }
    if (type == FS_IPC_READ_REQ || type == FS_IPC_SEEK_REQ || type == FS_IPC_CLOSE_REQ) {
        wasmos_fs_fd_req_t req;
        req.fd = (uint32_t)backend_fd;
        req.arg1 = type == FS_IPC_SEEK_REQ ? (uint32_t)arg1 : 0u;
        req.arg2 = type == FS_IPC_SEEK_REQ ? (uint32_t)buffer_id : 0u;
        req.reserved = 0;
        memcpy(g_payload, &req, sizeof(req));
        length = (uint32_t)sizeof(req);
        if (type == FS_IPC_READ_REQ) {
            use_target = pending_result_dest(entry, arg1, &target, &result_max);
        }
    } else if (type == FS_IPC_WRITE_REQ) {
        wasmos_fs_write_req_t req;
        uint32_t count = g_req_chan ? cw->length : client_capacity(client_borrow, arg1);
        req.fd = (uint32_t)backend_fd;
        req.length = count;
        req.data_buffer_id = 0;
        req.data_offset = 0;
        length = (uint32_t)sizeof(req);
        if (g_req_chan && cw->data_buffer_id == 0u) {
            memcpy(g_payload + length, cw->data, count);
            length += count;
        } else if (!g_req_chan && length + count <= FSMGR_LINK_MAX_REQUEST) {
            if (count != 0u &&
                wasmos_xfer_buffer_read(buffer_id, g_payload + length, (int32_t)count, 0) != 0) {
                pending_abort(entry, WASMOS_ERR_FS_BUFFER);
                return;
            }
            length += count;
        } else {
            const uint32_t at = g_req_chan ? cw->data_offset : 0u;
            req.data_buffer_id = (uint32_t)buffer_id;
            req.data_offset = at;
            target = client_target(
                buffer_id, state->context_id, client_borrow, at, count, WASMOS_SYS_CHAN_READ);
            use_target = &target;
        }
        memcpy(g_payload, &req, sizeof(req));
    }
    rc = pending_submit(entry, (uint32_t)type, g_payload, length, result_max, use_target, 0);
    if (rc != 0) {
        pending_abort(entry, (wasmos_error_code_t)rc);
    }
}

static void fsmgr_request_drain(void) {
    wasmos_ipc_message_t batch[FSMGR_RECV_BATCH];
    int32_t n = wasmos_ipc_try_recv_batch(g_fs_endpoint, batch, FSMGR_RECV_BATCH);
    for (int32_t i = 0; i < n; ++i) {
        fsmgr_handle_request(&batch[i]);
    }
}

/* Serve one message taken off the service endpoint: a client request, an answer to
 * what fs-manager asked from this endpoint (the supervisor's lookup, a unit's SUBMIT
 * or RETRACT), a client's hangup, or a backend class event. */
static void fsmgr_handle_request(const wasmos_ipc_message_t* req) {
    int32_t type = req->type;
    int32_t request_id = req->request_id;
    int32_t source = req->source;
    int32_t source_owner = wasmos_ipc_endpoint_owner(source);
    int32_t client_key = source_owner;
    int32_t arg0 = req->arg0;
    int32_t arg1f = req->arg1;
    int32_t arg2f = req->arg2;
    int32_t arg3f = req->arg3;

    /* The process manager is recognised by the owner of the endpoint it sent
     * from, never by what a request names: its requests ride the control
     * channel and are never capped; the steps of another process's MOUNT or
     * UNMOUNT ride the data channel (doc 33, "Plain IPC"). */
    const int from_pm = fsmgr_link_is_process_manager(source_owner, g_proc_owner);
    const fsmgr_req_ident_t ident = {
        (uint8_t)from_pm,
        FSMGR_COUNT_NONE,
        (uint8_t)fsmgr_link_choose(from_pm, 0),
        from_pm ? fsmgr_now_ms() + FSMGR_PM_REQUEST_TIMEOUT_MS : 0u,
    };
    fsmgr_pending_serve(&g_pending, &ident);
    g_req_chan = 0;
    g_req_entry = 0;

    /* A client opening a channel to fs.vfs: the offer is the channel
     * service's (doc 33, "Open by borrow offer"). */
    if (type == WASMOS_IPC_BORROW_OFFER) {
        const wasmos_sys_chan_msg_t offer = {(uint32_t)type,
                                             (uint32_t)source,
                                             (uint32_t)arg0,
                                             (uint32_t)arg1f,
                                             (uint32_t)arg2f,
                                             (uint32_t)arg3f};
        (void)wasmos_sys_chan_service_on_message(&g_svc, &offer);
        return;
    }

    /* Answers to what fs-manager asked from this endpoint: the supervisor's
     * lookup, and a unit's SUBMIT or RETRACT. */
    if (type == SVC_IPC_LOOKUP_RESP && source == g_proc_endpoint &&
        request_id == FSMGR_SV_LOOKUP_REQUEST_ID) {
        fsmgr_on_supervisor_lookup(arg0);
        return;
    }
    if ((type == SUPERVISOR_IPC_RESP || type == SUPERVISOR_IPC_ERROR) &&
        g_supervisor_endpoint >= 0 && source == g_supervisor_endpoint) {
        fsmgr_on_supervisor_reply(type, request_id, arg0, arg1f);
        return;
    }

    /* A client that had sent to this endpoint is gone: release what was
     * held for it. arg0 is the dead endpoint, arg1 the context that owned it,
     * and the context is what client state is keyed by. A channel client's
     * offer brought a context watch, whose hangup names no endpoint
     * (arg0 = IPC_ENDPOINT_NONE): the channel service drops that context's
     * channels first, and its records are marked orphaned, not ended -- each
     * still ends once, in its submission's callback (doc 33, "Reply sinks").
     *
     * No subscription: the kernel delivers this to the endpoints the dead one
     * had actually sent to, so the client's own requests are what registered
     * it for notification. */
    if (type == WASMOS_IPC_HANGUP) {
        const wasmos_sys_chan_msg_t hup = {(uint32_t)type,
                                           (uint32_t)source,
                                           (uint32_t)arg0,
                                           (uint32_t)arg1f,
                                           (uint32_t)arg2f,
                                           (uint32_t)arg3f};
        (void)wasmos_sys_chan_service_on_message(&g_svc, &hup);
        (void)wasmos_sys_chan_client_on_message(&g_cl, &hup);
        fsmgr_mount_waits_drop(arg0);
        (void)fsmgr_pending_orphan_client(&g_pending, arg0);
        (void)fsmgr_pending_orphan_context(&g_pending, arg1f);
        fsmgr_dispatch_forget(&g_dispatch, (uint32_t)arg1f);
        fsmgr_release_client(arg1f);
        return;
    }

    if (type == SVC_IPC_CLASS_EVENT) {
        /* Existence event for FSMGR_BACKEND_CLASS: arg0=event, arg1=instance,
         * arg2=provider endpoint, arg3=pid. Only the process manager sends
         * these (from its proc endpoint, process_manager_services.c); one from
         * anyone else would unpublish a mount (REMOVE) or open channels to an
         * impostor (ADD), and is dropped. */
        if (source != g_proc_endpoint) {
            return;
        }
        if (arg0 == (int32_t)SVC_CLASS_EVENT_ADD) {
            fsmgr_backend_sight(arg2f, arg3f);
        } else if (arg0 == (int32_t)SVC_CLASS_EVENT_REMOVE) {
            fsmgr_backend_remove(arg2f);
        }
        return;
    }

    if (type == FSMGR_IPC_CLONE_CWD_REQ) {
        (void)handle_clone_cwd_req(source, source_owner, request_id, arg0, arg1f);
        return;
    }
    if (type == FSMGR_IPC_MOUNT_WAIT_REQ) {
        handle_mount_wait_req(source, source_owner, request_id, arg0, arg1f, arg2f);
        return;
    }
    if (type == FSMGR_IPC_LIST_OPEN_REQ) {
        handle_list_open_req(source, source_owner, request_id, arg0, arg1f, arg2f);
        return;
    }
    if (type == FSMGR_IPC_QUERY_MOUNTS_REQ) {
        /* Client owns the listing buffer (arg2) and lent fs-manager WRITE;
         * fs-manager writes it and replies. fs-manager is the grant's
         * BORROWER, so it does not unborrow — the client releases (cascade).
         * One answer either way: a listing reply that is lost is not followed
         * by an error reply to the same endpoint. */
        int32_t mounts_len = 0;
        const wasmos_error_code_t mounts_err = fsmgr_write_mounts(source_owner, arg2f, &mounts_len);
        if (mounts_err != WASMOS_ERR_NONE) {
            send_fs_error(source, request_id, mounts_err);
        } else {
            (void)reply_to_client(
                source, FSMGR_IPC_QUERY_MOUNTS_RESP, request_id, mounts_len, 0, 0, 0);
        }
        return;
    }

    /* An FS_IPC_* request is served as plain IPC to the process manager
     * alone; every other client sends it on a completion channel. Anyone
     * else's is answered once, WASMOS_ERR_FS_NOT_AUTHORIZED (one send, no
     * retry), before any client state, record or backend is touched (doc
     * 33, "Plain IPC"). */
    const int32_t admit = fsmgr_pending_ipc_admit(type, from_pm);
    if (admit != 0) {
        (void)wasmos_ipc_send(source, g_fs_endpoint, FS_IPC_ERROR, request_id, admit, 0, 0, 0);
        return;
    }

    if (client_key < 0) {
        client_key = source;
    }

    fs_client_state_t* state = client_state(client_key);
    if (!state) {
        send_fs_error(source, request_id, WASMOS_ERR_FS_NO_CLIENT_SLOT);
        return;
    }

    /* UNMOUNT resolves its path against the client's cwd and refuses on the
     * client's own position, so it needs client state -- unlike
     * QUERY_MOUNTS, which reads the table and needs none. */
    if (type == FSMGR_IPC_UNMOUNT_REQ) {
        handle_unmount_req(state, source, request_id, arg0, arg2f);
        return;
    }
    if (type == FSMGR_IPC_MOUNT_REQ) {
        handle_mount_req(state, source, request_id, arg0, arg2f);
        return;
    }

    /* What remains is a client's FS_IPC_* request, answered through its sink;
     * every path it names is in the buffer arg2 names. */
    fsmgr_reply_sink_t sink = fsmgr_sink_ipc(source, request_id, client_key);
    const fsmgr_req_bytes_t in = {arg2f, 0, 0u};

    if (type == FS_IPC_READ_PATH_REQ) {
        (void)handle_read_path_req(state, &sink, &in, arg0, arg1f, arg3f);
        return;
    }

    if (type == FS_IPC_READDIR_REQ) {
        handle_readdir_req(state, &sink, arg0, arg1f, arg2f, arg3f);
        return;
    }

    /* CHDIR is resolved entirely here: fs-manager owns the working
     * directory, so nothing about it is decided from a backend's reply. */
    if (type == FS_IPC_CHDIR_REQ) {
        (void)handle_chdir_mount(state, &sink, &in, arg0);
        return;
    }

    if (type == FS_IPC_READLINK_REQ) {
        handle_readlink_req(state, &sink, &in, arg0, arg1f, arg3f);
        return;
    }

    if (is_path_op_type(type)) {
        handle_path_req(state, &sink, &in, type, arg0, arg1f);
        return;
    }

    handle_fd_req(state, &sink, type, arg0, arg1f, arg2f, arg3f, 0);
}

/* ---------------------------------------------------------- channel service */

/* The FS_IPC_* requests fs-manager serves on a channel (abi/opcodes.yaml,
 * each request's channel payload). An FSMGR_IPC_* opcode, or any other,
 * completes WASMOS_ERR_CHAN_BAD_REQUEST: fs-manager's own protocol stays
 * plain IPC. */
static int fsmgr_chan_opcode_ok(uint32_t opcode) {
    switch (opcode) {
    case FS_IPC_OPEN_REQ:
    case FS_IPC_READ_REQ:
    case FS_IPC_CLOSE_REQ:
    case FS_IPC_STAT_REQ:
    case FS_IPC_READY_REQ:
    case FS_IPC_SEEK_REQ:
    case FS_IPC_WRITE_REQ:
    case FS_IPC_UNLINK_REQ:
    case FS_IPC_MKDIR_REQ:
    case FS_IPC_RMDIR_REQ:
    case FS_IPC_READDIR_REQ:
    case FS_IPC_CHDIR_REQ:
    case FS_IPC_READ_APP_REQ:
    case FS_IPC_READ_PATH_REQ:
    case FS_IPC_RENAME_REQ:
    case FS_IPC_SYMLINK_REQ:
    case FS_IPC_READLINK_REQ:
        return 1;
    default:
        return 0;
    }
}

/* Decode a channel request's payload (doc 33, "Request payloads") into the
 * handler plain IPC shares, with its answer going to `sink`. A payload that
 * does not hold what its opcode names is WASMOS_ERR_FS_BAD_ARGS. */
static void fsmgr_chan_serve(fs_client_state_t* state, fsmgr_reply_sink_t* sink,
                             const wasmos_sys_chan_req_t* req) {
    const int32_t type = (int32_t)req->opcode;
    const int32_t result_max =
        req->result_max > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)req->result_max;

    if (type == FS_IPC_READ_REQ || type == FS_IPC_CLOSE_REQ || type == FS_IPC_SEEK_REQ) {
        wasmos_fs_fd_req_t r;
        if (req->length != (uint32_t)sizeof(r)) {
            (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
            return;
        }
        memcpy(&r, req->payload, sizeof(r));
        /* A READ's count is its result_max; a SEEK's arg2 rides buffer_id. */
        handle_fd_req(state,
                      sink,
                      type,
                      (int32_t)r.fd,
                      type == FS_IPC_READ_REQ ? result_max : (int32_t)r.arg1,
                      (int32_t)r.arg2,
                      0,
                      0);
        return;
    }
    if (type == FS_IPC_WRITE_REQ) {
        wasmos_fs_write_req_t w;
        fsmgr_chan_write_t cw;
        if (req->length < (uint32_t)sizeof(w)) {
            (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
            return;
        }
        memcpy(&w, req->payload, sizeof(w));
        cw.length = w.length;
        cw.data_buffer_id = w.data_buffer_id;
        cw.data_offset = w.data_offset;
        cw.data = req->payload + sizeof(w);
        cw.data_len = req->length - (uint32_t)sizeof(w);
        handle_fd_req(state, sink, type, (int32_t)w.fd, 0, 0, 0, &cw);
        return;
    }
    if (type == FS_IPC_READY_REQ || type == FS_IPC_READ_APP_REQ) {
        handle_fd_req(state, sink, type, 0, 0, 0, 0, 0);
        return;
    }
    if (type == FS_IPC_READDIR_REQ) {
        wasmos_fs_readdir_req_t r;
        /* The client hop names no path: fs-manager owns the working
         * directory. */
        if (req->length != (uint32_t)sizeof(r)) {
            (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
            return;
        }
        memcpy(&r, req->payload, sizeof(r));
        if (r.path_len != 0u || r.cursor > (uint32_t)INT32_MAX) {
            (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
            return;
        }
        handle_readdir_req(state, sink, (int32_t)r.cursor, result_max, 0, 0);
        return;
    }

    /* The path requests: a wasmos_fs_path_req_t, the path, and for RENAME
     * and SYMLINK a NUL and the second string. */
    wasmos_fs_path_req_t p;
    fsmgr_req_bytes_t in;
    uint32_t want;
    const int second = type == FS_IPC_RENAME_REQ || type == FS_IPC_SYMLINK_REQ;
    if (req->length < (uint32_t)sizeof(p)) {
        (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    memcpy(&p, req->payload, sizeof(p));
    in.buffer_id = 0;
    in.bytes = req->payload + sizeof(p);
    in.bytes_len = req->length - (uint32_t)sizeof(p);
    want = second ? p.path_len + 1u + p.second_len : p.path_len;
    if (p.path_len >= FSMGR_PATH_MAX || p.second_len >= FSMGR_PATH_MAX || want != in.bytes_len ||
        (second && in.bytes[p.path_len] != 0u)) {
        (void)sink_error(sink, WASMOS_ERR_FS_BAD_ARGS);
        return;
    }
    switch (type) {
    case FS_IPC_CHDIR_REQ:
        (void)handle_chdir_mount(state, sink, &in, (int32_t)p.path_len);
        return;
    case FS_IPC_READLINK_REQ:
        handle_readlink_req(state, sink, &in, (int32_t)p.path_len, result_max, 0);
        return;
    case FS_IPC_READ_PATH_REQ:
        (void)handle_read_path_req(state, sink, &in, (int32_t)p.path_len, result_max, 0);
        return;
    default:
        handle_path_req(state,
                        sink,
                        &in,
                        type,
                        (int32_t)p.path_len,
                        second ? (int32_t)p.second_len : (int32_t)p.flags);
        return;
    }
}

/* on_open: an open within fs-manager's budget for client windows is accepted
 * (fs_manager_budget.h); client state is not created here, only by a request
 * (doc 33, "Reply sinks"). */
static int32_t fsmgr_chan_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                                  uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    return fsmgr_budget_on_open(&g_budget, chan);
}

/* on_request: take the record at the head of a client's SQ only when it can
 * be forwarded (fs_manager_dispatch.h, doc 33 "Taking requests"), with a
 * record allocated before it is decoded; otherwise defer it, leaving it in
 * the SQ. A request answered before it needed its record (a refusal) frees
 * the record and its place at once. */
static int32_t fsmgr_chan_on_request(wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_req_t* req, void* user) {
    const int32_t context = (int32_t)req->client_context;
    fsmgr_reply_sink_t sink = fsmgr_sink_chan(req->ref, context);
    fsmgr_dispatch_req_t d = {0, 0, -1};
    fs_client_state_t* state;
    int stream = 0;
    (void)svc;
    (void)user;

    if (!fsmgr_chan_opcode_ok(req->opcode)) {
        (void)sink_error(&sink, WASMOS_ERR_CHAN_BAD_REQUEST);
        return 0;
    }
    state = client_state(context);
    if (!state) {
        (void)sink_error(&sink, WASMOS_ERR_FS_NO_CLIENT_SLOT);
        return 0;
    }
    /* CLOSE and stream READs are exempt; READ, WRITE and SEEK on any other
     * descriptor are ordered on it. A descriptor that does not exist is
     * counted and refused by its handler. */
    if (req->opcode == FS_IPC_CLOSE_REQ) {
        d.exempt = 1;
    } else if ((req->opcode == FS_IPC_READ_REQ || req->opcode == FS_IPC_WRITE_REQ ||
                req->opcode == FS_IPC_SEEK_REQ) &&
               req->length >= (uint32_t)sizeof(uint32_t)) {
        uint32_t fd;
        memcpy(&fd, req->payload, sizeof(fd));
        fsmgr_client_fd_t* fd_entry =
            fd < FSMGR_CLIENT_FD_CAP ? fsmgr_client_fd(state, (int32_t)fd) : 0;
        if (fd_entry && fsmgr_backend_is_sysfs(fd_entry->backend_endpoint)) {
            if (req->opcode == FS_IPC_READ_REQ) {
                d.exempt = 1;
                stream = 1;
            }
        } else if (fd_entry) {
            d.ordered = 1;
            d.fd = (int32_t)fd;
        }
    }
    const int decision = fsmgr_dispatch_take(&g_dispatch, (uint32_t)context, &d);
    if (decision == FSMGR_DISPATCH_DEFER) {
        return WASMOS_SYS_CHAN_DEFER;
    }
    if (decision == FSMGR_DISPATCH_TAKE) {
        g_req_entry = fsmgr_pending_alloc(&g_pending, FSMGR_STEP_FORWARD, -1, 0);
        if (!g_req_entry) {
            fsmgr_dispatch_untake(&g_dispatch, (uint32_t)context, &d);
        }
    }
    if (!g_req_entry) {
        /* Memory for the record or the context's state could not be had.
         * The next record freed resumes the deferred request (pending_end);
         * with no record live none will be, so the request is answered
         * WASMOS_NOMEM, final, as a plain-IPC request whose record cannot
         * be had. */
        if (g_pending.live) {
            fsmgr_dispatch_alloc_failed(&g_dispatch);
            return WASMOS_SYS_CHAN_DEFER;
        }
        (void)sink_error(&sink, WASMOS_NOMEM);
        return 0;
    }
    g_req_entry->from_chan = 1;
    g_req_entry->dispatch = d;
    g_req_entry->chan_context = context;
    g_req_entry->svc_chan = req->chan;
    g_req_entry->target_kind = (uint8_t)req->result_target;
    g_req_entry->target_offset = req->result_offset;
    g_req_entry->result_max = req->result_max;
    g_req_entry->client_buffer = (int32_t)req->result_buffer_id;
    g_req_entry->client_grant = (int32_t)req->result_borrow_id;
    /* The identity in place before is restored afterwards, so the channel
     * request's identity names no other request's records. */
    const fsmgr_req_ident_t saved = g_pending.serving;
    const fsmgr_req_ident_t ident = {
        0,
        (uint8_t)(stream ? FSMGR_COUNT_STREAM : FSMGR_COUNT_NONE),
        (uint8_t)(stream ? FSMGR_LINK_STREAM : FSMGR_LINK_DATA),
        0u,
    };
    g_req_chan = req;
    fsmgr_pending_serve(&g_pending, &ident);
    fsmgr_chan_serve(state, &sink, req);
    g_req_chan = 0;
    fsmgr_pending_serve(&g_pending, &saved);
    if (g_req_entry) {
        /* Answered without taking its record: the record ends like every
         * other (pending_end), so a request deferred for want of memory is
         * resumed by this free too. */
        fsmgr_pending_t* unused = g_req_entry;
        g_req_entry = 0;
        pending_end(unused);
    }
    return 0;
}

/* on_drop: the channel's records' submissions still waiting in a backend
 * channel's backlog are cancelled -- each ends at once in its CANCELLED
 * callback, its completion writing nothing. A submission the backend already
 * took is left to complete; the channel's close acknowledgement waits for it
 * (doc 33, "Reply sinks"). The budget share returns at on_unmap. */
static void fsmgr_chan_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                               uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    for (;;) {
        fsmgr_pending_t* waiting = 0;
        for (fsmgr_pending_t* e = g_pending.live; e; e = e->next) {
            if (e->from_chan && e->svc_chan == chan && e->sub && !e->aborting &&
                fsmgr_link_waiting(e->sub)) {
                waiting = e;
                break;
            }
        }
        if (!waiting) {
            return;
        }
        pending_cancel_or_end(waiting, WASMOS_ERR_CHAN_CLOSED);
    }
}

/* on_unmap: the channel's windows are unmapped -- at the drop, or for a close
 * after its acknowledgement -- and leave the budget (doc 33, "Memory
 * budget"). */
static void fsmgr_chan_on_unmap(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                                uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    fsmgr_budget_on_unmap(&g_budget, chan);
}

static const wasmos_sys_chan_service_ops_t g_chan_ops = {
    fsmgr_chan_on_open, fsmgr_chan_on_request, fsmgr_chan_on_drop, fsmgr_chan_on_unmap};

/* Service entry point. Brings up the endpoints (a service endpoint published
 * as "fs.vfs", and a reply endpoint where the process manager's start-up
 * answers and every backend's end arrive), the channel client core whose
 * doorbell serves every backend channel, registers the service name, signals
 * readiness, then discovers the FS backends and serves requests forever.
 *
 * Lifecycle ordering is load-bearing: the name must be registered before
 * notify_ready, or a client woken by the ready signal can look up "fs.vfs" and
 * miss -- and a backend trusts channels from the name's holder only (doc 33,
 * "What a backend believes"). Backend discovery runs AFTER notify_ready,
 * because the providers are peers that may still be starting, and blocking
 * readiness on them would deadlock the boot sequence. The two discovery
 * mechanisms differ: `wasmos_svc_register` / name lookup binds one well-known
 * name to one endpoint, whereas subscribing to FSMGR_BACKEND_CLASS yields a
 * set that changes over time and delivers SVC_IPC_CLASS_EVENT adds and removes
 * into the main loop.
 *
 * Every request is answered on the service endpoint, and the loop parks in
 * wasmos_ipc_select_wait rather than spinning. Client identity is the owning
 * context of the sending endpoint, not the endpoint itself, so all of a
 * process's endpoints share one cwd.
 *
 * The loop never waits for a backend. A request that needs one is recorded in
 * g_pending and submitted on one of the backend's channels, and the
 * submission's end completes it; a backend that holds a request holds only
 * that request. fs-manager is below everything that needs a file -- the
 * process manager reads every module it spawns through it -- so a wait here is
 * a wait for whoever needs it to answer (docs/architecture/18-filesystem-
 * stack.md, "Deferred Replies").
 *
 * Does not return: a failure to create an endpoint, to learn the process
 * manager endpoint's owner, to create the channel client or the select set,
 * or to register the name, parks the process in
 * wasmos_sys_ipc_recv_loop instead of exiting, so the declared int32_t result
 * is never produced. proc_endpoint comes from the spawn-info contract. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    int32_t proc_endpoint = wasmos_startup_proc_endpoint();

    g_proc_endpoint = proc_endpoint;
    g_proc_owner = proc_endpoint >= 0 ? wasmos_ipc_endpoint_owner(proc_endpoint) : -1;
    g_reply_endpoint = wasmos_ipc_create_endpoint();
    g_fs_endpoint = wasmos_ipc_create_endpoint();
    log_msg("[fs-manager] init start\n");
    if (g_proc_endpoint < 0 || g_reply_endpoint < 0 || g_fs_endpoint < 0) {
        log_msg("[fs-manager] endpoint init failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    /* Without the owner no request is the process manager's, so every
     * FS_IPC_* it sends would be refused and nothing could be spawned. */
    if (g_proc_owner < 0) {
        log_msg("[fs-manager] process manager owner unknown\n");
        wasmos_sys_ipc_recv_loop();
    }
    if (wasmos_sys_chan_client_init(&g_cl, (uint32_t)g_reply_endpoint) != 0) {
        log_msg("[fs-manager] channel client init failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    fsmgr_links_init(&g_links, &g_cl, &g_link_ops, 0);
    (void)fsmgr_pending_init(&g_pending);
    fsmgr_dispatch_init(&g_dispatch);
    const wasmos_sys_chan_limits_t limits = {CHAN_PROTOCOL_FS,
                                             FSMGR_CHAN_LIMIT_SQ_BYTES,
                                             FSMGR_CHAN_LIMIT_CQ_ENTRIES,
                                             FSMGR_CHAN_LIMIT_INLINE_BYTES,
                                             FSMGR_CHAN_LIMIT_MAX_REQUEST,
                                             FSMGR_CHAN_LIMIT_RESULT_BYTES,
                                             FSMGR_CHAN_LIMIT_CHANNELS,
                                             0};
    if (wasmos_sys_chan_service_init(&g_svc, &limits, &g_chan_ops, 0) != 0) {
        log_msg("[fs-manager] channel service init failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    g_main_select = wasmos_ipc_select_create();
    if (g_main_select <= 0 || wasmos_ipc_select_add(g_main_select, g_fs_endpoint) != 0 ||
        wasmos_ipc_select_add(g_main_select, g_reply_endpoint) != 0 ||
        wasmos_ipc_select_add(g_main_select, (int32_t)g_cl.doorbell) != 0 ||
        wasmos_ipc_select_add(g_main_select, (int32_t)g_svc.doorbell) != 0) {
        log_msg("[fs-manager] select set init failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    /* TODO(#139): the registration is a synchronous call to the process
     * manager. It must complete before the ready signal, no asynchronous
     * registration form exists, and the process manager answering it runs in
     * the kernel and waits on nothing of fs-manager's; it still parks the main
     * loop before it starts, and should be an intent answered on it. */
    if (wasmos_svc_register(g_proc_endpoint, g_fs_endpoint, "fs.vfs", 1) != 0) {
        log_msg("[fs-manager] register fs.vfs failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    log_msg("[fs-manager] services registered\n");
    fsmgr_sysfs_init(g_backends, FS_BACKEND_CAP, g_proc_endpoint, g_main_select);
    (void)wasmos_sys_notify_ready_nowait(g_proc_endpoint);
    fsmgr_discover_backends();
    fsmgr_lookup_supervisor();

    /* What the last park reported. g_main_select is level-triggered
     * (docs/architecture/09-process-and-ipc.md, "Select-Set API"): the wait
     * returns an endpoint only with a message queued on it, and returns at once
     * while any member has one. So a turn takes from the endpoint the park named
     * and from no other, and what it leaves queued anywhere wakes the next park.
     * FSMGR_READY_ANY takes from every endpoint: before the first park, and after
     * a park that failed. FSMGR_READY_NONE takes from none: after a timeout. The
     * channel client is polled every turn, whatever woke it: a completion may
     * have been published while the turn ran. */
    int32_t ready = FSMGR_READY_ANY;
    for (;;) {
        fsmgr_clock_turn();
        /* Renders for /sys/mounts, served from this loop whatever it is
         * waiting on: a read of /sys/mounts is itself a request fs-manager
         * routed to sysfs, pending until this answers. */
        if (ready == FSMGR_READY_ANY || ready == fsmgr_sysfs_endpoint()) {
            fsmgr_sysfs_poll();
        }
        /* A backend's end first: it ends its channels' submissions before
         * anything new is routed to it. */
        if (ready == FSMGR_READY_ANY || ready == g_reply_endpoint) {
            fsmgr_reply_drain();
        }
        /* Every turn, because what they wait for -- a backend's end, a deadline
         * -- is observed rather than announced to them. */
        fsmgr_units_retire();
        fsmgr_mount_pending_expire();
        fsmgr_pm_deadlines();
        if (ready == FSMGR_READY_ANY || ready == g_fs_endpoint) {
            fsmgr_request_drain();
        }
        fsmgr_discover_pump();
        /* Completions and opens, then the ended submissions' results given
         * back; the poll also flushes what this turn submitted. */
        wasmos_sys_chan_client_poll(&g_cl);
        fsmgr_links_poll(&g_links);
        /* Then the client channels: records taken, and every completion
         * the turn made published, before the park. Skipped while no client
         * channel is open and its doorbell did not wake the turn: then there
         * is nothing to take or publish. */
        if (g_svc.chan_count != 0u || ready == FSMGR_READY_ANY ||
            ready == (int32_t)g_svc.doorbell) {
            wasmos_sys_chan_service_poll(&g_svc);
        }
        /* Park until any endpoint has something. A mount or unmount deadline, an
         * open still to be reported slow, a channel deadline and a discovery
         * request owed bound the wait, since nothing would wake it for them. */
        int32_t wait_ms = fsmgr_next_deadline_ms();
        int32_t link_ms = fsmgr_links_next_deadline_ms(&g_links);
        uint32_t tick = 0;
        if (link_ms >= 0 && (wait_ms < 0 || link_ms < wait_ms)) {
            wait_ms = link_ms;
        }
        if (wasmos_sys_chan_client_next_deadline(&g_cl, &tick)) {
            uint32_t now_tick = (uint32_t)wasmos_sched_ticks();
            int32_t left = (int32_t)(tick - now_tick);
            int32_t chan_ms = left > 0 ? left * (int32_t)(1000u / WASMOS_SCHED_TICK_HZ) : 0;
            if (wait_ms < 0 || chan_ms < wait_ms) {
                wait_ms = chan_ms;
            }
        }
        if (fsmgr_discover_owed() && (wait_ms < 0 || wait_ms > FSMGR_DISCOVERY_RETRY_MS)) {
            wait_ms = FSMGR_DISCOVERY_RETRY_MS;
        }
        int32_t rc = wait_ms >= 0
                         ? wasmos_ipc_select_wait_timeout(g_main_select, wait_ms > 0 ? wait_ms : 1)
                         : wasmos_ipc_select_wait(g_main_select);
        if (rc >= 0) {
            ready = rc;
        } else if (rc == WASMOS_TIMEOUT) {
            ready = FSMGR_READY_NONE;
        } else {
            ready = FSMGR_READY_ANY;
        }
    }
}

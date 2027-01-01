/* process_manager_internal.h - PM internal state: g_pm struct, service table, and
 * buffer descriptors shared across process_manager.cpp,
 * process_manager_spawn.c and process_manager_services.c.
 *
 * CONCURRENCY. There is no lock anywhere in this header, and that is the whole
 * design: g_pm and everything reachable from it are touched only from the PM
 * process's own entry point, which the scheduler runs on one CPU at a time.
 * The two exceptions are the endpoint fields, which other CPUs read through
 * process_manager_*_endpoint() and which therefore go through
 * pm_atomic_load_u32 / pm_atomic_store_u32; and process_manager_on_child_ready,
 * which runs on a native driver's CPU and for that reason is forbidden to touch
 * g_pm.spawn at all. Any new cross-CPU reader has the same obligation.
 *
 * RETURN CONVENTION. Every pm_handle_* below is an IPC request handler with the
 * same contract: 0 means handled -- the handler has answered through g_pm.reply
 * (pm_reply), or taken the reservation into the record that answers later
 * (pm_reply_take) -- and non-zero means it did not, and the PM run loop turns
 * that value into a PROC_IPC_ERROR / SVC_IPC_ERROR carrying it in arg1. The
 * values are negative packed abi/errors.yaml codes (WASMOS_ERR_PROC_PM_* and
 * WASMOS_ERR_PROC_SPAWN_*). None of them block: a request that cannot be
 * answered immediately parks its state, with its reply's reservation, in
 * g_pm.spawn, g_pm.waits or g_pm.path_jobs and is completed by a later poll
 * (docs/architecture/09-process-and-ipc.md, "Reserved Replies"). */
#ifndef WASMOS_PROCESS_MANAGER_INTERNAL_H
#define WASMOS_PROCESS_MANAGER_INTERNAL_H

#include <stdint.h>
#include "boot.h"
#include "ipc.h"
#include "list.h"
#include "pm_fs_orphans.h"
#include "pm_fs_send_gate.h"
#include "process.h"
#include "wasmos_app.h"
#include "wasmos_driver_abi.h"
#include "xfer_buffer.h"

/* TODO: dead constant. xfer_buffer.c documents its own TRANSFER capacity as
 * mirroring this, but nothing in the tree reads it, so the two can drift
 * silently. Either make xfer_buffer.c derive its capacity from here or delete
 * this. */
#define PM_XFER_BUFFER_SIZE (2u * 1024u * 1024u)
/* Max DMA windows in one spawn profile. Must not exceed
 * CAPABILITY_DMA_WINDOW_LIMIT, which sizes the capability-side array the
 * profile is copied into. */
#define PM_DMA_WINDOW_LIMIT 16u

/* One library package of a link set (docs/architecture/41-dynamic-libraries.md,
 * "Loading at Spawn"): the package bytes in physical pages the record owns, read
 * by a path job and then owned by the child's slot for the life of its runtime.
 * `index` is the library's place in load order, 0 for the first library after
 * the main module: list_t iterates in no stated order, so the order lives
 * here. `trust` is wasmos_app_admit's decision for these bytes. */
typedef struct {
    uint32_t index;
    char soname[64];
    uint32_t soname_len;
    /* The directory of the package that needs this library, searched last
     * (doc 41, "Naming and Search"); dir_known is 0 when that package was
     * named by a path without a directory. */
    char dir[192];
    uint32_t dir_len;
    uint8_t dir_known;
    uint8_t* data;
    uint64_t data_phys;
    uint32_t data_pages;
    uint32_t size;
    uint32_t trust; /* WASMOS_APP_TRUST_* */
} pm_link_lib_t;

/* One WASMOS-APP the PM has launched and still tracks. Slots live in the
 * g_pm.apps list and are recycled: in_use == 0 marks a free one, and
 * pm_slot_reset both frees any owned blob and clears the slot. The state is
 * `arg` for the child's pm_app_entry, so it must outlive the child. */
typedef struct {
    uint8_t in_use;
    uint32_t pid;
    uint32_t flags; /* wasmos_app_desc_t::flags, filled on first entry */
    /* The app image the child parses. Either borrowed (a boot module, valid for
     * the life of the kernel) or owned -- see owned_blob_storage below. */
    const uint8_t* blob;
    uint32_t blob_size;
    /* Non-NULL when the PM copied the image into pages it allocated itself,
     * because the source (an FS read into a shared transfer buffer) is reused
     * before the child runs. `blob` then aliases this. Released by
     * pm_slot_release_owned_blob via pfa_free_pages. */
    uint8_t* owned_blob_storage;
    uint64_t owned_blob_storage_phys;
    /* The libraries of the image's link set (pm_link_lib_t), empty for a
     * module that needs none; released with the slot. */
    list_t libs;
    uint32_t owned_blob_storage_pages;
    uint8_t started; /* the child's first entry call has run */
    /* capability_mask_of the process that requested this spawn, taken when it
     * asked; the child's manifest capabilities are granted against it. */
    uint32_t requester_cap_mask;
    /* wasmos_app_admit's decision for the blob this slot starts (WASMOS_APP_TRUST_*),
     * handed to wasmos_app_start so the package is verified once per spawn;
     * INVALID until admission sets it. */
    uint32_t trust;
    /* WASM entry signature, part of the module ABI: argc is always 4 and every
     * arg is 0. Real startup values reach the child through its spawn-info
     * buffer and svc_lookup, not through these. */
    uint32_t entry_argc;
    uint32_t entry_arg0;
    uint32_t entry_arg1;
    uint32_t entry_arg2;
    uint32_t entry_arg3;
    /* argv blob copied verbatim into the child's spawn-info buffer. Truncation
     * is the caller's problem: the request path bounds the length to this
     * array before it is stored. */
    uint32_t spawn_cli_args_len;
    /* PROC_SPAWN_PATH_TTY encoding: 0 = let pm_alloc_cli_tty pick, otherwise the
     * controlling tty is (requested_tty - 1).  Only meaningful for a child whose
     * manifest sets wants_tty. */
    uint32_t requested_tty;
    char spawn_cli_args[256];
    wasmos_app_instance_t app; /* runtime instance; torn down by wasmos_app_stop */
    char name[64];
} pm_app_state_t;

/* A PROC_IPC_WAIT that could not be answered at once because the child was
 * still alive. Held in the g_pm.waits list until pm_check_waits sees the child
 * exit, replies, and reaps it. owner_context_id is re-verified against the
 * reply endpoint's owner at that point, so a caller that died (or whose
 * endpoint was reused) is dropped rather than answered. */
typedef struct {
    uint8_t in_use;
    uint32_t pid; /* child being waited on */
    uint32_t reply_endpoint;
    uint32_t request_id;
    uint32_t owner_context_id;
    ipc_owed_t* reply; /* the reply's reservation; NULL once answered or dropped */
} pm_wait_state_t;

/* The single in-flight spawn slot. There is exactly one, so a second
 * synchronous spawn request while in_use is set is refused with
 * WASMOS_ERR_PROC_PM_BUSY rather than queued. Every in-flight spawn is a
 * synchronous one waiting for the child's readiness; the blob read itself is
 * performed inline before the child exists and is never pending here. */
typedef struct {
    uint8_t in_use;
    uint8_t is_sync; /* 1 = SPAWN_SYNC waiting for child readiness */
    uint32_t reply_endpoint;
    uint32_t request_id;
    uint32_t parent_pid;
    uint32_t parent_context_id;
    uint32_t fs_request_id;
    char name[32];
    /* SPAWN_SYNC-only fields (valid when is_sync == 1) */
    uint32_t sync_child_pid;
    uint64_t sync_timeout_ticks; /* deadline tick; 0 = no timeout */
    uint32_t app_flags;          /* desc.flags of spawned app, returned in resp.arg1 */
    ipc_owed_t* reply;           /* the reply's reservation; NULL once answered */
} pm_spawn_state_t;

/* Hardware access a spawn request asks for, assembled from the request and
 * handed to capability_set_spawn_profile once the child exists. Nothing here is
 * granted until that call succeeds; a rejected profile kills the child. */
typedef struct {
    uint8_t valid;      /* 0 = no caps requested; the profile is not applied */
    uint32_t cap_flags; /* DEVMGR_CAP_* bitmask from the request */
    /* Register windows in region-index order, of either kind (see
     * wasmos_region_grant_t). */
    uint32_t region_count;
    wasmos_region_grant_t regions[WASMOS_REGION_LIMIT];
    /* Interrupt identifiers the driver may route (wasmos_spawn_caps_v2_t). */
    uint32_t irq_count;
    uint32_t irqs[WASMOS_IRQ_GRANT_LIMIT];
    uint32_t dma_direction_flags; /* WASMOS_DMA_DIR_* */
    uint32_t dma_max_bytes;       /* per-context pinning budget */
    uint32_t dma_window_count;
    wasmos_dma_window_t dma_windows[PM_DMA_WINDOW_LIMIT];
    uint16_t pci_function; /* bdf, valid with DEVMGR_CAP_PCI_FUNCTION */
} pm_spawn_caps_t;

/* The requests whose answer needs a package read from the filesystem. */
typedef enum {
    PM_PATH_JOB_SPAWN = 1,     /* PROC_IPC_SPAWN_PATH */
    PM_PATH_JOB_SPAWN_SYNC,    /* PROC_IPC_SPAWN_PATH_SYNC */
    PM_PATH_JOB_SPAWN_WATCHED, /* PROC_IPC_SPAWN_WATCHED naming a path */
    PM_PATH_JOB_META_FILE,     /* PROC_IPC_MODULE_META_FILE */
    PM_PATH_JOB_APP_VERIFY,    /* PROC_IPC_APP_VERIFY */
    PM_PATH_JOB_SIGNED_FILE,   /* PROC_IPC_SIGNED_FILE_READ */
} pm_path_job_kind_t;

/* The step of a job's file read that is waiting for fs-manager's answer. */
typedef enum {
    PM_PATH_READ_IDLE = 0, /* nothing outstanding */
    PM_PATH_READ_STAT,
    PM_PATH_READ_OPEN,
    PM_PATH_READ_READ,
} pm_path_read_step_t;

/* One request the PM answers after reading a file through fs-manager
 * (docs/architecture/09-process-and-ipc.md, "Deferred Path Reads").
 *
 * The read is fs-manager's ordinary client protocol -- STAT for the size, OPEN,
 * then READs of at most one transfer buffer each -- with every step sent from
 * fs_reply_endpoint and answered on the PM's run loop, so the PM serves other
 * requests while the file arrives. The file collects in `data`, physical pages
 * the job owns, so its size is bounded by memory rather than by a transfer
 * buffer. `buf` is the PM-owned transfer buffer each step uses, lent to
 * fs-manager through `grant` for the length of one read.
 *
 * Records live in g_pm.path_jobs and are reused once `in_use` drops; a record
 * is only ever touched from the PM's own context. */
typedef struct {
    uint8_t in_use;
    uint8_t kind;      /* pm_path_job_kind_t */
    uint8_t step;      /* pm_path_read_step_t */
    uint8_t brokered;  /* path/args now name a broker plan's host executor */
    ipc_message_t msg; /* the request; answered when the job ends */
    /* With `brokered`: the registered runtime_tag of the broker whose plan
     * named the host executor. The child reports it as its runtime_tag and the
     * host package's own subsystem tag as its host_tag. Empty otherwise. */
    char broker_runtime_tag[WASMOS_SUBSYSTEM_TAG_LEN + 1];
    /* The reply's reservation, taken once the read has started; NULL once
     * answered or handed to g_pm.spawn. Dropped when the job is freed. */
    ipc_owed_t* reply;
    uint32_t owner_context;
    uint32_t parent_pid;
    uint32_t requester_cap_mask;
    uint32_t spawn_flags; /* PROC_SPAWN_PATH_FLAG_* (SPAWN, SPAWN_SYNC) */
    uint32_t timeout_ms;  /* SPAWN_SYNC */
    char path[256];
    uint32_t path_len;
    char args[256];
    uint32_t args_len;
    /* SPAWN_WATCHED: the validated request, its capabilities and the two
     * reserved lifecycle messages, cancelled if the job fails. */
    wasmos_spawn_watch_desc_t watch;
    pm_spawn_caps_t caps;
    ipc_owed_t* on_ready;
    ipc_owed_t* on_exit;
    /* SPAWN_WATCHED: the cause chain of a failed start, written into the
     * caller's descriptor with the failure reply; empty until a start fails. */
    wasmos_error_t watch_error;
    /* META_FILE: the validated request. */
    wasmos_module_meta_file_desc_t meta;
    /* APP_VERIFY: the validated request. */
    wasmos_app_verify_desc_t verify;
    /* SIGNED_FILE: the validated request. */
    wasmos_signed_file_desc_t signed_file;
    /* The read. */
    xfer_buffer_owner_t buf;
    uint8_t has_buf;
    xfer_buffer_borrow_t grant;
    uint8_t has_grant;
    uint32_t request_id; /* of the outstanding step */
    uint64_t deadline;   /* tick by which the outstanding step must answer */
    /* 1 while the step waits in g_pm.fs_reply_gate's FIFO for a place: it is
     * not sent yet, and `request_id` names no request. The step's request is
     * kept in send_type / send_args until the gate releases it. */
    uint8_t gated;
    uint32_t send_type;
    uint32_t send_args[4];
    int32_t fd; /* fs-manager's fd once opened, else -1 */
    uint8_t* data;
    uint64_t data_phys;
    uint32_t data_pages;
    uint32_t size; /* the file's size, from STAT */
    uint32_t got;  /* bytes of it in `data` */
    /* A spawn whose module names NEEDED libraries reads them before the child
     * exists (docs/architecture/41-dynamic-libraries.md, "Loading at Spawn"):
     * the main package moves to main_*, each library is read through the same
     * fields as the main package, from the search directories in turn, and
     * lands in `libs` (pm_link_lib_t, load order). A job that collects nothing
     * leaves `libs` zeroed, which list.h treats as an empty list. */
    uint8_t collecting;  /* the read in progress is a library's */
    uint8_t search_step; /* the search step being tried (pm_lib_search_dir) */
    uint32_t lib_next;   /* the index in `libs` of the library being read */
    list_t libs;
    char main_path[256];
    uint32_t main_path_len;
    uint8_t* main_data;
    uint64_t main_data_phys;
    uint32_t main_data_pages;
    uint32_t main_size;
} pm_path_job_t;

/* Parses a wasmos_spawn_caps_v2_t and its tail arrays (wasmos_driver_abi.h)
 * from payload_size bytes the caller has already copied out of, or validated
 * inside, the requester's buffer. The size must be exactly what the counts in
 * the header imply. Refuses unknown cap bits, excess region grants, a grant of
 * an unknown kind or without the capability bit its kind needs (io.port for an
 * I/O window, mmio.map for a memory-mapped one), an empty or out-of-range I/O
 * window, an empty, wrapping or not page-aligned memory window, an incomplete
 * DMA request, and interrupts beyond WASMOS_IRQ_GRANT_LIMIT or without
 * DEVMGR_CAP_IRQ. Interrupt identifiers are taken as given; the architecture's
 * irq_register decides which it routes. Returns 0 with caps valid, or
 * WASMOS_ERR_PROC_PM_BAD_CAPS. */
int pm_caps_from_v2(const uint8_t* payload, uint32_t payload_size, pm_spawn_caps_t* caps);

/* Whether the context requesting a spawn may put `caps` on the child. A profile
 * with any cap_flags bit set chooses the child's I/O windows, IRQ lines and DMA
 * windows, which its manifest alone does not, so it is authority the requester
 * hands over: only a holder of spawn.grant (CAP_SPAWN_GRANT) may ask for one.
 * No caps, or a profile with no bits set, only narrows the child and is open to
 * every requester. Returns 1 when allowed, 0 when refused; checked before the
 * child is created. */
int pm_caps_grant_allowed(uint32_t requester_context, const pm_spawn_caps_t* caps);

/* Whether `caps` grants a memory-mapped window overlapping, or an interrupt
 * identical to, one the kernel owns itself (the diagnosis doorbell UART,
 * diag_doorbell.h). Such a spawn is refused before the child is created, with
 * the KERNEL_OWNED_DEVICE code of the request's domain, so the device's driver
 * never starts. Returns 1 when it does, 0 otherwise (and for no caps). */
int pm_caps_kernel_owned(const pm_spawn_caps_t* caps);

/* Why a spawn carrying `caps` for `requester_context` is refused, decided before
 * the child is created. Authorization comes first: PM_CAPS_NOT_AUTHORIZED when
 * the requester may not put these grants on a child (pm_caps_grant_allowed),
 * then PM_CAPS_KERNEL_OWNED when they name a device the kernel owns
 * (pm_caps_kernel_owned), else PM_CAPS_ADMITTED. A requester without spawn.grant
 * is told only that, never which devices the kernel holds. Each spawn path
 * answers with the GRANT_NOT_AUTHORIZED or KERNEL_OWNED_DEVICE code of its own
 * error domain. */
typedef enum {
    PM_CAPS_ADMITTED = 0,
    PM_CAPS_NOT_AUTHORIZED,
    PM_CAPS_KERNEL_OWNED,
} pm_caps_refusal_t;

pm_caps_refusal_t pm_caps_refusal(uint32_t requester_context, const pm_spawn_caps_t* caps);

/* One entry of the flat name -> endpoint service table.
 *
 * `name` is sized for the LONGEST name any registration path accepts, which is
 * the descriptor path's WASMOS_SVC_NAME_MAX-1 characters plus NUL -- not the 16
 * characters the four packed IPC args of a lookup can carry. Sizing it for the
 * packed path instead truncates a descriptor-registered name into this field,
 * which both loses the NUL (leaving strcmp to read past the entry) and makes two
 * names sharing their first 16 characters collide onto one entry.
 *
 * Re-registration is allowed only by the owning context; another context asking
 * for a name already taken is refused. */
typedef struct {
    uint8_t in_use;
    uint32_t endpoint;
    uint32_t owner_context_id;
    uint32_t flags; /* WASMOS_SVC_FLAG_*, masked to WASMOS_SVC_FLAG_MASK */
    /* Given when the entry takes a name or a new owner claims it, counting
     * from 1, and never given again: /sys/services names the entry by it
     * (pm_sysfs_format.h). */
    uint32_t serial;
    char name[WASMOS_SVC_NAME_MAX];
} pm_service_entry_t;

/* Most participants a shutdown notifies. One slot per CONTEXT that owns a
 * registered service endpoint, not per registered name. */
#define WASMOS_PM_SHUTDOWN_MAX 32u

/* The orderly shutdown sequence's state (process_manager_shutdown.c).
 *
 * `requested` is the only field WRITTEN from another CPU -- the halting
 * process's, through kernel_system_shutdown_arm -- and is accessed with the
 * pm_atomic_* helpers for that reason. Everything else is written by
 * pm_shutdown_step on the PM's own CPU, after it has observed that store.
 *
 * `active` and `index` are READ from the halting process's CPU as well, by the
 * wait loop in kernel_system_shutdown, so they are accessed with the helpers
 * too. The pair is read as one forward-only quantity and never written there. */
typedef struct {
    uint32_t requested; /* armed by the halt/reboot host call */
    uint32_t reason;    /* WASMOS_SHUTDOWN_REASON_* */
    uint32_t active;    /* participants have been collected; read cross-CPU */
    uint8_t pending;    /* the participant at `index` has been notified */
    uint32_t count;
    uint32_t index; /* the participant being waited on */
    uint64_t deadline_ticks;
    uint8_t draining; /* every participant is done; waiting on the console */
    uint64_t drain_deadline_ticks;
    uint32_t pids[WASMOS_PM_SHUTDOWN_MAX]; /* notification order (shutdown_order.h) */
    uint32_t endpoints[WASMOS_PM_SHUTDOWN_MAX];
    uint32_t context_ids[WASMOS_PM_SHUTDOWN_MAX];
} pm_shutdown_state_t;

/* The whole of the process manager's state. Single instance (g_pm), zeroed
 * before process_manager_init runs. */
typedef struct {
    const boot_info_t* boot_info; /* borrowed from the bootloader; never freed */
    /* Endpoints the PM owns. All are IPC_ENDPOINT_NONE until the PM's first
     * entry call creates them, and the first five are read from other CPUs
     * through process_manager_*_endpoint(), so they must be accessed with the
     * pm_atomic_* helpers below. */
    uint32_t proc_endpoint; /* well-known request endpoint */
    uint32_t fs_endpoint;   /* the fs.vfs service, once registered */
    uint32_t block_endpoint;
    uint32_t fb_endpoint;
    uint32_t fs_reply_endpoint;     /* replies to the PM's own FS requests,
                                     * drained by pm_path_jobs_step */
    uint32_t fs_ctrl_endpoint;      /* answers to CLONE_CWD, drained by
                                     * pm_fs_ctrl_drain */
    uint32_t broker_reply_endpoint; /* drained synchronously inside the broker
                                     * spawn plan, deliberately NOT in select_id */
    uint32_t select_id;             /* select set over the endpoints above */
    uint32_t fs_request_id;
    uint32_t next_cli_tty; /* round-robin cursor over ttys 1..3 */
    uint8_t started;       /* endpoints and select set exist */
    /* Index of the "sysinit" boot module, or 0xFFFFFFFF when there is none. */
    uint32_t init_module_index;
    uint32_t module_count;
    list_t apps;  /* pm_app_state_t */
    list_t waits; /* pm_wait_state_t */
    pm_spawn_state_t spawn;
    list_t services;              /* pm_service_entry_t */
    uint32_t next_service_serial; /* pm_service_entry_t::serial of the next name */
    list_t path_jobs;             /* pm_path_job_t */
    list_t fs_orphans;            /* pm_fs_orphan_t: descriptors still to close */
    /* The send gates in front of fs_reply_endpoint and fs_ctrl_endpoint
     * (pm_fs_send_gate.h): every request the PM sends fs-manager from one of
     * them holds a place there until its answer arrives. */
    pm_fs_send_gate_t fs_reply_gate;
    pm_fs_send_gate_t fs_ctrl_gate;
    pm_shutdown_state_t shutdown;
    /* The reservation of the reply to the request being dispatched: set by the
     * run loop when it takes the request, cleared when a handler answers or
     * takes it, and dropped after dispatch if neither happened. */
    ipc_owed_t* reply;
} pm_state_t;

extern pm_state_t g_pm;

/* Reserved replies (process_manager_reply.c; docs/architecture/09-process-and-ipc.md,
 * "Reserved Replies"). */
/* Reserve the reply to `request`, taken from the PM endpoint `server`, into
 * *out. Returns 0 with *out set; 0 with *out NULL when the request's source is
 * no live message endpoint, so nobody can be answered; or
 * WASMOS_ERR_PROC_PM_REPLY_RESERVE when the kernel has no memory for the
 * record, in which case the request must not be performed. */
int pm_reply_reserve(uint32_t server, const ipc_message_t* request, ipc_owed_t** out);
/* Answer with `resp` through *reply, consuming it, or with an ordinary send to
 * resp->destination when *reply holds no reservation. Returns 0, or
 * WASMOS_ERR_PROC_PM_REPLY_SEND when the ordinary send was refused; a reserved
 * reply cannot fail. */
int pm_reply_to(uint32_t pm_context_id, ipc_owed_t** reply, const ipc_message_t* resp);
/* pm_reply_to through g_pm.reply: the answer to the request being dispatched. */
int pm_reply(uint32_t pm_context_id, const ipc_message_t* resp);
/* Move the dispatched request's reservation out of g_pm.reply, for a record
 * that answers it later. */
ipc_owed_t* pm_reply_take(void);
/* Give a reservation up without answering, and clear *reply. */
void pm_reply_drop(ipc_owed_t** reply);
/* The type of the failure reply to a request of `type` the PM answers on its
 * proc endpoint -- SVC_IPC_ERROR for the registry's requests, PROC_IPC_ERROR
 * for the rest -- or 0 for a type it does not answer: WASMOS_IPC_SHUTDOWN_DONE,
 * replies from services the PM asked, and unknown types. */
uint32_t pm_request_error_type(uint32_t type);
/* pm_request_error_type(type) != 0: the ipc_reply_request_fn of the proc
 * endpoint, so the reply bound refuses only requests the PM answers. */
int pm_answers_request(uint32_t type);
/* Refuse `request`, whose reply could not be reserved, with an ordinary send of
 * `error_type` carrying WASMOS_ERR_PROC_PM_REPLY_RESERVE in arg1 (arg0 = the
 * request type), from `server`. A refusal that meets a full queue is logged. */
void pm_reply_unreserved(uint32_t pm_context_id, uint32_t server, const ipc_message_t* request,
                         uint32_t error_type);
/* One-shot latches so each "owner check refused a request" path prints its
 * test marker exactly once instead of on every occurrence. */
extern uint8_t g_pm_wait_owner_deny_logged;
extern uint8_t g_pm_kill_owner_deny_logged;
extern uint8_t g_pm_status_owner_deny_logged;
extern uint8_t g_pm_spawn_owner_deny_logged;

/* Acquire/release access to the endpoint fields of g_pm, which the PM writes on
 * its own CPU and other CPUs read through the process_manager_*_endpoint()
 * accessors. Use these for those fields and nothing else -- the rest of g_pm is
 * PM-private and needs no synchronisation. */
static inline uint32_t pm_atomic_load_u32(const uint32_t* ptr) {
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
}

static inline void pm_atomic_store_u32(uint32_t* ptr, uint32_t value) {
    __atomic_store_n(ptr, value, __ATOMIC_RELEASE);
}

/* Service names travel in the four 32-bit IPC args as up to 16 little-endian
 * bytes, NUL-terminated only if shorter. pm_unpack_name_args writes at most
 * out_len-1 characters plus a NUL (a 16-character name is thus truncated in a
 * 16-byte buffer); pm_pack_name_args zero-fills out[4] first and drops anything
 * past 16 characters. Neither reports truncation. */
void pm_unpack_name_args(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, char* out,
                         uint32_t out_len);
void pm_pack_name_args(const char* name, uint32_t out[4]);
/* Next controlling tty for a child that declared WANTS_TTY, cycling 1,2,3,1,...
 * tty 0 is never handed out, and an out-of-range cursor folds back to 1. */
uint32_t pm_alloc_cli_tty(void);

/* Access to a transfer buffer a client names in a request
 * (process_manager_client_buffer.c). PM acts with the client's own authority:
 * `client_context` owns buffer `buffer_id`, or holds a borrow on it with READ
 * (to read) or WRITE (to write) -- the authority of the client's own
 * xfer_buffer_read / xfer_buffer_write (docs/architecture/12-dma-transfers.md,
 * "Copies"). Every range is bounded by the object's own size, never by the
 * default capacity xfer_buffer_size reports, and each copy holds a frame
 * reference on the pages it touches for its duration (xfer_buffer_copy_out /
 * xfer_buffer_copy_in), so a release or the client's exit meanwhile cannot
 * hand those frames to anyone else under PM's copy. Each returns
 * WASMOS_ERR_NONE or the packed xfer_buffer.* code of the refusal; nothing is
 * copied on a refusal.
 *
 * TODO(#1071): no request requires the client to lend its buffer to PM, so
 * PM's access rests on the client's own authority rather than on a grant the
 * client made for the request (pm_lent_region_pin); whether to require one is
 * an open decision. */

/* The size of the client's buffer, in bytes. */
int pm_client_buffer_size(uint32_t client_context, uint32_t buffer_id, uint32_t* out_size);
/* Copy `len` bytes at `offset` of the client's buffer into `dst`. */
int pm_client_buffer_read(uint32_t client_context, uint32_t buffer_id, uint32_t offset,
                          uint32_t len, void* dst);
/* Copy `len` bytes from `src` into the client's buffer at `offset`. */
int pm_client_buffer_write(uint32_t client_context, uint32_t buffer_id, uint32_t offset,
                           uint32_t len, const void* src);
/* The string at offset 0 of the client's buffer into out[out_len], cut at
 * out_len - 1 bytes or at the end of the buffer and always NUL-terminated
 * (out[0] is NUL on a refusal). */
int pm_client_buffer_read_string(uint32_t client_context, uint32_t buffer_id, char* out,
                                 uint32_t out_len);
/* The wasmos_spawn_caps_v2_t payload of `payload_size` bytes at offset 0 of the
 * client's buffer, copied out and parsed into *caps (pm_caps_from_v2). Returns
 * 0, WASMOS_ERR_PROC_PM_BAD_CAPS for a size outside [header, largest payload
 * pm_caps_from_v2 accepts] (nothing is read) or a payload it refuses, or
 * WASMOS_ERR_PROC_PM_CALLER_FSBUF when the buffer cannot be read. */
int pm_client_buffer_read_caps_v2(uint32_t client_context, uint32_t buffer_id,
                                  uint32_t payload_size, pm_spawn_caps_t* caps);

/* A region of a transfer buffer a client lent PM, pinned for PM to touch from
 * the kernel (doc 12, "Buffer ownership"): `ptr` is its kernel VA. */
typedef struct {
    uint8_t* ptr;
    uint64_t phys_base;
    uint64_t pages;
} pm_lent_region_t;

/* Pin `size` bytes at `off` of buffer `buffer_id`, which the process of
 * `client_context` must have lent PM (`pm_context_id`) with at least `flags`
 * (xfer_buffer_check_lent): a server acting on a buffer a request names may
 * only use the grant that client made, never one another client made. The
 * frames are held (xfer_buffer_cpu_pin) until pm_lent_region_unpin, so a
 * release or the client's end meanwhile cannot hand them to someone else under
 * PM's copy. WASMOS_ERR_NONE, or WASMOS_ERR_PROC_PM_CALLER_FSBUF for a buffer
 * not so lent, without the rights, or a range outside it. */
int pm_lent_region_pin(uint32_t pm_context_id, uint32_t client_context, uint32_t buffer_id,
                       uint32_t flags, uint32_t off, uint32_t size, pm_lent_region_t* out);
/* Drop the frame references pm_lent_region_pin took. */
void pm_lent_region_unpin(pm_lent_region_t* region);

/* Advance the shutdown sequence by one step, from the PM's dispatch loop. A
 * no-op until kernel_system_shutdown_arm has been called; does not return once
 * the last participant has answered or been passed over. */
void pm_shutdown_step(uint32_t pm_context_id);
/* Retire the outstanding participant on a WASMOS_IPC_SHUTDOWN_DONE. Ignores a
 * reply from any endpoint other than the one currently waited on, so a late
 * answer from a participant already passed over cannot retire its successor. */
void pm_shutdown_note_done(const ipc_message_t* msg);

/* Bind `name` to `endpoint`. Re-binding an existing name is allowed only for
 * its current owner; a different owner is refused. Returns 0, or -1 on an
 * ownership clash, when no slot could be allocated, or when `name` does not fit
 * pm_service_entry_t::name -- it is REFUSED here rather than truncated, because
 * a truncated name both loses its NUL and can collide with an unrelated one.
 *
 * Both callers truncate before this point, so the refusal is a backstop rather
 * than a path anything reaches: the registration helpers copy at most
 * WASMOS_SVC_NAME_MAX-1 characters into the descriptor, and
 * pm_handle_service_register_desc copies out of it under the same bound. */
int pm_service_set(const char* name, uint32_t endpoint, uint32_t owner_context_id, uint32_t flags);
/* Endpoint bound to `name`, or IPC_ENDPOINT_NONE if the name is unknown. Note
 * the sentinel: 0 is a possible endpoint id, so a zero return is not "absent". */
uint32_t pm_service_lookup(const char* name);
/* The registered service name an endpoint serves, or NULL when it is private.
 * Lock-free for the NMI diagnostic path; see the definition. */
const char* pm_service_name_for_endpoint(uint32_t endpoint);
/* Mirror a registration into the g_pm fast-path endpoint fields for the handful
 * of names the PM itself needs ("fs.vfs", "fs", "block", "vt", "fb"). A plain
 * "fs" registration does NOT displace an already-known fs.vfs endpoint, so
 * path-based spawns stay on the VFS once it exists. Unknown names are ignored. */
void pm_update_well_known_service_endpoint(const char* name, uint32_t endpoint);
/* SVC_IPC_REGISTER_REQ: register msg->source itself under the packed name in
 * arg0..arg3. Returns 0 / -1 per the file-level convention. */
int pm_handle_service_register(uint32_t pm_context_id, const ipc_message_t* msg);
/* SVC_IPC_REGISTER_DESC_REQ: register the endpoint named by a
 * svc_register_desc_t in the caller's transfer buffer (arg1 = byte length,
 * arg2 = buffer_id), replying on msg->source, which must be a DEDICATED reply
 * endpoint distinct from the service endpoint being registered. Refuses a
 * service endpoint owned by anyone other than the reply endpoint's owner, and a
 * v2+ class claim from a context without CAP_SVC_CLASS_REGISTER. */
int pm_handle_service_register_desc(uint32_t pm_context_id, const ipc_message_t* msg);
/* SVC_IPC_LOOKUP_REQ: resolve the packed name in arg0..arg3. An unknown name is
 * still a successful reply -- resp.arg0 carries (uint32_t)-1 rather than an
 * error. */
int pm_handle_service_lookup(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_service_lookup_class(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_class_subscribe(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_class_unsubscribe(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_class_unregister(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_name_subscribe(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_name_unsubscribe(uint32_t pm_context_id, const ipc_message_t* msg);
/* Periodic exit-driven sweep over both service tables: drop class providers and
 * subscribers whose owner has died (firing REMOVE events) and free the flat-table
 * names those owners held. Called from the PM run loop, so a name or instance is
 * reusable by the next process to serve that role. */
void pm_services_reap(uint32_t pm_context_id);
/* Non-zero while the process of `owner_context_id` exists and has not exited:
 * whether a service entry or class provider still has someone behind it. */
int pm_service_owner_alive(uint32_t owner_context_id);

/* The process manager as a sysfs owner (process_manager_sysfs.c;
 * docs/architecture/40-sysfs.md): it registers services/, class/ and proc/ as
 * LISTED_DIRs with every sysfs that appears and answers their LIST, LOOKUP and
 * RENDER requests from its own tables on `owner_endpoint`, an endpoint of the
 * PM's context in the select set its loop parks on. pm_sysfs_init is called
 * once the PM's endpoints exist; pm_sysfs_poll drains the owner endpoint and
 * never waits. */
int pm_sysfs_init(uint32_t pm_context_id, uint32_t owner_endpoint);
void pm_sysfs_poll(uint32_t pm_context_id);
/* PROC_IPC_SUBSYSTEM_REGISTER_BROKER / PROC_IPC_EXEC_HANDLER_REGISTER: both
 * require CAP_SUBSYSTEM_REGISTER on the caller and a descriptor in the caller's
 * transfer buffer (arg1 = length, arg2 = buffer_id) whose declared endpoint the
 * caller must own. Registrations are dropped automatically when the owning
 * context exits (wasmos_subsystem_registry_drop_owner). */
int pm_handle_subsystem_register_broker(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_exec_handler_register(uint32_t pm_context_id, const ipc_message_t* msg);

/*
 * Spawn handlers. Three axes: how the image is named (boot-module index, or a
 * path read through the FS service), whether hardware capabilities come with
 * it, and whether the reply is immediate or deferred.
 *
 * The plain and _caps forms spawn the child, unpark it, and reply with its pid
 * straight away. The _sync forms reply only once the child announces readiness:
 * they take the single g_pm.spawn slot (returning WASMOS_ERR_PROC_PM_BUSY if it
 * is already taken), return 0 WITHOUT having replied, and are completed later
 * by pm_poll_spawn or by the child's own PROC_IPC_NOTIFY_READY. A caller that
 * asks for a timeout gets a PROC_IPC_ERROR when the deadline passes.
 *
 * Every child is spawned parked, so capabilities, cwd inheritance and auto-reap
 * are applied before its first instruction. A child whose capability profile is
 * rejected is killed rather than started unprivileged.
 */
int pm_handle_spawn(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_spawn_caps_v2(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_spawn_path(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_spawn_watched(uint32_t pm_context_id, const ipc_message_t* msg);

/* The packed code a refused spawn answers its requester with, whichever path
 * spawned it: a proc_spawn code from pm_spawn_from_buffer or pm_spawn_module
 * (UNTRUSTED, BAD_PACKAGE, APP_SLOT_ALLOC, ...) as it is, else `otherwise`, the
 * path's own code for the kernel's process creation failing
 * (process_manager_errors.c). */
int32_t pm_spawn_refusal(int rc, int32_t otherwise);
/* The cause chain of a failed spawn step, into `err`: a proc_spawn code stands
 * alone; a process-domain code from the kernel's process creation is the cause
 * under `head` -- the process manager is the seam over the process table, and
 * wraps (doc 34, Propagation policy). The process manager's frames carry
 * `origin`, its pid; the kernel's carries 0. Returns the head, the code a
 * one-word reply carries. */
int32_t pm_spawn_error(wasmos_error_t* err, int rc, int32_t head, uint32_t origin);
/* The directory step `step` of a link set's library search tries
 * (process_manager_lib_search.c; doc 41, "Naming and Search"): the fixed
 * directories in order -- /wasmos/system/lib, /user/lib and, in a
 * configuration that builds the examples volume, /examples/lib -- then the
 * requester's own directory `own` (own_len bytes, NULL when the requester's
 * path names none). Returns 1 with *dir and *dir_len set, 0 when the step tries
 * nothing (the requester has no directory), -1 past the last step. */
int pm_lib_search_dir(uint32_t step, const char* own, uint32_t own_len, const char** dir,
                      uint32_t* dir_len);
int pm_handle_spawn_sync(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_spawn_path_sync(uint32_t pm_context_id, const ipc_message_t* msg);
/* PROC_IPC_NOTIFY_READY: latch the sender's ready flag, complete a pending
 * synchronous spawn if this is the child it was waiting for, and then ack the
 * sender. The ack is sent last on purpose -- acking first lets the child resume
 * and destroy its endpoint before the parent has been unblocked. */
int pm_handle_notify_ready(uint32_t pm_context_id, const ipc_message_t* msg);
/* Index of the boot module whose WASMOS-APP name matches, or 0xFFFFFFFF when
 * there is no match, no module list, or the module fails to parse. */
uint32_t pm_find_module_index_by_name(const char* name);
/* Advance the single in-flight spawn: reply when the child reports ready, or
 * fail it if its deadline passed or it died first. No-op when nothing is in
 * flight. Called once per PM dispatch. */
void pm_poll_spawn(uint32_t pm_context_id);
/* Advance the deferred path reads: drain fs_reply_endpoint, step the job each
 * answer belongs to, and fail a job whose outstanding step passed its deadline.
 * Called once per PM dispatch. */
void pm_path_jobs_step(uint32_t pm_context_id);
/* Drain fs_ctrl_endpoint, freeing g_pm.fs_ctrl_gate's places by the answers it
 * holds; the answers themselves carry nothing the PM acts on. Called once per
 * PM dispatch. */
void pm_fs_ctrl_drain(uint32_t pm_context_id);
/* Answer every parked PROC_IPC_WAIT whose child has now exited, then reap that
 * child. A waiter whose reply endpoint no longer belongs to the context that
 * registered it is dropped without a reply. Called once per PM dispatch. */
void pm_check_waits(uint32_t pm_context_id);
/* Release the app slots of children that have exited: waits on each (as
 * `owner`, which must be their parent), stops the runtime instance and frees
 * any PM-owned image copy. Children of another parent are left alone. */
void pm_reap_apps(process_t* owner);
/* First free pm_wait_state_t in g_pm.waits, extending the list if none is free.
 * Returns NULL only when the allocation fails. The slot is returned with
 * in_use still 0; the caller sets it. */
pm_wait_state_t* pm_wait_slot_acquire(void);

/* Driver metadata for one boot module. _meta packs the answer into the four
 * reply args; _meta_desc writes a wasmos_module_meta_desc_t into the caller's
 * transfer buffer (arg2 = buffer_id, arg3 = offset) because the region list is
 * variable-length; _meta_path resolves an initfs path to a module index first.
 * All three refuse a module that is not a driver, and an out-of-range match
 * index, with the corresponding WASMOS_ERR_PROC_PM_META_* code. */
int pm_handle_module_meta_desc(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_module_meta_file(uint32_t pm_context_id, const ipc_message_t* msg);
/* PROC_IPC_APP_ASSET: copy an asset of a running process's package into the
 * caller's region (wasmos_app_asset_desc_t), verbatim. Replies itself on
 * success; returns 0, or a WASMOS_ERR_PROC_PM_* code for the caller to send. */
int pm_handle_app_asset(uint32_t pm_context_id, const ipc_message_t* msg);
/* PROC_IPC_APP_VERIFY: start reading the package at the path in the caller's
 * wasmos_app_verify_desc_t; the reply follows once the read completes. Returns
 * 0, or a WASMOS_ERR_PROC_PM_* code for the caller to send. */
int pm_handle_app_verify(uint32_t pm_context_id, const ipc_message_t* msg);
/* PROC_IPC_SIGNED_FILE_READ: start reading the signed file at the path in the
 * caller's wasmos_signed_file_desc_t; the reply follows once the read
 * completes and the file is verified. Returns 0, or a WASMOS_ERR_PROC_PM_*
 * code for the caller to send. */
int pm_handle_signed_file_read(uint32_t pm_context_id, const ipc_message_t* msg);
int pm_handle_module_meta_path(uint32_t pm_context_id, const ipc_message_t* msg);

#endif

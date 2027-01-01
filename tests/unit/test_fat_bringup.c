/* Host unit test for fs-fat's bring-up (src/drivers/fs/fat/fs_fat.c): the whole
 * driver, from `initialize` to its ready notification, against a scripted
 * kernel, process manager and block server.
 *
 * The driver is linked unchanged. WASMOS_WASM_IMPORT expands to nothing off
 * wasm, so the host calls it reaches are the definitions below. The peers are
 * modelled as the concurrent processes they are: a request is recorded when it
 * is sent and answered only once the driver WAITS, so an answer is never
 * already there when a send returns. A wait with nothing to deliver runs the
 * case's next scripted step -- a peer ending, a successor registering, the
 * mount owner pulling the backend's identity -- and a case ends when the driver
 * waits with the script exhausted.
 *
 * What a case observes is what the driver sent and how it waited. A blocking
 * receive on ONE endpoint that an answer is owed to is a synchronous
 * request/reply: nothing arriving anywhere else can be handled while it lasts
 * (docs/architecture/09-process-and-ipc.md, "Synchronous request/response IPC").
 *
 * Channels (docs/architecture/33-completion-ports.md) run on the simulated
 * kernel of chan_sim.c: the driver's channel service is a party of it, its
 * doorbell is a simulated notification the select set watches, and what the
 * simulated kernel sends the driver's service endpoint (offers, hangups) is
 * delivered to that endpoint here. fs-manager's side is a client party of
 * the same kernel, driven by the real channel library.
 *
 * The driver keeps file-scope state, so every case runs in a forked child.
 */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "wasmos_driver_abi.h"
#include "wasmos_status.h"

#include "chan_sim.h"
#include "fs_backend_trust.h"
#include "fat_block.h"
#include "fat_types.h"
#include "wasmos_constants.h"

/* The FAT headers bring wasmos/api.h (through wasmos/fs_listing.h), so the
 * stubs below are checked against the real host-call declarations. */

int32_t initialize(void);

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* --- the scripted world ---------------------------------------------------- */

#define PROC_EP 5
#define FSMGR_EP 6
#define VOLMGR_EP 7
#define SERVER_EP 30
#define SUCCESSOR_EP 31
#define DRIVER_EP_BASE 100
#define DRIVER_EP_MAX 16
#define QUEUE_MAX 32
#define SENT_MAX 96
#define BUFFER_MAX 24
/* Large enough for the block layer's staging buffer (one sector of the largest
 * size FAT permits), the biggest object the driver acquires. */
#define BUFFER_BYTES ((int32_t)FAT_MAX_SECTOR_BYTES)
#define GRANT_MAX 48
#define WORK_MAX 16
#define SYNC_WAIT_MAX 16

static const char k_device_id[] = "block:test:0";
/* The driver's startup arguments; a case may name others before it runs. */
static const char* g_startup_args = "id=block:test:0 mount=/mnt ";

/* Exits of a run, through g_exit. */
enum { EXIT_RETURNED = 1, EXIT_IDLE, EXIT_STALLED, EXIT_OVERFLOW };
static jmp_buf g_exit;

/* The driver's endpoints, in creation order. */
typedef struct {
    wasmos_ipc_message_t q[QUEUE_MAX];
    int count;
    /* Answers owed to this endpoint: requests sent from it and not yet answered. */
    int owed;
    int32_t owed_type; /* the request the last one answers */
    /* A peer has been told of this endpoint: it was the source of a send or was
     * named in a subscription or a registration. An endpoint no peer knows can
     * never receive anything, so a wait on it is a park, not an exchange. */
    int known;
} endpoint_t;

static endpoint_t g_eps[DRIVER_EP_MAX];
static int g_ep_count;

/* Every send, in order. */
static wasmos_ipc_message_t g_sent[SENT_MAX];
static int g_sent_count;

/* Transfer buffers. Owner 0 is the driver; anything else is a peer's endpoint. */
typedef struct {
    int live;
    int32_t owner;
    uint8_t bytes[BUFFER_BYTES];
} buffer_t;
static buffer_t g_buffers[BUFFER_MAX];

typedef struct {
    int live;
    int32_t buffer;
    int32_t grantee;
    int32_t flags;
} grant_t;
static grant_t g_grants[GRANT_MAX];

/* Requests the peers have received and not yet answered. */
static wasmos_ipc_message_t g_work[WORK_MAX];
static int g_work_count;

/* The block server: the endpoint of the live instance, or -1. */
static int32_t g_live_server = SERVER_EP;
/* Whether that instance is registered under the `block` class. */
static int g_server_registered = 1;
/* Withheld answers: the server receives the request and sits on it. */
static int g_hold_identify;
static int g_hold_reads;
/* What IDENTIFY answers: a descriptor, or this BLOCK_IPC_ERROR code if nonzero. */
static wasmos_block_descriptor_t g_descriptor;
static int32_t g_identify_error;
/* The volume manager publishes this driver's volume under the `volume` class. */
static int g_volume_published = 1;
/* An endpoint the `block` enumeration names although its owner has ended: the
 * registry's record of an instance whose REMOVE is still to come. -1 for none. */
static int32_t g_stale_provider = -1;
/* The live server's ADD reaches the driver ahead of the enumeration's answer. */
static int g_announce_before_enumeration;
/* Enumerations asked for, by class. */
static int g_block_enumerations;
static int g_volume_enumerations;

/* The disk: sector 0, and with g_file_on_disk one file, BIG.BIN, of
 * FILE_SECTORS sectors in clusters of g_spc sectors, its i-th cluster
 * g_file_cluster[i] (build_file_on_disk); every other sector reads as zeros. */
static uint8_t g_boot_sector[FAT_SECTOR_SIZE];
static int g_file_on_disk;
#define FILE_SECTORS 8u
static uint32_t g_spc = 1u;
static uint32_t g_file_cluster[FILE_SECTORS];
#define FAT1_LBA 1u
#define ROOT_LBA 161u /* 1 reserved + 2 FATs of 80 sectors */
#define DATA_LBA 193u /* + 512 root entries, 32 sectors; cluster 2 */
static uint8_t g_fat_sector[FAT_SECTOR_SIZE];
static uint8_t g_root_sector[FAT_SECTOR_SIZE];

/* Byte `at` of BIG.BIN, position-dependent so a sector landed at the wrong
 * offset fails the comparison. */
static uint8_t file_byte(uint32_t at) {
    return (uint8_t)(0x31u + (at * 7u + at / FAT_SECTOR_SIZE) % 0xC3u);
}

/* Sector `lba` of the disk into `out`. */
static void disk_sector(uint32_t lba, uint8_t* out) {
    memset(out, 0, FAT_SECTOR_SIZE);
    if (lba == 0u) {
        memcpy(out, g_boot_sector, FAT_SECTOR_SIZE);
    } else if (g_file_on_disk && lba == FAT1_LBA) {
        memcpy(out, g_fat_sector, FAT_SECTOR_SIZE);
    } else if (g_file_on_disk && lba == ROOT_LBA) {
        memcpy(out, g_root_sector, FAT_SECTOR_SIZE);
    } else if (g_file_on_disk) {
        for (uint32_t f = 0; f < FILE_SECTORS; ++f) {
            if (lba != DATA_LBA + (g_file_cluster[f / g_spc] - 2u) * g_spc + f % g_spc) {
                continue;
            }
            for (uint32_t i = 0; i < FAT_SECTOR_SIZE; ++i) {
                out[i] = file_byte(f * FAT_SECTOR_SIZE + i);
            }
        }
    }
}

/* Reads the block server took, in order. */
typedef struct {
    uint32_t lba;
    uint32_t count;
    uint32_t dst_buffer;
    uint32_t dst_borrow;
    uint32_t dst_offset;
    int direct; /* landed in a buffer the server holds a simulated reborrow of */
} block_read_t;
#define BLOCK_READS_MAX 64
static block_read_t g_block_reads[BLOCK_READS_MAX];
static int g_block_read_count;

/* The block server's context in the simulated kernel, and its endpoint there:
 * the grantee of the driver's reborrows of a channel's result target. */
#define SERVER_CTX 30u
static uint32_t g_server_sim_ep;
/* The driver's reborrows of simulated borrows (wasmos_xfer_buffer_reborrow),
 * and how many are live. */
#define ZC_MAX 16
static struct {
    uint32_t id;
    uint32_t upstream;
    int live;
} g_zc[ZC_MAX];
static int g_zc_count;
static int g_zc_live;

/* The process manager's records. */
static int32_t g_follow_endpoint = -1;
static int g_registered;
static svc_register_desc_t g_registration;
static int g_ready_notified;
static int g_name_subscriptions;
static int g_name_lookups;

/* Waits on one endpoint for an answer owed to it, by the request awaited. */
static int32_t g_sync_waits[SYNC_WAIT_MAX];
static int g_sync_wait_count;
/* wasmos_sched_yield calls: a driver polling for something instead of waiting. */
static int g_yields;
/* An endpoint whose queue stays full: every send to it is WASMOS_FULL. */
static int32_t g_full_dest;
static int g_full_attempts;

static uint32_t g_ticks;

/* The case's script: one step per wait that found nothing to deliver. Returns 0
 * once it has nothing left. */
static int (*g_script)(int step);
static int g_step;

static endpoint_t* ep_of(int32_t id) {
    if (id < DRIVER_EP_BASE || id >= DRIVER_EP_BASE + g_ep_count) {
        return 0;
    }
    return &g_eps[id - DRIVER_EP_BASE];
}

/* Deliver a message to one of the driver's endpoints. */
static void deliver(int32_t endpoint, int32_t type, int32_t request_id, int32_t source,
                    int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    endpoint_t* ep = ep_of(endpoint);
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.request_id = request_id;
    m.source = source;
    m.destination = endpoint;
    m.arg0 = arg0;
    m.arg1 = arg1;
    m.arg2 = arg2;
    m.arg3 = arg3;
    if (!ep || ep->count >= QUEUE_MAX) {
        longjmp(g_exit, EXIT_OVERFLOW);
    }
    ep->q[ep->count++] = m;
}

/* Answer `req`: a reply to its source, which settles one owed answer. */
static void answer(const wasmos_ipc_message_t* req, int32_t type, int32_t arg0, int32_t arg1) {
    endpoint_t* ep = ep_of(req->source);
    if (ep && ep->owed > 0) {
        ep->owed--;
    }
    deliver(req->source, type, req->request_id, req->destination, arg0, arg1, 0, 0);
}

static int granted(int32_t buffer, int32_t grantee, int32_t flags) {
    for (int i = 0; i < GRANT_MAX; ++i) {
        if (g_grants[i].live && g_grants[i].buffer == buffer && g_grants[i].grantee == grantee &&
            (g_grants[i].flags & flags) == flags) {
            return 1;
        }
    }
    return 0;
}

static buffer_t* buffer_of(int32_t id) {
    if (id <= 0 || id >= BUFFER_MAX || !g_buffers[id].live) {
        return 0;
    }
    return &g_buffers[id];
}

/* The process manager's side of one request. */
static void pm_serve(const wasmos_ipc_message_t* req) {
    switch (req->type) {
    case SVC_IPC_SUBSCRIBE_CLASS_REQ: {
        endpoint_t* notify = ep_of(req->arg0);
        g_follow_endpoint = req->arg0;
        if (notify) {
            notify->known = 1;
        }
        answer(req, SVC_IPC_SUBSCRIBE_CLASS_RESP, 0, 0);
        break;
    }
    case SVC_IPC_LOOKUP_CLASS_REQ: {
        buffer_t* b = buffer_of(req->arg0);
        svc_class_entry_t entry;
        int32_t count = 0;
        memset(&entry, 0, sizeof(entry));
        if (!b) {
            answer(req, SVC_IPC_ERROR, req->type, WASMOS_ERR_PROC_PM_CALLER_FSBUF);
            break;
        }
        if (strcmp((const char*)b->bytes, "block") == 0) {
            g_block_enumerations++;
            if (g_stale_provider >= 0) {
                entry.instance = wasmos_block_fingerprint(k_device_id);
                entry.endpoint = (uint32_t)g_stale_provider;
                count = 1;
            } else if (g_live_server >= 0 && g_server_registered) {
                entry.instance = wasmos_block_fingerprint(k_device_id);
                entry.endpoint = (uint32_t)g_live_server;
                count = 1;
                if (g_announce_before_enumeration && g_follow_endpoint >= 0) {
                    deliver(g_follow_endpoint,
                            SVC_IPC_CLASS_EVENT,
                            0,
                            PROC_EP,
                            SVC_CLASS_EVENT_ADD,
                            (int32_t)entry.instance,
                            g_live_server,
                            0);
                }
            }
        } else if (strcmp((const char*)b->bytes, "volume") == 0) {
            g_volume_enumerations++;
            if (g_volume_published) {
                entry.instance = wasmos_block_fingerprint("volume:block:test:0");
                entry.endpoint = VOLMGR_EP;
                count = 1;
            }
        }
        if (count > 0 && req->arg1 > 0) {
            memcpy(b->bytes, &entry, sizeof(entry));
        }
        answer(req, SVC_IPC_LOOKUP_CLASS_RESP, count, 0);
        break;
    }
    case SVC_IPC_REGISTER_DESC_REQ: {
        buffer_t* b = buffer_of(req->arg2);
        endpoint_t* service;
        if (!b) {
            answer(req, SVC_IPC_ERROR, req->type, WASMOS_ERR_PROC_PM_CALLER_FSBUF);
            break;
        }
        memcpy(&g_registration, b->bytes, sizeof(g_registration));
        g_registered = 1;
        service = ep_of((int32_t)g_registration.service_endpoint);
        if (service) {
            service->known = 1;
        }
        answer(req, SVC_IPC_REGISTER_RESP, 0, 0);
        break;
    }
    case SVC_IPC_SUBSCRIBE_NAME_REQ: {
        /* The trust rule's `fs.vfs` subscription; its events go to the
         * descriptor's notify endpoint. */
        buffer_t* b = buffer_of(req->arg0);
        if (b) {
            svc_name_subscribe_desc_t desc;
            memcpy(&desc, b->bytes, sizeof(desc));
            endpoint_t* notify = ep_of((int32_t)desc.notify_endpoint);
            if (notify) {
                notify->known = 1;
            }
        }
        g_name_subscriptions++;
        answer(req, SVC_IPC_SUBSCRIBE_NAME_RESP, 0, 0);
        break;
    }
    case SVC_IPC_LOOKUP_REQ:
        /* `fs.vfs` is fs-manager's endpoint, whose owner is its context. */
        g_name_lookups++;
        answer(req, SVC_IPC_LOOKUP_RESP, FSMGR_EP, 0);
        break;
    case PROC_IPC_NOTIFY_READY:
        /* Its acknowledgement goes to an endpoint the driver never reads. */
        g_ready_notified = 1;
        break;
    default:
        break;
    }
}

/* The block server's side of one request. Returns 0 when it sits on it. */
static int server_serve(const wasmos_ipc_message_t* req) {
    const int32_t server = req->destination;
    if (req->type == BLOCK_IPC_IDENTIFY_REQ) {
        buffer_t* b = buffer_of(req->arg1);
        if (g_hold_identify) {
            return 0;
        }
        if (g_identify_error != 0) {
            answer(req, BLOCK_IPC_ERROR, g_identify_error, 0);
        } else if (!b || !granted(req->arg1, server, WASMOS_BUFFER_GRANT_WRITE)) {
            answer(req, BLOCK_IPC_ERROR, WASMOS_ERR_BLOCK_DEV_NO_DESCRIPTOR, 0);
        } else {
            memcpy(b->bytes, &g_descriptor, sizeof(g_descriptor));
            answer(req, BLOCK_IPC_IDENTIFY_RESP, 0, (int32_t)sizeof(g_descriptor));
        }
        return 1;
    }
    if (req->type == BLOCK_IPC_READ_REQ) {
        buffer_t* b = buffer_of(req->arg0);
        wasmos_block_request_t desc;
        if (g_hold_reads) {
            return 0;
        }
        if (!b || !granted(req->arg0, server, WASMOS_BUFFER_GRANT_READ)) {
            answer(req, BLOCK_IPC_ERROR, WASMOS_ERR_BLOCK_DEV_BAD_REQUEST, 0);
            return 1;
        }
        memcpy(&desc, b->bytes, sizeof(desc));
        if (g_block_read_count < BLOCK_READS_MAX) {
            block_read_t* r = &g_block_reads[g_block_read_count++];
            r->lba = (uint32_t)desc.lba;
            r->count = desc.sector_count;
            r->dst_buffer = desc.dst_buffer_id;
            r->dst_borrow = desc.dst_borrow_id;
            r->dst_offset = desc.dst_offset;
            r->direct = desc.dst_borrow_id >= (int32_t)BORROW_BASE;
        }
        /* Into a simulated buffer (a channel's result target): only through a
         * live reborrow made to this server, naming that buffer, with WRITE --
         * as a device maps a client's buffer for DMA. */
        if (desc.dst_kind == BLOCK_DST_XFER_BUFFER && desc.dst_borrow_id >= (int32_t)BORROW_BASE) {
            sborrow_t* zb = sim_borrow(&g_sim, (uint32_t)desc.dst_borrow_id);
            sbuf_t* zbuf = zb ? sim_buf(&g_sim, zb->buffer) : 0;
            uint64_t end =
                (uint64_t)desc.dst_offset + (uint64_t)desc.sector_count * FAT_SECTOR_SIZE;
            if (!zb || !zbuf || zb->borrower != SERVER_CTX ||
                zb->buffer != (uint32_t)desc.dst_buffer_id ||
                (zb->rights & WASMOS_SYS_CHAN_WRITE) == 0u || end > zbuf->size) {
                answer(req, BLOCK_IPC_ERROR, WASMOS_ERR_BLOCK_DEV_NOT_LENT, 0);
                return 1;
            }
            for (uint32_t k = 0; k < desc.sector_count; ++k) {
                disk_sector((uint32_t)desc.lba + k,
                            zbuf->mem + desc.dst_offset + k * FAT_SECTOR_SIZE);
            }
            answer(req, BLOCK_IPC_READ_RESP, 0, (int32_t)desc.sector_count);
            return 1;
        }
        /* A read lands in the transfer buffer the client lent WRITE; any other
         * destination is refused, as a real server refuses it. */
        buffer_t* dst = desc.dst_kind == BLOCK_DST_XFER_BUFFER ? buffer_of(desc.dst_buffer_id) : 0;
        if (!dst || !granted(desc.dst_buffer_id, server, WASMOS_BUFFER_GRANT_WRITE)) {
            answer(req, BLOCK_IPC_ERROR, WASMOS_ERR_BLOCK_DEV_NOT_LENT, 0);
            return 1;
        }
        memset(dst->bytes, 0, sizeof(dst->bytes));
        disk_sector((uint32_t)desc.lba, dst->bytes);
        answer(req, BLOCK_IPC_READ_RESP, 0, 1);
        return 1;
    }
    answer(req, BLOCK_IPC_ERROR, WASMOS_ERR_BLOCK_DEV_UNSUPPORTED_REQUEST, 0);
    return 1;
}

/* Let every peer act on what it has received. */
static void peers_run(void) {
    int kept = 0;
    for (int i = 0; i < g_work_count; ++i) {
        const wasmos_ipc_message_t req = g_work[i];
        if (req.destination == PROC_EP) {
            pm_serve(&req);
        } else if (req.destination == g_live_server) {
            if (!server_serve(&req)) {
                g_work[kept++] = req;
            }
        }
        /* A request to an ended server, or to the volume manager, gets nothing. */
    }
    g_work_count = kept;
}

/* The live block server ends: what it held is lost, its grants end, the kernel
 * owes a hangup to every endpoint that sent to it, and the registry announces
 * the removal. */
static void server_ends(void) {
    const int32_t ended = g_live_server;
    int kept = 0;
    g_live_server = -1;
    for (int i = 0; i < g_work_count; ++i) {
        if (g_work[i].destination != ended) {
            g_work[kept++] = g_work[i];
        }
    }
    g_work_count = kept;
    for (int i = 0; i < GRANT_MAX; ++i) {
        if (g_grants[i].live && g_grants[i].grantee == ended) {
            g_grants[i].live = 0;
        }
    }
    for (int i = 0; i < g_ep_count; ++i) {
        int sent_to = 0;
        for (int s = 0; s < g_sent_count; ++s) {
            if ((int32_t)g_sent[s].destination == ended &&
                (int32_t)g_sent[s].source == DRIVER_EP_BASE + i) {
                sent_to = 1;
            }
        }
        if (sent_to) {
            deliver(DRIVER_EP_BASE + i, WASMOS_IPC_HANGUP, 0, 0, ended, 0, 0, 0);
        }
    }
    if (g_follow_endpoint >= 0 && g_server_registered) {
        deliver(g_follow_endpoint,
                SVC_IPC_CLASS_EVENT,
                0,
                PROC_EP,
                SVC_CLASS_EVENT_REMOVE,
                (int32_t)wasmos_block_fingerprint(k_device_id),
                ended,
                0);
    }
}

/* An instance of the disk's driver registers at `endpoint`. */
static void server_registers(int32_t endpoint) {
    g_live_server = endpoint;
    g_server_registered = 1;
    if (g_follow_endpoint >= 0) {
        deliver(g_follow_endpoint,
                SVC_IPC_CLASS_EVENT,
                0,
                PROC_EP,
                SVC_CLASS_EVENT_ADD,
                (int32_t)wasmos_block_fingerprint(k_device_id),
                endpoint,
                0);
    }
}

/* fs-manager pulls the backend's identity from the endpoint it registered. */
#define FSMGR_BUFFER 20
static void fsmgr_pulls_info(void) {
    g_buffers[FSMGR_BUFFER].live = 1;
    g_buffers[FSMGR_BUFFER].owner = FSMGR_EP;
    deliver((int32_t)g_registration.service_endpoint,
            FSMGR_IPC_BACKEND_INFO_REQ,
            77,
            FSMGR_EP,
            FSMGR_BUFFER,
            0,
            0,
            0);
}

/* --- the channel world ------------------------------------------------------- */

/* The driver's context in the simulated kernel, and that kernel's name for the
 * driver's service endpoint: what it sends there (offers, hangups) is
 * delivered to the endpoint itself. */
#define FAT_CTX 50u
static kparty_t g_fat_party;
static uint32_t g_fat_sim_ep;
static int g_chan_service;

/* A client of the simulated kernel with one channel to the driver. */
typedef struct {
    kparty_t kp;
    uint32_t ep;
    wasmos_sys_chan_client_t cl;
    wasmos_sys_chan_t ch;
    int live;
    int open_calls;
    int32_t open_status;
} client_t;

/* fs-manager, in context FSMGR_EP, the `fs.vfs` holder's (the process
 * manager's lookup names FSMGR_EP, and an endpoint's owner here is the
 * endpoint); and a stranger in a context of its own. */
#define STRANGER_CTX 9u
static client_t g_fsmgr;
static client_t g_stranger;

/* Callbacks the clients ran: opens' ends and requests' completions. */
static int g_chan_events;

#define RECS 16
typedef struct {
    int calls;
    int32_t status;
    uint32_t reply[4];
} rec_t;
static rec_t g_recs[RECS];

int32_t wasmos_sys_chan_service_init(wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_limits_t* limits,
                                     const wasmos_sys_chan_service_ops_t* ops, void* user) {
    g_fat_party.s = &g_sim;
    g_fat_party.ctx = FAT_CTX;
    g_fat_sim_ep = sim_ep_create(&g_sim, FAT_CTX, 0);
    g_chan_service = 1;
    return wasmos_sys_chan_service_init_ops(svc, &g_kops, &g_fat_party, limits, ops, user);
}

/* The libsys service watch: the driver resolves `fs.vfs` by hand, on its
 * control endpoint, so the watch is never started. */
int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    (void)set, (void)watch, (void)name, (void)timeout_ms, (void)on_bind, (void)on_fail, (void)user;
    expect(0, "the service watch is not used");
    return WASMOS_ERR_PROC_PM_SVC_WATCH_SEND;
}

int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint) {
    (void)set, (void)loop, (void)proc_endpoint;
    return 0;
}

void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
}

/* Everything that moves in the simulated kernel: raises, queued messages, and
 * the client's callbacks. A turn that changes none of it did nothing. */
static uint64_t chan_mark(void) {
    uint64_t mark = (uint64_t)g_chan_events;
    for (int i = 0; i < g_sim.neps; ++i) {
        mark += (uint64_t)g_sim.eps[i].notifies * 3u + (uint64_t)g_sim.eps[i].n * 7u +
                (uint64_t)g_sim.eps[i].count;
    }
    return mark;
}

/* One turn of the channel world: deliver what the simulated kernel sent the
 * driver's service endpoint, then let fs-manager's client run. Returns 1 when
 * anything moved. */
static int chan_turn(void) {
    wasmos_sys_chan_msg_t m;
    int moved = 0;
    uint64_t before;
    if (!g_chan_service) {
        return 0;
    }
    before = chan_mark();
    while (sim_take_msg(&g_sim, g_fat_sim_ep, &m)) {
        deliver(DRIVER_EP_BASE,
                (int32_t)m.type,
                0,
                (int32_t)m.source,
                (int32_t)m.arg0,
                (int32_t)m.arg1,
                (int32_t)m.arg2,
                (int32_t)m.arg3);
        moved = 1;
    }
    client_t* clients[2] = {&g_fsmgr, &g_stranger};
    for (int i = 0; i < 2; ++i) {
        if (!clients[i]->live) {
            continue;
        }
        while (sim_take_msg(&g_sim, clients[i]->ep, &m)) {
            (void)wasmos_sys_chan_client_on_message(&clients[i]->cl, &m);
        }
        wasmos_sys_chan_client_poll(&clients[i]->cl);
    }
    return moved || chan_mark() != before;
}

static int select_doorbell(int32_t id) {
    sep_t* e = sim_ep(&g_sim, (uint32_t)id);
    return e && e->notif;
}

static void open_done(void* user, int32_t status) {
    client_t* c = (client_t*)user;
    c->open_calls++;
    c->open_status = status;
    g_chan_events++;
}

static void rec_done(void* user, wasmos_sys_chan_op_t* op) {
    rec_t* r = (rec_t*)user;
    r->calls++;
    r->status = op->status;
    memcpy(r->reply, op->reply, sizeof(r->reply));
    g_chan_events++;
}

/* Client `c`, in context `ctx`, offers the driver a channel. */
static void client_opens(client_t* c, uint32_t ctx) {
    if (!c->live) {
        c->kp.s = &g_sim;
        c->kp.ctx = ctx;
        c->ep = sim_ep_create(&g_sim, ctx, 0);
        expect(wasmos_sys_chan_client_init_ops(&c->cl, &g_kops, &c->kp, c->ep) == 0,
               "the client starts");
        c->live = 1;
    }
    expect(wasmos_sys_chan_open_cb(
               &c->cl, &c->ch, g_fat_sim_ep, CHAN_PROTOCOL_FS, 0, 0, open_done, c) == 0,
           "a channel is offered");
}

static void fsmgr_opens(void) {
    client_opens(&g_fsmgr, FSMGR_EP);
}

/* Client `c` submits `opcode` with no payload; record `i` gets the
 * completion. */
static void client_asks(client_t* c, int i, uint32_t opcode) {
    expect(wasmos_sys_chan_submit_cb(&c->ch, 0, opcode, 0, 0, 128, 0, 0, rec_done, &g_recs[i]) == 0,
           "a request is submitted");
    wasmos_sys_chan_flush(&c->ch);
}

/* Client `c` submits a STAT of `path` on its channel; record `i` gets the
 * completion. */
static void client_stat(client_t* c, int i, const char* path) {
    uint8_t payload[64];
    wasmos_fs_path_req_t h;
    const uint32_t len = (uint32_t)strlen(path);
    memset(&h, 0, sizeof(h));
    h.path_len = len;
    memcpy(payload, &h, sizeof(h));
    memcpy(payload + sizeof(h), path, len);
    expect(wasmos_sys_chan_submit_cb(&c->ch,
                                     0,
                                     FS_IPC_STAT_REQ,
                                     payload,
                                     (uint32_t)sizeof(h) + len,
                                     64,
                                     0,
                                     0,
                                     rec_done,
                                     &g_recs[i]) == 0,
           "a STAT is submitted");
}

static void fsmgr_stat(int i, const char* path) {
    client_stat(&g_fsmgr, i, path);
}

/* fs-manager submits path request `opcode` of `path` with `flags` and, for
 * RENAME/SYMLINK, `second` after a NUL; record `i` gets the completion. */
static void fsmgr_path(int i, uint32_t opcode, const char* path, uint32_t flags,
                       const char* second) {
    uint8_t payload[96];
    wasmos_fs_path_req_t h;
    const uint32_t len = (uint32_t)strlen(path);
    uint32_t n = (uint32_t)sizeof(h) + len;
    memset(&h, 0, sizeof(h));
    h.path_len = len;
    h.flags = flags;
    h.second_len = second ? (uint32_t)strlen(second) : 0u;
    memcpy(payload, &h, sizeof(h));
    memcpy(payload + sizeof(h), path, len);
    if (second) {
        payload[n++] = 0;
        memcpy(payload + n, second, h.second_len);
        n += h.second_len;
    }
    expect(wasmos_sys_chan_submit_cb(
               &g_fsmgr.ch, 0, opcode, payload, n, 64, 0, 0, rec_done, &g_recs[i]) == 0,
           "a path request is submitted");
}

/* fs-manager submits a WRITE of `bytes` to `fd`, carried in the record. */
static void fsmgr_write(int i, int32_t fd, const char* bytes) {
    uint8_t payload[64];
    const uint32_t len = (uint32_t)strlen(bytes);
    const wasmos_fs_write_req_t w = {(uint32_t)fd, len, 0u, 0u};
    memcpy(payload, &w, sizeof(w));
    memcpy(payload + sizeof(w), bytes, len);
    expect(wasmos_sys_chan_submit_cb(&g_fsmgr.ch,
                                     0,
                                     FS_IPC_WRITE_REQ,
                                     payload,
                                     (uint32_t)sizeof(w) + len,
                                     0,
                                     0,
                                     0,
                                     rec_done,
                                     &g_recs[i]) == 0,
           "a WRITE is submitted");
}

/* Completions that ran, and those that ran with `status`, among the first n. */
static int recs_done(int n) {
    int done = 0;
    for (int i = 0; i < n; ++i) {
        done += g_recs[i].calls;
    }
    return done;
}

static int recs_with(int n, int32_t status) {
    int with = 0;
    for (int i = 0; i < n; ++i) {
        with += g_recs[i].calls > 0 && g_recs[i].status == status;
    }
    return with;
}

/* The driver waits and nothing is queued for it: run the peers and the
 * channel world, then the script. Returns 0 once the script has nothing
 * left. */
static int world_turns(void) {
    const int before = g_work_count;
    peers_run();
    if (g_work_count != before) {
        return 1;
    }
    if (chan_turn()) {
        return 1;
    }
    if (g_script && g_script(g_step)) {
        g_step++;
        return 1;
    }
    return 0;
}

/* --- the stubbed kernel ---------------------------------------------------- */

int32_t wasmos_startup_proc_endpoint(void) {
    return PROC_EP;
}

uint32_t wasmos_startup_args(char* dst, uint32_t cap) {
    const uint32_t n = (uint32_t)strlen(g_startup_args) + 1u;
    if (!dst || cap < n) {
        return 0u;
    }
    memcpy(dst, g_startup_args, n);
    return n - 1u;
}

int32_t wasmos_console_write(int32_t buf, int32_t len) {
    (void)buf;
    return len;
}

int32_t wasmos_sched_ticks(void) {
    return (int32_t)g_ticks;
}

int32_t wasmos_sched_yield(void) {
    g_yields++;
    if (!world_turns()) {
        longjmp(g_exit, EXIT_IDLE);
    }
    return 0;
}

int32_t wasmos_ipc_create_endpoint(void) {
    if (g_ep_count >= DRIVER_EP_MAX) {
        return WASMOS_FULL;
    }
    return DRIVER_EP_BASE + g_ep_count++;
}

int32_t wasmos_ipc_endpoint_owner(int32_t endpoint) {
    return endpoint;
}

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    return awaited == PROC_EP || awaited == g_live_server ? 0 : WASMOS_NOENT;
}

/* 1 when `endpoint` has a live owner. The block server's endpoints are the
 * only ones whose owner ends. */
static int peer_alive(int32_t endpoint) {
    if (endpoint == SERVER_EP || endpoint == SUCCESSOR_EP) {
        return endpoint == g_live_server;
    }
    return 1;
}

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t arg0,
                        int32_t arg1, int32_t arg2, int32_t arg3) {
    wasmos_ipc_message_t m;
    endpoint_t* from = ep_of(src);
    if (!peer_alive(dest)) {
        return WASMOS_NOENT;
    }
    if (g_full_dest != 0 && dest == g_full_dest) {
        g_full_attempts++;
        return WASMOS_FULL;
    }
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.request_id = request_id;
    m.source = src;
    m.destination = dest;
    m.arg0 = arg0;
    m.arg1 = arg1;
    m.arg2 = arg2;
    m.arg3 = arg3;
    if (g_sent_count >= SENT_MAX || g_work_count >= WORK_MAX) {
        longjmp(g_exit, EXIT_OVERFLOW);
    }
    g_sent[g_sent_count++] = m;
    if (from) {
        from->known = 1;
    }
    /* Requests that are answered; everything else the driver sends is a reply
     * or a notification. */
    if (type == SVC_IPC_SUBSCRIBE_CLASS_REQ || type == SVC_IPC_LOOKUP_CLASS_REQ ||
        type == SVC_IPC_REGISTER_DESC_REQ || type == BLOCK_IPC_IDENTIFY_REQ ||
        type == BLOCK_IPC_READ_REQ || type == SVC_IPC_SUBSCRIBE_NAME_REQ ||
        type == SVC_IPC_LOOKUP_REQ) {
        if (from) {
            from->owed++;
            from->owed_type = type;
        }
        g_work[g_work_count++] = m;
    } else if (type == PROC_IPC_NOTIFY_READY) {
        g_work[g_work_count++] = m;
    }
    return 0;
}

static int32_t take(endpoint_t* ep, wasmos_ipc_message_t* out) {
    *out = ep->q[0];
    memmove(&ep->q[0], &ep->q[1], (size_t)(ep->count - 1) * sizeof(ep->q[0]));
    ep->count--;
    return 1;
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    endpoint_t* ep = ep_of(endpoint);
    (void)len;
    if (!ep) {
        return WASMOS_NOENT;
    }
    return ep->count > 0 ? take(ep, out) : 0;
}

/* A blocking receive on one endpoint. */
int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    endpoint_t* ep = ep_of(endpoint);
    (void)len;
    if (!ep) {
        return WASMOS_NOENT;
    }
    if (ep->count == 0) {
        if (!ep->known) {
            longjmp(g_exit, EXIT_STALLED);
        }
        if (ep->owed > 0 && g_sync_wait_count < SYNC_WAIT_MAX) {
            g_sync_waits[g_sync_wait_count++] = ep->owed_type;
        }
    }
    while (ep->count == 0) {
        if (!world_turns()) {
            longjmp(g_exit, EXIT_IDLE);
        }
    }
    return take(ep, out);
}

#define SELECT_ID 3
static int32_t g_select_eps[DRIVER_EP_MAX];
static int g_select_count;

int32_t wasmos_ipc_select_create(void) {
    return SELECT_ID;
}

int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    if (sel != SELECT_ID || (!ep_of(endpoint) && !select_doorbell(endpoint)) ||
        g_select_count >= DRIVER_EP_MAX) {
        return WASMOS_INVAL;
    }
    g_select_eps[g_select_count++] = endpoint;
    return 0;
}

/* A ready member: an endpoint with a message queued, or the channel
 * doorbell raised since its last take. */
static int32_t select_ready(void) {
    for (int i = 0; i < g_select_count; ++i) {
        endpoint_t* ep = ep_of(g_select_eps[i]);
        if (ep ? ep->count > 0 : sim_ep(&g_sim, (uint32_t)g_select_eps[i])->count > 0u) {
            return g_select_eps[i];
        }
    }
    return -1;
}

int32_t wasmos_ipc_select_wait(int32_t sel) {
    (void)sel;
    for (;;) {
        const int32_t ready = select_ready();
        if (ready >= 0) {
            return ready;
        }
        if (!world_turns()) {
            longjmp(g_exit, EXIT_IDLE);
        }
    }
}

int32_t wasmos_ipc_select_wait_timeout(int32_t sel, int32_t timeout_ms) {
    int32_t ready = select_ready();
    (void)sel;
    if (ready >= 0) {
        return ready;
    }
    if (!world_turns()) {
        longjmp(g_exit, EXIT_IDLE);
    }
    ready = select_ready();
    if (ready >= 0) {
        return ready;
    }
    g_ticks += (uint32_t)(((uint64_t)(uint32_t)timeout_ms * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
    return WASMOS_TIMEOUT;
}

int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    if (minimum_size > BUFFER_BYTES) {
        return WASMOS_INVAL;
    }
    for (int32_t id = 1; id < FSMGR_BUFFER; ++id) {
        if (!g_buffers[id].live) {
            memset(&g_buffers[id], 0, sizeof(g_buffers[id]));
            g_buffers[id].live = 1;
            return id;
        }
    }
    return WASMOS_FULL;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    buffer_t* b = buffer_of(buffer_id);
    if (!b || b->owner != 0) {
        return WASMOS_INVAL;
    }
    b->live = 0;
    for (int i = 0; i < GRANT_MAX; ++i) {
        if (g_grants[i].live && g_grants[i].buffer == buffer_id) {
            g_grants[i].live = 0;
        }
    }
    return 0;
}

int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    if (!buffer_of(buffer_id) || grantee < 0) {
        return WASMOS_INVAL;
    }
    if (!peer_alive(grantee)) {
        return WASMOS_NOENT;
    }
    for (int i = 0; i < GRANT_MAX; ++i) {
        /* One active borrow per object per borrower. */
        if (g_grants[i].live && g_grants[i].buffer == buffer_id && g_grants[i].grantee == grantee) {
            return WASMOS_INVAL;
        }
    }
    for (int i = 0; i < GRANT_MAX; ++i) {
        if (!g_grants[i].live) {
            g_grants[i].live = 1;
            g_grants[i].buffer = buffer_id;
            g_grants[i].grantee = grantee;
            g_grants[i].flags = flags;
            return i + 1;
        }
    }
    return WASMOS_FULL;
}

int32_t wasmos_xfer_buffer_unborrow(int32_t borrow_id) {
    if (borrow_id >= (int32_t)BORROW_BASE) {
        /* One of the driver's reborrows in the simulated kernel. */
        for (int i = 0; i < g_zc_count; ++i) {
            if (g_zc[i].live && g_zc[i].id == (uint32_t)borrow_id) {
                g_zc[i].live = 0;
                g_zc_live--;
            }
        }
        return k_unborrow(&g_fat_party, (uint32_t)borrow_id);
    }
    if (borrow_id <= 0 || borrow_id > GRANT_MAX) {
        return WASMOS_INVAL;
    }
    g_grants[borrow_id - 1].live = 0;
    return 0;
}

/* A reborrow of a borrow the driver holds in the simulated kernel (a channel's
 * result target) to the live block server; anything else is refused. */
int32_t wasmos_xfer_buffer_reborrow(int32_t grantee, int32_t borrow_id, int32_t flags) {
    int32_t id;
    if (borrow_id < (int32_t)BORROW_BASE || grantee != g_live_server || g_zc_count >= ZC_MAX) {
        return WASMOS_INVAL;
    }
    if (g_server_sim_ep == 0u) {
        g_server_sim_ep = sim_ep_create(&g_sim, SERVER_CTX, 0);
    }
    id = k_reborrow(&g_fat_party,
                    (uint32_t)borrow_id,
                    g_server_sim_ep,
                    (flags & WASMOS_BUFFER_GRANT_WRITE) ? WASMOS_SYS_CHAN_WRITE : 0u);
    if (id > 0) {
        g_zc[g_zc_count].id = (uint32_t)id;
        g_zc[g_zc_count].upstream = (uint32_t)borrow_id;
        g_zc[g_zc_count].live = 1;
        g_zc_count++;
        g_zc_live++;
    }
    return id;
}

int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    buffer_t* b = buffer_of(buffer_id);
    if (!b || len < 0 || offset < 0 || offset + len > BUFFER_BYTES) {
        return WASMOS_INVAL;
    }
    memcpy(dst, b->bytes + offset, (size_t)len);
    return 0;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    buffer_t* b = buffer_of(buffer_id);
    if (!b || len < 0 || offset < 0 || offset + len > BUFFER_BYTES) {
        return WASMOS_INVAL;
    }
    memcpy(b->bytes + offset, src, (size_t)len);
    return 0;
}

int32_t wasmos_xfer_buffer_size(void) {
    return BUFFER_BYTES;
}

/* No case sends a request that names a client's buffer. */
int32_t wasmos_xfer_buffer_lent_by(int32_t buffer_id, int32_t lender_context, int32_t flags) {
    (void)buffer_id, (void)lender_context, (void)flags;
    return WASMOS_INVAL;
}

/* --- fixture --------------------------------------------------------------- */

/* A FAT16 volume's boot sector: 512-byte sectors, one per cluster, 20000 of
 * them, which the cluster-count rule reads as FAT16. */
static void build_boot_sector(void) {
    memset(g_boot_sector, 0, sizeof(g_boot_sector));
    g_boot_sector[0] = 0xEB;
    g_boot_sector[11] = 0x00; /* bytes per sector = 512 */
    g_boot_sector[12] = 0x02;
    g_boot_sector[13] = (uint8_t)g_spc; /* sectors per cluster */
    g_boot_sector[14] = 1;              /* reserved sectors */
    g_boot_sector[16] = 2;              /* FATs */
    g_boot_sector[18] = 0x02;           /* root entries = 512 */
    g_boot_sector[19] = 0x20;           /* total sectors = 20000 */
    g_boot_sector[20] = 0x4E;
    g_boot_sector[21] = 0xF8; /* media */
    g_boot_sector[22] = 80;   /* sectors per FAT */
    g_boot_sector[510] = 0x55;
    g_boot_sector[511] = 0xAA;
}

/* BIG.BIN in the root directory: FILE_SECTORS sectors in clusters of g_spc
 * sectors, from cluster 2 and chained in order -- or, with `gap_after`
 * non-zero, the clusters after the first `gap_after` one cluster further on,
 * so the chain skips a cluster there (FAT16 entries in the first FAT
 * sector). */
static void build_file_on_disk_gap(uint32_t gap_after) {
    const uint32_t clusters = FILE_SECTORS / g_spc;
    static const char name[11] = {'B', 'I', 'G', ' ', ' ', ' ', ' ', ' ', 'B', 'I', 'N'};
    const uint32_t size = FILE_SECTORS * FAT_SECTOR_SIZE;
    memset(g_fat_sector, 0, sizeof(g_fat_sector));
    g_fat_sector[0] = 0xF8;
    g_fat_sector[1] = 0xFF;
    g_fat_sector[2] = 0xFF;
    g_fat_sector[3] = 0xFF;
    for (uint32_t f = 0; f < clusters; ++f) {
        g_file_cluster[f] = 2u + f + (gap_after != 0u && f >= gap_after ? 1u : 0u);
    }
    for (uint32_t f = 0; f < clusters; ++f) {
        uint32_t c = g_file_cluster[f];
        uint32_t next = f + 1u < clusters ? g_file_cluster[f + 1u] : 0xFFFFu;
        g_fat_sector[c * 2u] = (uint8_t)(next & 0xFFu);
        g_fat_sector[c * 2u + 1u] = (uint8_t)(next >> 8);
    }
    memset(g_root_sector, 0, sizeof(g_root_sector));
    memcpy(g_root_sector, name, sizeof(name));
    g_root_sector[11] = 0x20; /* archive */
    g_root_sector[26] = 2;    /* first cluster */
    g_root_sector[28] = (uint8_t)(size & 0xFFu);
    g_root_sector[29] = (uint8_t)((size >> 8) & 0xFFu);
    g_file_on_disk = 1;
}

static void build_file_on_disk(void) {
    build_file_on_disk_gap(0u);
}

static void fixture(void) {
    build_boot_sector();
    memset(&g_descriptor, 0, sizeof(g_descriptor));
    g_descriptor.version = BLOCK_DESCRIPTOR_VERSION;
    g_descriptor.unit = 3u;
    g_descriptor.partition = 1u;
    g_descriptor.sector_bytes = FAT_SECTOR_SIZE;
    g_descriptor.lba_count = 20000u;
    memcpy(g_descriptor.canonical_id, k_device_id, sizeof(k_device_id));
}

/* Run the driver until it waits with nothing left to happen. */
static int run_driver(int (*script)(int step)) {
    int why;
    g_script = script;
    g_step = 0;
    why = setjmp(g_exit);
    if (why == 0) {
        (void)initialize();
        why = EXIT_RETURNED;
    }
    return why;
}

/* Index of the first send of `type` at or after `from`, or -1. */
static int sent_index(int32_t type, int from) {
    for (int i = from; i < g_sent_count; ++i) {
        if (g_sent[i].type == type) {
            return i;
        }
    }
    return -1;
}

static int sent_count_of(int32_t type) {
    int n = 0;
    for (int i = 0; i < g_sent_count; ++i) {
        if (g_sent[i].type == type) {
            n++;
        }
    }
    return n;
}

static int sync_waited_for(int32_t type) {
    for (int i = 0; i < g_sync_wait_count; ++i) {
        if (g_sync_waits[i] == type) {
            return 1;
        }
    }
    return 0;
}

/* The driver's buffers still live, the mount owner's aside. */
static int live_driver_buffers(void) {
    int n = 0;
    for (int i = 1; i < FSMGR_BUFFER; ++i) {
        if (g_buffers[i].live) {
            n++;
        }
    }
    return n;
}

/* The volume came up: registered under fs.backend, pulled, and ready. */
static void expect_brought_up(void) {
    expect(g_registered, "the driver registers");
    expect(strcmp(g_registration.class_name, FSMGR_BACKEND_CLASS) == 0,
           "...under the fs.backend class");
    expect((g_registration.flags & WASMOS_SVC_FLAG_WANTS_SHUTDOWN) != 0u,
           "...asking to be quiesced before a halt");
    expect(sent_index(FSMGR_IPC_BACKEND_INFO_RESP, 0) >= 0, "the identity pull is answered");
    expect(g_ready_notified, "the driver reports ready");
}

/* --- cases ----------------------------------------------------------------- */

static int script_pull(int step) {
    if (step == 0 && g_registered) {
        fsmgr_pulls_info();
        return 1;
    }
    return 0;
}

/* Regression: #673 -- fs-fat sent BLOCK_IPC_IDENTIFY_REQ and then blocked on its
 * reply endpoint until the block server answered. Nothing else was received
 * meanwhile: not the server's hangup, not a class event naming its successor,
 * not a request on the service endpoint. The same shape held for the two class
 * lookups, the mount's sector reads and the registration, so a peer that needed
 * this driver in order to answer waited on it for ever. */
static void test_bring_up_waits_for_no_answer_on_one_endpoint(void) {
    int identify;
    int read;
    int reg;
    fixture();
    expect(run_driver(script_pull) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect_brought_up();
    expect(!sync_waited_for(BLOCK_IPC_IDENTIFY_REQ),
           "IDENTIFY's answer is not waited for on the reply endpoint alone");
    expect(!sync_waited_for(SVC_IPC_LOOKUP_CLASS_REQ), "nor is a class lookup's");
    expect(!sync_waited_for(BLOCK_IPC_READ_REQ), "nor is a mount read's");
    expect(!sync_waited_for(SVC_IPC_REGISTER_DESC_REQ), "nor is the registration's");
    expect(g_sync_wait_count == 0, "no answer at all is waited for on one endpoint");
    expect(g_yields == 0, "and nothing is polled for");

    identify = sent_index(BLOCK_IPC_IDENTIFY_REQ, 0);
    read = sent_index(BLOCK_IPC_READ_REQ, 0);
    reg = sent_index(SVC_IPC_REGISTER_DESC_REQ, 0);
    expect(identify >= 0 && read > identify, "the device is identified before it is read");
    expect(reg > read, "and the volume is read before it is advertised");
    expect((int32_t)g_sent[identify].destination == SERVER_EP &&
               (uint32_t)g_sent[identify].arg0 == wasmos_block_fingerprint(k_device_id),
           "IDENTIFY names the disk by its class instance");
    expect(live_driver_buffers() == 2,
           "only the block request and staging buffers outlive bring-up");
}

static int script_restart_then_pull(int step) {
    switch (step) {
    case 0:
        /* The server has the request in hand and ends without answering. */
        server_ends();
        return 1;
    case 1:
        g_hold_identify = 0;
        g_hold_reads = 0;
        server_registers(SUCCESSOR_EP);
        return 1;
    default:
        return script_pull(step - 2);
    }
}

/* Regression: #673 -- a block server that ended while IDENTIFY was outstanding
 * left fs-fat with a hangup it read as a failed IDENTIFY, and the driver
 * parked for good although the disk's driver was back a moment later. */
static void test_a_server_that_ends_during_identify_is_followed(void) {
    int first;
    int second;
    fixture();
    g_hold_identify = 1;
    expect(run_driver(script_restart_then_pull) == EXIT_IDLE,
           "the driver ends up waiting in its loop");
    first = sent_index(BLOCK_IPC_IDENTIFY_REQ, 0);
    second = sent_index(BLOCK_IPC_IDENTIFY_REQ, first + 1);
    expect(first >= 0 && (int32_t)g_sent[first].destination == SERVER_EP,
           "IDENTIFY goes to the server");
    expect(second > first && (int32_t)g_sent[second].destination == SUCCESSOR_EP,
           "...and again to its successor");
    expect(second > first && g_sent[second].request_id != g_sent[first].request_id,
           "...under a new request id");
    expect(sent_count_of(BLOCK_IPC_IDENTIFY_REQ) == 2, "...exactly once");
    expect_brought_up();
    expect(sent_index(BLOCK_IPC_READ_REQ, 0) > second,
           "nothing is read before the successor has identified the device");
}

/* Regression: #673 -- a block server that ended during the mount's first read
 * parked fs-fat: the mount waited on the reply endpoint alone, where the
 * successor's registration never arrives. */
static void test_a_server_that_ends_during_the_mount_read_is_followed(void) {
    int first;
    int second;
    fixture();
    g_hold_reads = 1;
    expect(run_driver(script_restart_then_pull) == EXIT_IDLE,
           "the driver ends up waiting in its loop");
    first = sent_index(BLOCK_IPC_READ_REQ, 0);
    second = sent_index(BLOCK_IPC_READ_REQ, first + 1);
    expect(first >= 0 && (int32_t)g_sent[first].destination == SERVER_EP,
           "the boot sector is asked of the server");
    expect(second > first && (int32_t)g_sent[second].destination == SUCCESSOR_EP,
           "...and again of its successor");
    expect(sent_count_of(BLOCK_IPC_IDENTIFY_REQ) == 1, "the device is not identified again");
    expect_brought_up();
}

static int script_register_then_pull(int step) {
    if (step == 0) {
        server_registers(SERVER_EP);
        return 1;
    }
    return script_pull(step - 1);
}

/* Regression: #673 -- a filesystem spawned before its disk's driver registered
 * looked the driver up synchronously in a loop, yielding between tries. */
static void test_a_server_that_registers_later_is_waited_for_not_polled(void) {
    fixture();
    g_live_server = -1;
    g_server_registered = 0;
    expect(run_driver(script_register_then_pull) == EXIT_IDLE,
           "the driver ends up waiting in its loop");
    expect_brought_up();
    expect(g_yields == 0, "the server's registration is not polled for");
    expect(g_block_enumerations == 1 && g_volume_enumerations == 1 &&
               sent_count_of(SVC_IPC_LOOKUP_CLASS_REQ) == 2,
           "the block class is enumerated once, the volume class once");
    expect(g_sync_wait_count == 0, "and no answer is waited for on one endpoint");
}

/* A driver that registers between the subscription and the enumeration is
 * named twice, by its ADD and by the enumeration's answer. The second naming
 * changes nothing. */
static void test_a_server_named_by_its_add_and_the_enumeration_is_bound_once(void) {
    fixture();
    g_announce_before_enumeration = 1;
    expect(run_driver(script_pull) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect_brought_up();
    expect(sent_count_of(BLOCK_IPC_IDENTIFY_REQ) == 1, "the device is identified once");
    expect(sent_count_of(BLOCK_IPC_READ_REQ) == 1, "and its boot sector read once");
    expect(live_driver_buffers() == 2, "only the request and staging buffers are kept");
}

static int script_successor_then_pull(int step) {
    if (step == 0) {
        g_stale_provider = -1;
        server_registers(SUCCESSOR_EP);
        return 1;
    }
    return script_pull(step - 1);
}

/* Regression: #673 -- the enumeration can name an instance that has ended
 * since, with its successor's registration still to come. Binding to it
 * failed bring-up for good, though the subscription was there to announce the
 * successor. */
static void test_an_enumerated_server_that_has_ended_is_waited_past(void) {
    int identify;
    fixture();
    g_live_server = -1;
    g_stale_provider = SERVER_EP;
    expect(run_driver(script_successor_then_pull) == EXIT_IDLE,
           "the driver ends up waiting in its loop");
    identify = sent_index(BLOCK_IPC_IDENTIFY_REQ, 0);
    expect(identify >= 0 && (int32_t)g_sent[identify].destination == SUCCESSOR_EP,
           "IDENTIFY is asked of the instance that registers");
    expect(sent_count_of(BLOCK_IPC_IDENTIFY_REQ) == 1, "...and of nothing before it");
    expect_brought_up();
    expect(g_yields == 0 && g_sync_wait_count == 0, "with nothing polled or waited for");
}

static int script_early_pull(int step) {
    if (step == 0) {
        /* The service endpoint, the first the driver creates. */
        g_eps[0].known = 1;
        g_buffers[FSMGR_BUFFER].live = 1;
        g_buffers[FSMGR_BUFFER].owner = FSMGR_EP;
        deliver(DRIVER_EP_BASE, FSMGR_IPC_BACKEND_INFO_REQ, 77, FSMGR_EP, FSMGR_BUFFER, 0, 0, 0);
        return 1;
    }
    return 0;
}

/* Regression: #673 -- an identity pull that reached the driver before its
 * volume was advertised was consumed and never answered. It is refused: the
 * driver has no identified volume to describe, and the sender is not recorded
 * as the mount's owner. */
static void test_an_identity_pull_before_the_volume_is_advertised_is_refused(void) {
    int refusal;
    fixture();
    g_hold_identify = 1;
    expect(run_driver(script_early_pull) == EXIT_IDLE, "the driver ends up waiting in its loop");
    refusal = sent_index(FS_IPC_ERROR, 0);
    expect(refusal >= 0 && (int32_t)g_sent[refusal].destination == FSMGR_EP &&
               g_sent[refusal].request_id == 77,
           "the pull is answered");
    expect(refusal >= 0 && g_sent[refusal].arg0 == WASMOS_ERR_FS_NOT_READY, "...as not ready");
    expect(sent_index(FSMGR_IPC_BACKEND_INFO_RESP, 0) < 0, "no identity is reported");
    expect(!g_registered && !g_ready_notified, "and nothing is advertised");
}

/* The driver advertises only a volume it has identified: a refused IDENTIFY
 * ends bring-up before the device is read. */
static void test_a_refused_identify_reads_and_advertises_nothing(void) {
    fixture();
    g_identify_error = WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT;
    expect(run_driver(script_pull) == EXIT_STALLED, "the driver parks");
    expect(sent_count_of(BLOCK_IPC_IDENTIFY_REQ) == 1, "IDENTIFY was asked once");
    expect(sent_index(BLOCK_IPC_READ_REQ, 0) < 0, "the device is not read");
    expect(!g_registered, "nothing is registered");
    expect(!g_ready_notified, "and the driver does not report ready");
}

/* A descriptor of a layout this driver does not know describes nothing it can
 * rely on, the partition flag included. */
static void test_an_unknown_descriptor_version_reads_and_advertises_nothing(void) {
    fixture();
    g_descriptor.version = BLOCK_DESCRIPTOR_VERSION + 1u;
    expect(run_driver(script_pull) == EXIT_STALLED, "the driver parks");
    expect(sent_index(BLOCK_IPC_READ_REQ, 0) < 0, "the device is not read");
    expect(!g_registered, "nothing is registered");
}

/* A volume whose tail the 32-bit transfer LBA cannot reach is refused whole. */
static void test_a_volume_beyond_the_addressable_range_is_refused(void) {
    fixture();
    g_descriptor.lba_count = 0x100000000ull;
    expect(run_driver(script_pull) == EXIT_STALLED, "the driver parks");
    expect(sent_index(BLOCK_IPC_READ_REQ, 0) < 0, "the device is not read");
    expect(!g_registered, "nothing is registered");
}

/* A first sector that is no boot sector fails the mount, after IDENTIFY and
 * before anything is advertised. */
static void test_a_volume_that_does_not_mount_is_not_advertised(void) {
    fixture();
    g_boot_sector[510] = 0;
    expect(run_driver(script_pull) == EXIT_STALLED, "the driver parks");
    expect(sent_index(BLOCK_IPC_READ_REQ, 0) > sent_index(BLOCK_IPC_IDENTIFY_REQ, 0),
           "the device was identified, then read");
    expect(!g_registered, "nothing is registered");
}

/* The claim is what tells fsck, mkfs and the partition manager the volume is
 * in use, so it is taken before the driver reports ready. */
static void test_the_volume_is_claimed_before_the_driver_is_ready(void) {
    int claim;
    fixture();
    expect(run_driver(script_pull) == EXIT_IDLE, "the driver ends up waiting in its loop");
    claim = sent_index(VOLUME_IPC_CLAIM_REQ, 0);
    expect(claim >= 0 && (int32_t)g_sent[claim].destination == VOLMGR_EP,
           "the claim goes to the volume's provider");
    expect(claim >= 0 &&
               (uint32_t)g_sent[claim].arg0 == wasmos_block_fingerprint("volume:block:test:0") &&
               g_sent[claim].arg1 == 1,
           "...naming the volume, as a claim");
    expect(claim >= 0 && claim < sent_index(PROC_IPC_NOTIFY_READY, 0),
           "...before the ready notification");
    expect_brought_up();
}

/* A volume nothing published is not claimed, and the mount stands anyway. */
static void test_an_unpublished_volume_is_mounted_unclaimed(void) {
    fixture();
    g_volume_published = 0;
    expect(run_driver(script_pull) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect(sent_index(VOLUME_IPC_CLAIM_REQ, 0) < 0, "no claim is sent");
    expect_brought_up();
}

/* --- channels ---------------------------------------------------------------- */

/* Sends whose destination is `dest`. */
static int sent_to(int32_t dest) {
    int n = 0;
    for (int i = 0; i < g_sent_count; ++i) {
        n += (int32_t)g_sent[i].destination == dest;
    }
    return n;
}

#define MANY 10 /* more requests than FAT_MAX_INFLIGHT op contexts */
static int g_done_while_held;

static int script_many_on_one_channel(int step) {
    switch (step) {
    case 0:
        if (!g_registered) {
            return 0;
        }
        fsmgr_pulls_info();
        return 1;
    case 1:
        fsmgr_opens();
        return 1;
    case 2:
        /* The first STAT's directory read is held at the disk, so every
         * other request waits behind it. */
        g_hold_reads = 1;
        for (int i = 0; i < MANY; ++i) {
            char path[8] = {'/', 'f', (char)('0' + i), 0};
            fsmgr_stat(i, path);
        }
        wasmos_sys_chan_flush(&g_fsmgr.ch);
        return 1;
    case 3:
        g_done_while_held = recs_done(MANY);
        g_hold_reads = 0;
        return 1;
    default:
        return 0;
    }
}

/* More requests on one channel than FAT has op contexts: the records past the
 * pool stay in the submission queue while the first is held at the disk, and
 * are taken as contexts free. None is answered with a capacity FS_BUSY (doc
 * 33, "How each backend serves"). */
static void test_more_requests_than_op_contexts_all_complete_on_a_channel(void) {
    fixture();
    expect(run_driver(script_many_on_one_channel) == EXIT_IDLE,
           "the driver ends up waiting in its loop");
    expect_brought_up();
    expect(g_fsmgr.open_calls == 1 && g_fsmgr.open_status == 0, "the channel opens");
    expect(g_done_while_held == 0, "nothing completes while the first request is held");
    expect(recs_done(MANY) == MANY, "every request completes once the disk answers");
    expect(recs_with(MANY, WASMOS_ERR_FS_BUSY) == 0, "...none of them FS_BUSY");
    expect(recs_with(MANY, WASMOS_ERR_FS_NOT_FOUND) == MANY,
           "...each as a STAT of a name the empty root does not hold");
}

static int script_hangups_then_requests(int step) {
    switch (step) {
    case 0:
        if (!g_registered) {
            return 0;
        }
        fsmgr_pulls_info();
        return 1;
    case 1:
        fsmgr_opens();
        return 1;
    case 2:
        g_hold_reads = 1;
        fsmgr_stat(0, "/a");
        wasmos_sys_chan_flush(&g_fsmgr.ch);
        return 1;
    case 3:
        /* Hangups from the kernel, for an endpoint and a context the driver
         * never served, while its only op waits at the disk. */
        for (int i = 0; i < 8; ++i) {
            deliver(DRIVER_EP_BASE, WASMOS_IPC_HANGUP, 0, 0, 90 + i, 0, 0, 0);
        }
        return 1;
    case 4:
        for (int i = 1; i < 8; ++i) {
            char path[4] = {'/', (char)('a' + i), 0, 0};
            fsmgr_stat(i, path);
        }
        wasmos_sys_chan_flush(&g_fsmgr.ch);
        return 1;
    case 5:
        g_done_while_held = recs_done(8);
        g_hold_reads = 0;
        return 1;
    default:
        return 0;
    }
}

/* A hangup on the service endpoint is the kernel's notice, never a request:
 * it takes no op context and is never answered, so the seven requests that
 * follow it fill the pool behind the held one. */
static void test_a_hangup_takes_no_op_context_and_is_not_answered(void) {
    fixture();
    expect(run_driver(script_hangups_then_requests) == EXIT_IDLE,
           "the driver ends up waiting in its loop");
    expect(sent_to(0) == 0, "no hangup is answered");
    expect(g_done_while_held == 0, "nothing completes while the first request is held");
    expect(recs_done(8) == 8 && recs_with(8, WASMOS_ERR_FS_NOT_FOUND) == 8,
           "the eight requests complete");
}

static int script_early_channel(int step) {
    switch (step) {
    case 0:
        fsmgr_opens();
        return 1;
    case 1:
        client_asks(&g_fsmgr, 0, FSMGR_IPC_BACKEND_INFO_REQ);
        return 1;
    default:
        return 0;
    }
}

/* An offer that reaches the driver before its volume is advertised is served
 * there and then: the kernel sends it once. A BACKEND_INFO on that channel is
 * refused as on IPC, since there is no identified volume to describe. */
static void test_an_offer_before_the_volume_is_advertised_is_served(void) {
    fixture();
    g_hold_identify = 1;
    expect(run_driver(script_early_channel) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect(g_fsmgr.open_calls == 1 && g_fsmgr.open_status == 0, "the channel opens");
    expect(g_recs[0].calls == 1 && g_recs[0].status == WASMOS_ERR_FS_NOT_READY,
           "BACKEND_INFO completes FS_NOT_READY");
    expect(!g_registered && !g_ready_notified, "and nothing is advertised");
}

static int script_stranger(int step) {
    switch (step) {
    case 0:
        if (!g_registered) {
            return 0;
        }
        fsmgr_pulls_info();
        return 1;
    case 1:
        client_opens(&g_stranger, STRANGER_CTX);
        return 1;
    case 2:
        client_stat(&g_stranger, 0, "/f0");
        wasmos_sys_chan_flush(&g_stranger.ch);
        return 1;
    case 3: {
        uint32_t reason = WASMOS_SHUTDOWN_REASON_UNMOUNT;
        expect(wasmos_sys_chan_submit_cb(&g_stranger.ch,
                                         0,
                                         WASMOS_IPC_SHUTDOWN_REQ,
                                         &reason,
                                         sizeof(reason),
                                         0,
                                         0,
                                         0,
                                         rec_done,
                                         &g_recs[1]) == 0,
               "an UNMOUNT is submitted");
        wasmos_sys_chan_flush(&g_stranger.ch);
        return 1;
    }
    case 4:
        client_asks(&g_stranger, 2, FSMGR_IPC_BACKEND_INFO_REQ);
        return 1;
    default:
        return 0;
    }
}

/* Part of #690: a backend serves FS requests only to fs-manager. A channel
 * from another context opens from the shared pool and its BACKEND_INFO is
 * answered, naming nobody; a STAT and an UNMOUNT on it complete
 * FS_NOT_AUTHORIZED, and nothing reaches the disk for them. */
static void test_a_stranger_is_served_only_backend_info(void) {
    int reads;
    fixture();
    expect(run_driver(script_stranger) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect_brought_up();
    reads = sent_count_of(BLOCK_IPC_READ_REQ);
    expect(g_stranger.open_calls == 1 && g_stranger.open_status == 0, "the stranger's opens");
    expect(g_recs[0].calls == 1 && g_recs[0].status == WASMOS_ERR_FS_NOT_AUTHORIZED,
           "its STAT is FS_NOT_AUTHORIZED");
    expect(g_recs[1].calls == 1 && g_recs[1].status == WASMOS_ERR_FS_NOT_AUTHORIZED,
           "its UNMOUNT is FS_NOT_AUTHORIZED");
    expect(g_recs[2].calls == 1 && g_recs[2].status == 0 &&
               g_recs[2].reply[1] == (uint32_t)FS_TYPE_FAT,
           "its BACKEND_INFO is answered");
    expect(reads == 1, "only the boot sector was read");
    expect(sent_count_of(VOLUME_IPC_CLAIM_REQ) == 1, "and the volume claim is not released");
}

/* The `fs.vfs` resolution goes out before the class registration, so the
 * holder is being resolved by the time fs-manager can know this backend; and
 * ready waits for the holder's BACKEND_INFO. */
static void test_fs_vfs_is_resolved_before_the_registration(void) {
    fixture();
    expect(run_driver(script_pull) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect(g_name_subscriptions == 1 && g_name_lookups == 1, "fs.vfs is subscribed and looked up");
    expect(sent_index(SVC_IPC_SUBSCRIBE_NAME_REQ, 0) < sent_index(SVC_IPC_REGISTER_DESC_REQ, 0),
           "...before the registration");
    expect(sent_index(FSMGR_IPC_BACKEND_INFO_RESP, 0) < sent_index(PROC_IPC_NOTIFY_READY, 0),
           "ready follows the holder's BACKEND_INFO");
}

/* --- runner ---------------------------------------------------------------- */

typedef void (*case_fn)(void);

/* Run one case in a child, since the driver's file-scope state cannot be
 * reset. Returns 1 when the case failed. */
/* A plain-IPC client whose own queue stays full. */
#define FULL_CLIENT_EP 40

static int script_ipc_fs_request_from_a_full_client(int step) {
    if (step == 0 && g_registered) {
        g_full_dest = FULL_CLIENT_EP;
        deliver(DRIVER_EP_BASE, FS_IPC_STAT_REQ, 91, FULL_CLIENT_EP, 0, 0, 0, 0);
        return 1;
    }
    return 0;
}

/* fs requests travel on channels only: one arriving as IPC is refused
 * UNSUPPORTED with one send, which a full queue at the sender does not turn
 * into a retry loop. */
static void test_an_ipc_fs_request_is_refused_with_one_send(void) {
    fixture();
    expect(run_driver(script_ipc_fs_request_from_a_full_client) == EXIT_IDLE,
           "the driver ends up waiting in its loop");
    expect(g_full_attempts == 1, "the refusal is sent once, not retried");
    expect(g_yields == 0, "and nothing is yielded for it");
}

static int run_case(const char* name, case_fn fn) {
    int status = 0;
    pid_t pid;
    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        printf("[fail] %s: fork failed\n", name);
        return 1;
    }
    if (pid == 0) {
        fn();
        if (g_failures != 0) {
            printf("[fail] %s: %d of %d checks\n", name, g_failures, g_checks);
        }
        fflush(stdout);
        _exit(g_failures == 0 ? 0 : 1);
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        printf("[fail] %s: the case did not exit\n", name);
        return 1;
    }
    return WEXITSTATUS(status) != 0;
}

/* --- zero copy: a channel READ lands in its target by DMA ------------------ */

/* fs-manager's buffer for the READ's result target, the target's offset in
 * it, and what the completion saw. */
#define DMA_TARGET_OFFSET 1024u
static uint32_t g_dma_buffer;
static uint8_t* g_dma_base;
static int g_dma_calls;
static int32_t g_dma_status;
static uint32_t g_dma_length;
static int g_dma_zc_live_at_completion = -1;
static uint32_t g_dma_target_borrow;

static void dma_done(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_dma_calls++;
    g_dma_status = op->status;
    g_dma_length = op->result_length;
    g_dma_zc_live_at_completion = g_zc_live;
    g_chan_events++;
}

static int script_dma_read(int step) {
    switch (step) {
    case 0:
        if (!g_registered) {
            return 0;
        }
        fsmgr_pulls_info();
        return 1;
    case 1:
        fsmgr_opens();
        return 1;
    case 2: {
        uint8_t payload[64];
        wasmos_fs_path_req_t h;
        static const char path[] = "/BIG.BIN";
        memset(&h, 0, sizeof(h));
        h.path_len = (uint32_t)sizeof(path) - 1u;
        memcpy(payload, &h, sizeof(h));
        memcpy(payload + sizeof(h), path, h.path_len);
        expect(wasmos_sys_chan_submit_cb(&g_fsmgr.ch,
                                         0,
                                         FS_IPC_OPEN_REQ,
                                         payload,
                                         (uint32_t)sizeof(h) + h.path_len,
                                         64,
                                         0,
                                         0,
                                         rec_done,
                                         &g_recs[0]) == 0,
               "an OPEN is submitted");
        wasmos_sys_chan_flush(&g_fsmgr.ch);
        return 1;
    }
    case 3: {
        void* base = 0;
        uint32_t size = 0;
        wasmos_sys_chan_target_t target;
        wasmos_fs_fd_req_t h;
        expect(g_recs[0].calls == 1 && g_recs[0].status == 0, "the file opens");
        expect(k_acquire(&g_fsmgr.kp, 8192u, &g_dma_buffer, &base, &size) == 0,
               "fs-manager has a buffer");
        g_dma_base = (uint8_t*)base;
        memset(g_dma_base, 0xEE, size);
        expect(wasmos_sys_chan_attach_buffer(
                   &g_fsmgr.ch, g_dma_buffer, size, WASMOS_SYS_CHAN_WRITE) == 0,
               "fs-manager attaches it to the driver");
        memset(&target, 0, sizeof(target));
        target.buffer_id = g_dma_buffer;
        target.offset = DMA_TARGET_OFFSET;
        target.capacity = FILE_SECTORS * FAT_SECTOR_SIZE;
        target.rights = WASMOS_SYS_CHAN_WRITE;
        memset(&h, 0, sizeof(h));
        h.fd = g_recs[0].reply[0];
        h.arg1 = FILE_SECTORS * FAT_SECTOR_SIZE;
        int32_t rc = wasmos_sys_chan_submit_to_cb(
            &g_fsmgr.ch, 0, FS_IPC_READ_REQ, &h, (uint32_t)sizeof(h), &target, 0, 0, dma_done, 0);
        expect(rc == 0, "a READ with an attached target is submitted");
        wasmos_sys_chan_flush(&g_fsmgr.ch);
        g_dma_target_borrow =
            (uint32_t)k_lent_borrow(&g_fat_party, g_dma_buffer, FSMGR_EP, WASMOS_SYS_CHAN_WRITE);
        return 1;
    }
    default:
        return 0;
    }
}

/* A channel READ of whole sectors into an ATTACHED result target at a
 * non-zero offset is landed by the block server itself: the driver reborrows
 * its borrow of the target (the library's, non-zero) to the server, and every
 * data sector arrives through BLOCK_DST_XFER_BUFFER requests naming that
 * reborrow at target.offset + bytes done -- none through the staged sector
 * and result_write. The reborrow has ended when the completion reaches the
 * client (doc 33, "Result targets"; docs/architecture/12-dma-transfers.md). */
static void test_a_channel_read_of_whole_sectors_lands_in_the_target_by_dma(void) {
    fixture();
    build_file_on_disk();
    expect(run_driver(script_dma_read) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect_brought_up();
    expect(g_dma_target_borrow >= BORROW_BASE,
           "the driver holds the library's borrow of the target");
    expect(g_dma_calls == 1 && g_dma_status == 0, "the READ completes");
    expect(g_dma_length == FILE_SECTORS * FAT_SECTOR_SIZE, "...with the whole file");
    int bad = 0;
    for (uint32_t i = 0; i < FILE_SECTORS * FAT_SECTOR_SIZE; ++i) {
        bad += g_dma_base[DMA_TARGET_OFFSET + i] != file_byte(i);
    }
    expect(bad == 0, "the file's bytes are at the target's offset");
    expect(g_dma_base[DMA_TARGET_OFFSET - 1u] == 0xEE &&
               g_dma_base[DMA_TARGET_OFFSET + FILE_SECTORS * FAT_SECTOR_SIZE] == 0xEE,
           "...and nothing outside the target is touched");
    uint32_t direct_sectors = 0;
    int staged_data = 0;
    int stray = 0;
    for (int i = 0; i < g_block_read_count; ++i) {
        const block_read_t* r = &g_block_reads[i];
        if (r->direct) {
            int ours = 0;
            for (int z = 0; z < g_zc_count; ++z) {
                ours |= g_zc[z].id == r->dst_borrow && g_zc[z].upstream == g_dma_target_borrow;
            }
            stray += !ours || r->dst_buffer != g_dma_buffer ||
                     r->dst_offset != DMA_TARGET_OFFSET + (r->lba - DATA_LBA) * FAT_SECTOR_SIZE;
            direct_sectors += r->count;
        } else if (r->lba >= DATA_LBA && r->lba < DATA_LBA + FILE_SECTORS) {
            staged_data++;
        }
    }
    expect(direct_sectors == FILE_SECTORS, "every data sector went to the target directly");
    expect(stray == 0,
           "...each through a reborrow of the target's borrow, at target.offset + done");
    expect(staged_data == 0, "no data sector went through the staged sector");
    expect(g_dma_zc_live_at_completion == 0,
           "the server's grant has ended when the completion reaches the client");
}

/* A channel READ of a file whose chain skips a cluster lands every sector at
 * its file offset: the direct run stops where the next cluster is not the next
 * one on disk, and the read goes on from the cluster the chain names. */
static void test_a_channel_read_follows_a_chain_that_skips_a_cluster(void) {
    g_spc = 4u;
    fixture();
    build_file_on_disk_gap(1u);
    expect(run_driver(script_dma_read) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect_brought_up();
    expect(g_dma_calls == 1 && g_dma_status == 0, "the READ completes");
    expect(g_dma_length == FILE_SECTORS * FAT_SECTOR_SIZE, "...with the whole file");
    uint32_t first_bad = FILE_SECTORS * FAT_SECTOR_SIZE;
    for (uint32_t i = 0; i < FILE_SECTORS * FAT_SECTOR_SIZE; ++i) {
        if (g_dma_base[DMA_TARGET_OFFSET + i] != file_byte(i)) {
            first_bad = i;
            break;
        }
    }
    expect(first_bad == FILE_SECTORS * FAT_SECTOR_SIZE,
           "every byte is the file's, past the skipped cluster too");
    if (first_bad != FILE_SECTORS * FAT_SECTOR_SIZE) {
        fprintf(stderr, "    first wrong byte at %u\n", first_bad);
    }
    g_spc = 1u;
}

/* The requests of the read-only case, in submission order: the ones that
 * would change the volume, then the ones that only read it. */
enum {
    RO_MKDIR,
    RO_OPEN_WRITE,
    RO_OPEN_RDWR,
    RO_OPEN_CREATE,
    RO_OPEN_TRUNC,
    RO_OPEN_APPEND,
    RO_WRITE,
    RO_UNLINK,
    RO_RENAME,
    RO_RMDIR,
    RO_SYMLINK,
    RO_REFUSED, /* the requests above this one are refused */
    RO_STAT = RO_REFUSED,
    RO_OPEN_READ,
    RO_COUNT,
};

static int script_read_only(int step) {
    switch (step) {
    case 0:
        if (!g_registered) {
            return 0;
        }
        fsmgr_pulls_info();
        return 1;
    case 1:
        fsmgr_opens();
        return 1;
    case 2:
        fsmgr_path(RO_MKDIR, FS_IPC_MKDIR_REQ, "/D", 0u, 0);
        fsmgr_path(RO_OPEN_WRITE, FS_IPC_OPEN_REQ, "/BIG.BIN", 0x1u, 0);
        fsmgr_path(RO_OPEN_RDWR, FS_IPC_OPEN_REQ, "/BIG.BIN", 0x2u, 0);
        fsmgr_path(RO_OPEN_CREATE, FS_IPC_OPEN_REQ, "/NEW.TXT", FAT_OPEN_CREAT, 0);
        fsmgr_path(RO_OPEN_TRUNC, FS_IPC_OPEN_REQ, "/BIG.BIN", FAT_OPEN_TRUNC, 0);
        fsmgr_path(RO_OPEN_APPEND, FS_IPC_OPEN_REQ, "/BIG.BIN", FAT_OPEN_APPEND, 0);
        wasmos_sys_chan_flush(&g_fsmgr.ch);
        return 1;
    case 3:
        fsmgr_write(RO_WRITE, 3, "bytes");
        fsmgr_path(RO_UNLINK, FS_IPC_UNLINK_REQ, "/BIG.BIN", 0u, 0);
        fsmgr_path(RO_RENAME, FS_IPC_RENAME_REQ, "/BIG.BIN", 0u, "/OTHER.BIN");
        fsmgr_path(RO_RMDIR, FS_IPC_RMDIR_REQ, "/D", 0u, 0);
        fsmgr_path(RO_SYMLINK, FS_IPC_SYMLINK_REQ, "/L", 0u, "BIG.BIN");
        fsmgr_stat(RO_STAT, "/BIG.BIN");
        fsmgr_path(RO_OPEN_READ, FS_IPC_OPEN_REQ, "/BIG.BIN", 0u, 0);
        wasmos_sys_chan_flush(&g_fsmgr.ch);
        return 1;
    default:
        return 0;
    }
}

/* A mount spawned with `ro=1` refuses every request that would change the
 * volume with WASMOS_ERR_FS_READ_ONLY and sends the disk no write; a STAT and
 * a read-only OPEN are served (docs/architecture/18-filesystem-stack.md,
 * "Read-Only Mounts"). */
static void test_a_read_only_mount_refuses_every_write(void) {
    g_startup_args = "id=block:test:0 mount=/mnt ro=1 ";
    fixture();
    build_file_on_disk();
    expect(run_driver(script_read_only) == EXIT_IDLE, "the driver ends up waiting in its loop");
    expect_brought_up();
    expect(recs_done(RO_COUNT) == RO_COUNT, "every request completes");
    expect(recs_with(RO_REFUSED, WASMOS_ERR_FS_READ_ONLY) == RO_REFUSED,
           "every request that would change the volume completes FS_READ_ONLY");
    for (int i = 0; i < RO_REFUSED; ++i) {
        if (g_recs[i].status != WASMOS_ERR_FS_READ_ONLY) {
            fprintf(stderr, "    request %d completed %d\n", i, (int)g_recs[i].status);
        }
    }
    expect(g_recs[RO_STAT].status == 0, "a STAT is served");
    expect(g_recs[RO_OPEN_READ].status == 0, "and so is an OPEN for reading");
    expect(sent_count_of(BLOCK_IPC_WRITE_REQ) == 0, "the disk is sent no write");
}

/* An `ro=` value other than 0 or 1 parks the driver before it reads the disk:
 * a mount asked to be read-only does not come up writable on a misspelling. */
static void test_an_unknown_read_only_value_parks_the_driver(void) {
    g_startup_args = "id=block:test:0 mount=/mnt ro=yes ";
    fixture();
    expect(run_driver(script_pull) == EXIT_STALLED, "the driver parks");
    expect(g_block_read_count == 0, "having read nothing");
    expect(!g_registered, "and advertised nothing");
}

#define RUN_CASE(fn) failed += run_case(#fn, fn), cases++

int main(void) {
    int failed = 0;
    int cases = 0;
    RUN_CASE(test_bring_up_waits_for_no_answer_on_one_endpoint);
    RUN_CASE(test_a_server_that_ends_during_identify_is_followed);
    RUN_CASE(test_a_server_that_ends_during_the_mount_read_is_followed);
    RUN_CASE(test_a_server_that_registers_later_is_waited_for_not_polled);
    RUN_CASE(test_a_server_named_by_its_add_and_the_enumeration_is_bound_once);
    RUN_CASE(test_an_enumerated_server_that_has_ended_is_waited_past);
    RUN_CASE(test_an_identity_pull_before_the_volume_is_advertised_is_refused);
    RUN_CASE(test_a_refused_identify_reads_and_advertises_nothing);
    RUN_CASE(test_an_unknown_descriptor_version_reads_and_advertises_nothing);
    RUN_CASE(test_a_volume_beyond_the_addressable_range_is_refused);
    RUN_CASE(test_a_volume_that_does_not_mount_is_not_advertised);
    RUN_CASE(test_the_volume_is_claimed_before_the_driver_is_ready);
    RUN_CASE(test_an_unpublished_volume_is_mounted_unclaimed);
    RUN_CASE(test_more_requests_than_op_contexts_all_complete_on_a_channel);
    RUN_CASE(test_a_hangup_takes_no_op_context_and_is_not_answered);
    RUN_CASE(test_an_offer_before_the_volume_is_advertised_is_served);
    RUN_CASE(test_fs_vfs_is_resolved_before_the_registration);
    RUN_CASE(test_a_stranger_is_served_only_backend_info);
    RUN_CASE(test_an_ipc_fs_request_is_refused_with_one_send);
    RUN_CASE(test_a_channel_read_of_whole_sectors_lands_in_the_target_by_dma);
    RUN_CASE(test_a_channel_read_follows_a_chain_that_skips_a_cluster);
    RUN_CASE(test_a_read_only_mount_refuses_every_write);
    RUN_CASE(test_an_unknown_read_only_value_parks_the_driver);
    printf("test_fat_bringup: %d cases, %d failed\n", cases, failed);
    return failed == 0 ? 0 : 1;
}

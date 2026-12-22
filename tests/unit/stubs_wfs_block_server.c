/* stubs_wfs_block_server.c - see the header. */
#include "stubs_wfs_block_server.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos_cast.h"
#include "wasmos_driver_abi.h"
#include "wfs_ops.h"
#include "stubs_ipc_message.h"

#define WFS_STUB_BUF_ID 7
#define WFS_STUB_BLOCK_ENDPOINT 11
#define WFS_STUB_REPLY_ENDPOINT 12
/* The endpoint a replacement server registers on after a death. */
#define WFS_STUB_BLOCK_ENDPOINT_2 13
/* The process manager a subscription is sent to. */
#define WFS_STUB_PROC_ENDPOINT 5

uint8_t* wfs_stub_image;
uint32_t wfs_stub_blocks;
uint32_t wfs_stub_block_size;
uint32_t wfs_stub_req_blocks[WFS_STUB_REQ_LOG_MAX];
uint32_t wfs_stub_req_count;
uint32_t wfs_stub_reads;
uint32_t wfs_stub_last_sectors;
int wfs_stub_fail_next;
int wfs_stub_send_status;
uint32_t wfs_stub_stop_after;
uint32_t wfs_stub_flushes;
int wfs_stub_die_next;
int wfs_stub_replace;
int32_t wfs_stub_live_endpoint = WFS_STUB_BLOCK_ENDPOINT;
int32_t wfs_stub_last_grant_endpoint = -1;

static wasmos_wasm_runtime_t g_runtime;
static wasmos_sys_event_loop_t g_loop;
static wfs_block_t g_blk;

/* Messages waiting on the reply endpoint, in arrival order, and the one the
 * last drain took. A reply is the usual entry; a server's death adds the
 * kernel's hangup and the registry's class events behind it, in the order the
 * kernel produces them at the reap. */
#define WFS_STUB_QUEUE_MAX 8u
static wasmos_ipc_message_t g_queue[WFS_STUB_QUEUE_MAX];
static uint32_t g_queue_head;
static uint32_t g_queue_len;
static wasmos_ipc_message_t g_queued;
static uint32_t g_serving_block;

static void stub_push(const wasmos_ipc_message_t* msg) {
    if (g_queue_len < WFS_STUB_QUEUE_MAX) {
        g_queue[(g_queue_head + g_queue_len) % WFS_STUB_QUEUE_MAX] = *msg;
        g_queue_len++;
    }
}

static void stub_push_event(int32_t type, int32_t arg0, int32_t arg1, int32_t arg2) {
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.destination = WFS_STUB_REPLY_ENDPOINT;
    m.arg0 = arg0;
    m.arg1 = arg1;
    m.arg2 = arg2;
    stub_push(&m);
}

void wfs_stub_kill_server(int replace) {
    int32_t dead = wfs_stub_live_endpoint;
    /* Instance 0: the fixture's block client addresses target 0. */
    stub_push_event(WASMOS_IPC_HANGUP, dead, 99, 0);
    stub_push_event(SVC_IPC_CLASS_EVENT, SVC_CLASS_EVENT_REMOVE, 0, dead);
    wfs_stub_live_endpoint = -1;
    if (replace) {
        stub_push_event(SVC_IPC_CLASS_EVENT, SVC_CLASS_EVENT_ADD, 0, WFS_STUB_BLOCK_ENDPOINT_2);
        wfs_stub_live_endpoint = WFS_STUB_BLOCK_ENDPOINT_2;
    }
}

void wfs_stub_server_returns(void) {
    stub_push_event(SVC_IPC_CLASS_EVENT, SVC_CLASS_EVENT_ADD, 0, WFS_STUB_BLOCK_ENDPOINT_2);
    wfs_stub_live_endpoint = WFS_STUB_BLOCK_ENDPOINT_2;
}

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    return awaited == wfs_stub_live_endpoint ? 0 : WASMOS_NOENT;
}

/* The FS request future (ipc_future_wasm.c) yields before re-sending a request
 * fs-manager answered BUSY; nothing here runs concurrently, so it returns. */
int32_t wasmos_sched_yield(void) {
    return 0;
}

wfs_block_t* wfs_stub_block(void) {
    return &g_blk;
}

/* ---- transfer buffers --------------------------------------------------- */

int32_t wasmos_xfer_buffer_acquire(int32_t size) {
    return size > 0 ? WFS_STUB_BUF_ID : -1;
}
uint8_t wfs_stub_client_buf[WFS_STUB_CLIENT_BUF_SIZE];
uint32_t wfs_stub_reborrows_live;
int32_t wfs_stub_last_reborrow_endpoint = -1;
uint32_t wfs_stub_direct_reads;
uint32_t wfs_stub_direct_max_seen;
uint32_t wfs_stub_direct_limit;
int wfs_stub_direct_refuse;
/* The reborrow ids handed out start here, so an id is never mistaken for the
 * request buffer's grant (1) or the upstream one. */
#define WFS_STUB_REBORROW_BASE 40
static int32_t g_next_reborrow = WFS_STUB_REBORROW_BASE;
static int32_t g_live_reborrow;

int32_t wasmos_xfer_buffer_reborrow(int32_t endpoint, int32_t borrow, int32_t flags) {
    if (borrow != WFS_STUB_UPSTREAM_BORROW || (flags & WASMOS_BUFFER_GRANT_WRITE) == 0) {
        return -1;
    }
    /* One active borrow per borrower: a second reborrow before the first is
     * dropped is refused, as the kernel refuses it (ALREADY_BORROWED). */
    if (g_live_reborrow != 0 && wfs_stub_last_reborrow_endpoint == endpoint) {
        return -1;
    }
    wfs_stub_last_reborrow_endpoint = endpoint;
    wfs_stub_reborrows_live++;
    g_live_reborrow = g_next_reborrow++;
    return g_live_reborrow;
}

int32_t wasmos_xfer_buffer_borrow(int32_t endpoint, int32_t buffer, int32_t flags) {
    (void)buffer;
    (void)flags;
    wfs_stub_last_grant_endpoint = endpoint;
    return 1;
}
int32_t wasmos_xfer_buffer_unborrow(int32_t borrow) {
    if (borrow >= WFS_STUB_REBORROW_BASE) {
        if (wfs_stub_reborrows_live == 0u) {
            return -1;
        }
        wfs_stub_reborrows_live--;
        if (borrow == g_live_reborrow) {
            g_live_reborrow = 0;
        }
    }
    return 0;
}
int32_t wasmos_xfer_buffer_release(int32_t buffer) {
    (void)buffer;
    return 0;
}
/* Backing for the one buffer the client acquires: the slot its block REQUEST
 * descriptor travels in. It used to be a no-op, which was honest while a
 * transfer was four argument words; now the request itself lives here, so the
 * stub has to hold what the driver wrote or it cannot decode what was asked. */
static uint8_t g_req_buf[128];

int32_t wasmos_xfer_buffer_write(int32_t buffer, const void* ptr, int32_t len, int32_t offset) {
    if (buffer == WFS_STUB_CLIENT_BUF_ID) {
        if (len < 0 || offset < 0 || (size_t)offset + (size_t)len > sizeof(wfs_stub_client_buf)) {
            return -1;
        }
        memcpy(wfs_stub_client_buf + offset, ptr, (size_t)len);
        return 0;
    }
    if (len < 0 || offset < 0 || (size_t)offset + (size_t)len > sizeof(g_req_buf)) {
        return -1;
    }
    memcpy(g_req_buf + offset, ptr, (size_t)len);
    return 0;
}
int32_t wasmos_xfer_buffer_read(int32_t buffer, void* ptr, int32_t len, int32_t offset) {
    (void)buffer;
    if (len < 0 || offset < 0 || (size_t)offset + (size_t)len > sizeof(g_req_buf)) {
        return -1;
    }
    memcpy(ptr, g_req_buf + offset, (size_t)len);
    return 0;
}

/* Serves the requested block out of the image, which is what a real block server
 * would have written into the transfer buffer.
 *
 * `dst` is a guest address and the hostcall ABI carries it as int32_t because a
 * wasm32 pointer IS 32 bits. On a 64-bit host that truncates, so the value
 * cannot be turned back into a pointer. It is still checked against the
 * truncation of the driver's own buffer — which is what verifies the driver
 * passed the buffer it was given — and the copy then goes to the real pointer,
 * of which this fixture has exactly one. */
int32_t wasmos_block_buffer_copy(int32_t phys, int32_t dst, int32_t len, int32_t offset) {
    if (phys != WFS_STUB_BUF_ID || offset != 0 || len <= 0) {
        return -1;
    }
    if (dst != addr_cast(int32_t, g_blk.data)) {
        return -1;
    }
    if (g_serving_block >= wfs_stub_blocks) {
        return -1;
    }
    memcpy(g_blk.data, wfs_stub_image + (size_t)g_serving_block * wfs_stub_block_size, (size_t)len);
    return 0;
}

/* The server's block buffer, which a write must be staged INTO before the
 * request goes out. Reads bypass it: wasmos_block_buffer_copy above serves them
 * straight out of the image, which is what a real server filling the buffer by
 * physical address looks like from the driver's side.
 *
 * Kept separate from the image so a write that never stages anything is VISIBLE:
 * it persists whatever this holds, not the bytes the driver meant to write. */
static uint8_t g_srv_buf[WFS_BLOCK_SIZE_MAX];

int wfs_stub_fail_stage;

/* hostcalls.yaml `block_buffer_write`: the caller's linear memory into the block
 * buffer. The reverse of block_buffer_copy, and what stages a write. */
int32_t wasmos_block_buffer_write(int32_t phys, int32_t src, int32_t len, int32_t offset) {
    if (wfs_stub_fail_stage) {
        wfs_stub_fail_stage = 0;
        return -1;
    }
    if (phys != WFS_STUB_BUF_ID || offset != 0 || len <= 0 || (uint32_t)len > sizeof(g_srv_buf)) {
        return -1;
    }
    /* Same truncation argument as block_buffer_copy: the address is checked
     * against the driver's own buffer, and the copy uses the real pointer. */
    if (src != addr_cast(int32_t, g_blk.data)) {
        return -1;
    }
    memcpy(g_srv_buf, g_blk.data, (size_t)len);
    return 0;
}

/* ---- the fake server ---------------------------------------------------- */

/* A read into a client's transfer buffer: whole filesystem blocks, landed at
 * dst_offset as a bus-master device would land them. The grant it names must be
 * a live reborrow made to THIS server -- the property a restart breaks. */
static int32_t stub_serve_direct(int32_t destination, int32_t source, int32_t request_id,
                                 const wasmos_block_request_t* req) {
    uint32_t spb = wfs_stub_block_size / 512u;
    uint32_t sectors = req->sector_count;
    uint32_t block;
    uint32_t count;

    if (req->dst_buffer_id != WFS_STUB_CLIENT_BUF_ID || req->dst_borrow_id != g_live_reborrow ||
        g_live_reborrow == 0 || wfs_stub_last_reborrow_endpoint != destination || spb == 0u ||
        req->lba % spb != 0u || sectors % spb != 0u) {
        return -1;
    }
    if (wfs_stub_direct_limit != 0u && sectors > wfs_stub_direct_limit) {
        sectors = wfs_stub_direct_limit;
    }
    block = (uint32_t)(req->lba / spb);
    count = sectors / spb;
    if (wfs_stub_req_count < WFS_STUB_REQ_LOG_MAX) {
        wfs_stub_req_blocks[wfs_stub_req_count] = block;
    }
    wfs_stub_req_count++;
    wfs_stub_reads++;
    wfs_stub_direct_reads++;
    if (req->sector_count > wfs_stub_direct_max_seen) {
        wfs_stub_direct_max_seen = req->sector_count;
    }
    memset(&g_queued, 0, sizeof(g_queued));
    g_queued.request_id = request_id;
    g_queued.source = destination;
    g_queued.destination = source;
    if (wfs_stub_direct_refuse) {
        g_queued.type = BLOCK_IPC_ERROR;
        g_queued.arg0 = WASMOS_ERR_VIRTIO_BLK_BAD_REQUEST;
    } else if (block + count > wfs_stub_blocks ||
               (size_t)req->dst_offset + (size_t)count * wfs_stub_block_size >
                   sizeof(wfs_stub_client_buf)) {
        g_queued.type = BLOCK_IPC_ERROR;
        g_queued.arg0 = WASMOS_ERR_FS_IO;
    } else {
        memcpy(wfs_stub_client_buf + req->dst_offset,
               wfs_stub_image + (size_t)block * wfs_stub_block_size,
               (size_t)count * wfs_stub_block_size);
        g_queued.type = BLOCK_IPC_READ_RESP;
        g_queued.arg1 = (int32_t)sectors;
    }
    stub_push(&g_queued);
    return 0;
}

int32_t wasmos_ipc_send(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                        int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    wasmos_block_request_t req;
    uint32_t sectors;
    uint32_t block;

    (void)arg3;
    if (wfs_stub_send_status != 0) {
        return wfs_stub_send_status;
    }
    if (type == BLOCK_IPC_FLUSH_REQ || type == BLOCK_IPC_READ_REQ || type == BLOCK_IPC_WRITE_REQ) {
        /* A send to an endpoint nobody owns is refused, as the kernel refuses
         * it. A server that dies with the request in hand never answers it. */
        if (destination != wfs_stub_live_endpoint) {
            return WASMOS_NOENT;
        }
        if (wfs_stub_last_grant_endpoint != destination) {
            return -1; /* the request buffer was never granted to this server */
        }
        if (wfs_stub_die_next) {
            wfs_stub_die_next = 0;
            wfs_stub_kill_server(wfs_stub_replace);
            return 0;
        }
    }
    if (type == BLOCK_IPC_FLUSH_REQ) {
        /* Recorded in the same sequence as the transfers, with a sentinel block,
         * so a case can assert WHERE a barrier fell relative to them -- which is
         * the only property of a flush that is observable from here. */
        if (wfs_stub_req_count < WFS_STUB_REQ_LOG_MAX) {
            wfs_stub_req_blocks[wfs_stub_req_count] = WFS_STUB_FLUSH_MARK;
        }
        wfs_stub_req_count++;
        wfs_stub_flushes++;
        memset(&g_queued, 0, sizeof(g_queued));
        g_queued.request_id = request_id;
        g_queued.source = destination;
        g_queued.destination = source;
        if (wfs_stub_stop_after != 0u && wfs_stub_req_count > wfs_stub_stop_after) {
            g_queued.type = BLOCK_IPC_ERROR;
            g_queued.arg0 = WASMOS_ERR_FS_IO;
        } else {
            g_queued.type = BLOCK_IPC_FLUSH_RESP;
        }
        stub_push(&g_queued);
        return 0;
    }
    if (type != BLOCK_IPC_READ_REQ && type != BLOCK_IPC_WRITE_REQ) {
        return 0; /* not ours: accepted and never answered */
    }
    if (arg0 != WFS_STUB_BUF_ID) {
        return -1; /* the driver must name the buffer it acquired */
    }

    /* The request is a descriptor in the CLIENT's buffer; the arguments name
     * only where to find it. Decoding it here is what keeps the encoding under
     * test -- a driver that filled the descriptor wrongly fails on the block it
     * asks for, not on a silently ignored argument. */
    if (arg2 < (int32_t)sizeof(req) ||
        wasmos_xfer_buffer_read(arg0, &req, (int32_t)sizeof(req), arg1) != 0 ||
        req.version != BLOCK_REQUEST_VERSION) {
        return -1;
    }
    sectors = req.sector_count;
    wfs_stub_last_sectors = sectors;
    if (type == BLOCK_IPC_READ_REQ && req.dst_kind == (uint32_t)BLOCK_DST_XFER_BUFFER) {
        return stub_serve_direct(destination, source, request_id, &req);
    }
    /* Undo the driver's block -> sector scaling. This is the encoding under
     * test: the request must name a whole filesystem block. */
    block = sectors ? (uint32_t)(req.lba / sectors) : 0xFFFFFFFFu;
    if (wfs_stub_req_count < WFS_STUB_REQ_LOG_MAX) {
        wfs_stub_req_blocks[wfs_stub_req_count] = block;
    }
    wfs_stub_req_count++;
    wfs_stub_reads++;
    g_serving_block = block;

    /* The crash model: past `wfs_stub_stop_after` requests the device answers
     * nothing but errors, so the image holds exactly the writes that landed
     * before that point. Modelling a crash as a stopped device rather than as a
     * hand-built image is what keeps the recovery suites testing the WRITER's
     * layout instead of the test's idea of it. */
    if (wfs_stub_stop_after != 0u && wfs_stub_req_count > wfs_stub_stop_after) {
        memset(&g_queued, 0, sizeof(g_queued));
        g_queued.request_id = request_id;
        g_queued.source = destination;
        g_queued.destination = source;
        g_queued.type = BLOCK_IPC_ERROR;
        g_queued.arg0 = WASMOS_ERR_FS_IO;
        stub_push(&g_queued);
        return 0;
    }

    memset(&g_queued, 0, sizeof(g_queued));
    g_queued.request_id = request_id;
    g_queued.source = destination;
    g_queued.destination = source;
    if (wfs_stub_fail_next || block >= wfs_stub_blocks) {
        wfs_stub_fail_next = 0;
        g_queued.type = BLOCK_IPC_ERROR;
        g_queued.arg0 = WASMOS_ERR_FS_IO;
    } else if (type == BLOCK_IPC_WRITE_REQ) {
        /* Persist what the driver staged, so a write is observable in the image
         * and a write that staged nothing shows up as the wrong bytes rather
         * than as a success. */
        memcpy(wfs_stub_image + (size_t)block * wfs_stub_block_size,
               g_srv_buf,
               (size_t)wfs_stub_block_size);
        g_queued.type = BLOCK_IPC_WRITE_RESP;
        g_queued.arg1 = (int32_t)sectors;
    } else {
        g_queued.type = BLOCK_IPC_READ_RESP;
        g_queued.arg1 = (int32_t)sectors;
    }
    stub_push(&g_queued);
    return 0;
}

int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    if (g_queue_len == 0u) {
        return 0;
    }
    g_queued = g_queue[g_queue_head];
    g_queue_head = (g_queue_head + 1u) % WFS_STUB_QUEUE_MAX;
    g_queue_len--;
    return 1;
}

int32_t wasmos_ipc_last_field(int32_t field) {
    switch (field) {
    case 0:
        return g_queued.type;
    case 1:
        return g_queued.request_id;
    case 2:
        return g_queued.arg0;
    case 3:
        return g_queued.arg1;
    case 4:
        return g_queued.source;
    case 5:
        return g_queued.destination;
    case 6:
        return g_queued.arg2;
    case 7:
        return g_queued.arg3;
    default:
        return 0;
    }
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}
int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    (void)len;
    const int32_t queued = stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
    if (queued != 0) {
        return queued; /* the kernel's wait returns at once on a queued message */
    }
    const int32_t waited = timeout_ms > 0 ? wasmos_ipc_select_wait_timeout(sel, timeout_ms)
                                          : wasmos_ipc_select_wait(sel);
    return waited < 0 ? waited : stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}

/* ---- the clock and the park ---------------------------------------------- */

/* Milliseconds since the fixture was built. Time passes only while the loop
 * parks with nothing queued: a timed park lasts its whole window, since nothing
 * else can arrive. */
static uint64_t g_now_ms;
uint32_t wfs_stub_return_at_ms;

int32_t wasmos_sched_ticks(void) {
    /* Offset so the tick count wraps a few seconds into every case: a deadline
     * compared without wrap arithmetic fails. */
    return (int32_t)(uint32_t)(0xFFFFF000u + g_now_ms * WASMOS_SCHED_TICK_HZ / 1000u);
}

uint64_t wfs_stub_now_ms(void) {
    return g_now_ms;
}

/* A select set over the reply endpoint, so the loop parks -- which here returns
 * at once, having let the time pass. The tests drive poll() themselves. */
int32_t wasmos_ipc_select_create(void) {
    return 1;
}
int32_t wasmos_ipc_select_add(int32_t select_id, int32_t endpoint) {
    (void)select_id;
    (void)endpoint;
    return 0;
}
int32_t wasmos_ipc_select_wait(int32_t select_id) {
    (void)select_id;
    return -1;
}
int32_t wasmos_ipc_select_wait_timeout(int32_t select_id, int32_t timeout_ms) {
    (void)select_id;
    if (timeout_ms > 0) {
        g_now_ms += (uint64_t)timeout_ms;
    }
    if (wfs_stub_return_at_ms != 0u && g_now_ms >= wfs_stub_return_at_ms) {
        wfs_stub_return_at_ms = 0u;
        wfs_stub_server_returns();
        return WFS_STUB_REPLY_ENDPOINT;
    }
    return WASMOS_TIMEOUT;
}
int32_t wasmos_ipc_select_destroy(int32_t select_id) {
    (void)select_id;
    return -1;
}

/* ---- fixture ------------------------------------------------------------ */

int wfs_stub_sink_write(void* ctx, uint32_t block, const void* data, uint32_t len) {
    (void)ctx;
    if (block >= wfs_stub_blocks) {
        return -1;
    }
    memcpy(wfs_stub_image + (size_t)block * len, data, len);
    return 0;
}

void wfs_stub_reset_counters(void) {
    wfs_stub_req_count = 0;
    wfs_stub_reads = 0;
    wfs_stub_last_sectors = 0;
    wfs_stub_fail_next = 0;
    wfs_stub_send_status = 0;
    wfs_stub_stop_after = 0;
    wfs_stub_flushes = 0;
    wfs_stub_die_next = 0;
    wfs_stub_replace = 0;
    wfs_stub_return_at_ms = 0;
    wfs_stub_direct_reads = 0;
    wfs_stub_direct_max_seen = 0;
    wfs_stub_direct_limit = 0;
    wfs_stub_direct_refuse = 0;
    wfs_stub_reborrows_live = 0;
    wfs_stub_last_reborrow_endpoint = -1;
    g_live_reborrow = 0;
    g_now_ms = 0;
    g_queue_head = 0;
    g_queue_len = 0;
}

int wfs_stub_build_volume(uint64_t size_bytes, uint32_t block_size,
                          const uint8_t uuid[WFS_UUID_LEN], uint64_t now_ns,
                          wfs_mkfs_layout_t* out_layout) {
    wfs_mkfs_params_t params;
    wfs_mkfs_sink_t sink;

    memset(&params, 0, sizeof(params));
    params.size_bytes = size_bytes;
    params.block_size = block_size;
    params.now_ns = now_ns;
    memcpy(params.uuid, uuid, WFS_UUID_LEN);

    if (wfs_mkfs_plan(&params, out_layout) != WASMOS_ERR_NONE) {
        return -1;
    }
    free(wfs_stub_image);
    wfs_stub_image = (uint8_t*)calloc(out_layout->total_blocks, out_layout->block_size);
    if (!wfs_stub_image) {
        return -1;
    }
    wfs_stub_blocks = out_layout->total_blocks;
    wfs_stub_block_size = out_layout->block_size;

    sink.ctx = NULL;
    sink.write_block = wfs_stub_sink_write;
    if (wfs_mkfs_format(&params, &sink, out_layout) != WASMOS_ERR_NONE) {
        return -1;
    }

    wasmos_wasm_runtime_init(&g_runtime);
    wasmos_sys_event_loop_init(&g_loop, WFS_STUB_REPLY_ENDPOINT, 0x1000);
    wfs_stub_live_endpoint = WFS_STUB_BLOCK_ENDPOINT;
    /* Target 0: "the only device you serve", which is what a single-disk backend
     * may take as read (wasmos_block_request_t). The fixture serves one image. */
    (void)wfs_block_configure(
        &g_blk, &g_loop, WFS_STUB_BLOCK_ENDPOINT, WFS_STUB_REPLY_ENDPOINT, WFS_STUB_BUF_ID, 0u);
    /* Following, as the driver is once mounted: a server that dies is waited
     * for. The subscription goes to an endpoint the fake server does not
     * answer, which leaves it pending, as harmless as a real answer. */
    (void)wfs_block_follow(&g_blk, WFS_STUB_PROC_ENDPOINT);
    wfs_ops_bind(&g_runtime, &g_blk);
    wfs_stub_reset_counters();
    return 0;
}

void wfs_stub_teardown(void) {
    free(wfs_stub_image);
    wfs_stub_image = NULL;
    wfs_stub_blocks = 0;
    wfs_stub_block_size = 0;
}

int32_t wfs_stub_run_task(wasmos_wasm_coroutine_t* task, wasmos_wasm_task_resume_fn fn,
                          void* user) {
    uint32_t spins = 0;
    int32_t value = 0;

    memset(task, 0, sizeof(*task));
    if (!wasmos_async_start(&g_runtime, task, fn, user)) {
        return -1;
    }
    for (;;) {
        (void)wasmos_wasm_coroutine_run_budget(&g_runtime, 64u);
        if (task->state == WASMOS_WASM_COROUTINE_DEAD) {
            break;
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
        if (++spins > 100000u) {
            return -1; /* a task that never progresses must not hang the suite */
        }
    }
    return wasmos_wasm_coroutine_join(task, &value);
}

/* stubs_wfs_block_server.h - a RAM-backed BLOCK server for the WFS host tests.
 *
 * Supplies the wasm IPC hostcalls the driver reaches the device through —
 * WASMOS_WASM_IMPORT expands to nothing off wasm, so these definitions link —
 * and answers BLOCK_IPC read/write requests out of an in-memory volume that
 * mkfs_wfs formatted.
 *
 * The request encoding is therefore under test alongside the driver: the fake
 * server divides the lba back out by the sector count it was handed, so a wrong
 * block-to-sector scaling shows up as a read of the wrong block rather than as a
 * silently different call.
 *
 * Nothing here reimplements scheduling. Tests link the real coroutine_wasm.c and
 * ipc_future_wasm.c and drive them through wfs_stub_run_task.
 */
#ifndef WASMOS_TEST_STUBS_WFS_BLOCK_SERVER_H
#define WASMOS_TEST_STUBS_WFS_BLOCK_SERVER_H

#include <stdint.h>

#include "wasmos/coroutine_wasm.h"
#include "wasmos/libsys.h"
#include "wfs_block.h"
#include "wfs_journal.h"
#include "wfs_mkfs.h"

#define WFS_STUB_REQ_LOG_MAX 64

/* The volume, in memory. Writable so a case can corrupt a block before mounting. */
extern uint8_t* wfs_stub_image;
extern uint32_t wfs_stub_blocks;
extern uint32_t wfs_stub_block_size;

/* Requests the driver issued, in order, as FILESYSTEM block numbers. A step that
 * let a block number live on the C stack across an await reads garbage on the
 * resume path, and the only visible symptom is a request for the wrong block —
 * so the sequence is recorded, not merely counted. */
extern uint32_t wfs_stub_req_blocks[WFS_STUB_REQ_LOG_MAX];
extern uint32_t wfs_stub_req_count;
extern uint32_t wfs_stub_reads;
extern uint32_t wfs_stub_last_sectors;

/* Answer the next request with BLOCK_IPC_ERROR. Cleared once it fires. */
extern int wfs_stub_fail_next;
/* Stop the device after this many requests: every request past it fails, and the
 * image keeps exactly the writes that landed first. Zero disables it.
 *
 * This is how the recovery suites produce a crash image. The alternative --
 * hand-building a log and asserting the reader accepts it -- would test the test
 * rather than the writer, and would keep passing if the writer's layout drifted
 * away from the reader's. */
extern uint32_t wfs_stub_stop_after;
/* Flushes the driver asked for, and the value wfs_stub_req_blocks records for
 * one. A flush names no block, so it needs a value no real block can take;
 * WFS_BLOCK_NONE is that value already. */
#define WFS_STUB_FLUSH_MARK WFS_BLOCK_NONE
extern uint32_t wfs_stub_flushes;
/* Non-zero makes wasmos_ipc_send report that failure instead of sending. */
extern int wfs_stub_send_status;
/* Fail the next staging copy into the server's block buffer, so a write cannot
 * be sent. Cleared once it fires. */
extern int wfs_stub_fail_stage;
/* The server dies holding the next transfer, unanswered: the kernel's hangup and
 * the registry's REMOVE land on the reply endpoint, followed by an ADD of a
 * replacement on a new endpoint when wfs_stub_replace is set. Cleared once it
 * fires. */
extern int wfs_stub_die_next;
extern int wfs_stub_replace;
/* The endpoint a live server owns, -1 when none does; and the endpoint the
 * request buffer was last granted to. */
extern int32_t wfs_stub_live_endpoint;
extern int32_t wfs_stub_last_grant_endpoint;

/* A server that died without a replacement registers again once the fixture's
 * clock reaches this many milliseconds; 0 never. The clock advances only while
 * the loop parks with nothing queued. Cleared once it fires. */
extern uint32_t wfs_stub_return_at_ms;
/* Milliseconds the fixture's clock has advanced since the volume was built. */
uint64_t wfs_stub_now_ms(void);

/* The server dies while nothing is in flight, as above. */
void wfs_stub_kill_server(int replace);
/* A replacement for a server that died registers, announced by a class ADD. */
void wfs_stub_server_returns(void);

wfs_block_t* wfs_stub_block(void);

/* A client's transfer buffer, as fs-manager would have reborrowed it to the
 * driver: the object id, the grant the driver holds on it, and its bytes. A
 * direct read (BLOCK_DST_XFER_BUFFER) lands here, and so does a staged copy
 * into a read's sink. */
#define WFS_STUB_CLIENT_BUF_ID 21
#define WFS_STUB_UPSTREAM_BORROW 31
#define WFS_STUB_CLIENT_BUF_SIZE (512u * 1024u)
extern uint8_t wfs_stub_client_buf[WFS_STUB_CLIENT_BUF_SIZE];
/* Reborrows of the upstream grant still outstanding, and the endpoint the last
 * one was made to. A direct read must name a live reborrow made to the server
 * it is sent to; the fake server refuses anything else. */
extern uint32_t wfs_stub_reborrows_live;
extern int32_t wfs_stub_last_reborrow_endpoint;
/* Direct requests served, the blocks each began at (in wfs_stub_req_blocks with
 * the rest) and the most sectors one moved. */
extern uint32_t wfs_stub_direct_reads;
extern uint32_t wfs_stub_direct_max_seen;
/* A server that moves at most this many sectors per direct request, reporting
 * the short count; 0 moves all it is asked for. */
extern uint32_t wfs_stub_direct_limit;
/* A server that refuses every direct read with BLOCK_IPC_ERROR, as virtio-blk
 * refuses one whose buffer it may not map for DMA. */
extern int wfs_stub_direct_refuse;

/* The driver -> server direction of the block buffer. Declared here because the
 * suites reach it through this fixture rather than through a hostcall header off
 * wasm. */
int32_t wasmos_block_buffer_write(int32_t phys, int32_t src, int32_t len, int32_t offset);

/* The sink that writes into the fixture's image. Exposed so a test can re-format
 * the volume in place — with a tree, say — after wfs_stub_build_volume has
 * allocated it. */
int wfs_stub_sink_write(void* ctx, uint32_t block, const void* data, uint32_t len);

/* Format a volume with mkfs_wfs into a fresh in-memory image, then bind a
 * runtime, an event loop and a block client over it. Returns 0, or -1 when the
 * geometry is unusable or the allocation fails. */
int wfs_stub_build_volume(uint64_t size_bytes, uint32_t block_size,
                          const uint8_t uuid[WFS_UUID_LEN], uint64_t now_ns,
                          wfs_mkfs_layout_t* out_layout);

void wfs_stub_teardown(void);
void wfs_stub_reset_counters(void);

/* Zero the task record, start `fn` on it, and drive the runtime and the event
 * loop until it is done — which is what the driver's own loop will do: resume
 * ready tasks, then deliver replies, which wakes whatever those tasks parked on.
 *
 * The record is zeroed because wasmos_async_start accepts only a NEW or DEAD
 * record and a caller-owned record is NEW exactly when it is zero; an
 * uninitialised stack record is refused whenever the stack does not hold zero.
 *
 * Returns the task's completion status: 0, or the negative packed code it failed
 * with.
 */
int32_t wfs_stub_run_task(wasmos_wasm_coroutine_t* task, wasmos_wasm_task_resume_fn fn, void* user);

/* Run `fn` as the body of one journal transaction, the way a driver operation
 * reaches it (wfs_journal.h).
 *
 * Every metadata writer STAGES its blocks into the log rather than writing them,
 * so a participant run outside a transaction is refused. A case that drives one
 * directly therefore has to supply the transaction its caller would, and this is
 * that -- open, run, then commit, or abandon when the body failed.
 *
 * static inline so that only the suites which drive a writer pull in the journal;
 * the read-only ones link the fixture without it.
 *
 * Returns 0, or the negative packed code the body or the commit failed with.
 */
static inline int32_t wfs_stub_run_txn(wfs_volume_t* vol, wasmos_wasm_task_resume_fn fn,
                                       void* user) {
    wasmos_wasm_coroutine_t task;
    wasmos_error_code_t rc = wfs_txn_open(vol);
    int32_t status;

    if (rc != WASMOS_ERR_NONE) {
        return (int32_t)rc;
    }
    status = wfs_stub_run_task(&task, fn, user);
    if (status != 0) {
        wfs_txn_abort(vol);
        return status;
    }
    rc = wfs_txn_close(vol);
    return rc == WASMOS_ERR_NONE ? 0 : (int32_t)rc;
}

#endif /* WASMOS_TEST_STUBS_WFS_BLOCK_SERVER_H */

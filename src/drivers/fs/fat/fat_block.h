/* fat_block.h - block-I/O layer for the FAT reactor.
 *
 * fs_fat is a pure block CLIENT: it finds its disk's server, asks it what the
 * device is (BLOCK_IPC_IDENTIFY_REQ), stages sectors in a transfer buffer it
 * owns and lends the server, and sends BLOCK_IPC_READ/WRITE requests.  Whether the block server
 * services them via PIO or DMA is its decision and opaque here.  The buffer holds METADATA
 * (FAT-table sectors, directory sectors, the boot sector) and bounces client
 * I/O.  Only the READ path can bypass it: whole sectors of a client read go
 * through the zero-copy borrow passthrough (fat_block_read_direct, the server
 * writes the client buffer itself).  Client writes and partial-sector reads
 * always stage here.
 *
 * The reactor serializes work to a single ACTIVE op, so at most one block
 * request is outstanding.  All of that singleton state — the outstanding
 * request, the staged sector and its cache tag, and the op to resume — lives in
 * the caller-owned fat_block_t (no module globals; per-op resume/cursor state
 * lives in fat_op_ctx_t).  The reactor sets blk->owner to the active op before
 * stepping it, so a completion knows whom to resume. */
#ifndef FS_FAT_FAT_BLOCK_H
#define FS_FAT_FAT_BLOCK_H

#include <stdint.h>
#include "fat_types.h"
#include "wasmos/api.h"
#include "wasmos_driver_abi.h"

#define FAT_BLOCK_NO_LBA 0xFFFFFFFFu /* loaded_lba sentinel: nothing staged */

typedef struct {
    /* The block server's endpoint, or -1 while no live instance serves the
     * disk. A supervised driver that ends comes back on a new endpoint under
     * the same `block` instance; the layer follows it (fat_block_follow), so
     * the mount and its open files carry over.
     *
     * The first instance is found the same way: the layer starts with no
     * server, fat_block_follow enumerates the `block` class, and whichever of
     * the enumeration and a later registration names the disk binds it. A
     * request begun before then is HELD, with no deadline, and sent once the
     * server is known: a filesystem may be started before its disk's driver.
     *
     * A request the ended instance never answered, and one begun before its
     * successor registered, is HELD and resent to the successor, so a restart
     * is invisible above this layer. The hold lasts WASMOS_BLOCK_HOLD_MS from
     * the server's end (abi/constants.yaml, block_hold); a server not back by
     * then is taken to be gone, and every request fails with
     * WASMOS_ERR_BLOCK_DEV_GONE until one is. Holding does not stall the
     * restart: the successor's module is read through fs-manager, which never
     * waits on a backend (docs/architecture/18-filesystem-stack.md, "Deferred
     * Replies"). A layer that does not follow its server cannot learn of a
     * successor, holds nothing, and fails such a transfer at once. */
    int32_t block_endpoint;
    int32_t reply_endpoint;
    /* Where `block` class events and the answers to the subscription and the
     * enumeration arrive, or -1 when the layer does not follow its server.
     * Kept apart from reply_endpoint, whose messages are matched by request
     * id. */
    int32_t follow_endpoint;
    /* The class name staged for the subscription, released when it is
     * answered; -1 otherwise. */
    int32_t follow_bid;
    /* The buffer the enumeration's provider records come back in
     * (fat_class_enumerate), released when it is answered; -1 otherwise. */
    int32_t lookup_bid;
    /* The process manager's refusal of the subscription, 0 when it was not
     * refused. A layer refused its subscription learns of no later
     * registration, so an enumeration that does not name the disk either ends
     * the wait for a server with this code. */
    int32_t follow_err;
    /* 1 once a server has been bound. Until then there is no outage to time:
     * a held request waits for the first registration without a deadline. */
    uint8_t bound;
    /* The server's grant of req_bid, revoked when the layer rebinds. */
    int32_t req_borrow;
    /* Transfer buffer a staged sector moves through (FAT_MAX_SECTOR_BYTES):
     * this layer owns it and lends it READ|WRITE to each server instance it
     * binds, revoking the previous grant first (stage_borrow). The server reads
     * a write's data from it and lands a read's there; the layer copies between
     * it and `sector`. */
    int32_t stage_bid;
    int32_t stage_borrow;
    int32_t next_req_id;

    /* Transfer buffer holding the wasmos_block_request_t of the outstanding
     * request, acquired and lent to the block server ONCE in fat_block_setup and
     * reused for every transfer. One slot is enough because this layer keeps a
     * single request in flight (see cur_req_id); a layer with several would need
     * a slot each, since a slot may not be reused until its reply lands. */
    int32_t req_bid;
    /* The `block` class instance of the disk this layer talks to, carried in
     * every request so the server never has to infer it from the sender. */
    uint32_t target;

    /* The outstanding IDENTIFY: the transfer buffer the server writes the
     * descriptor into, the server's WRITE grant of it, and where the descriptor
     * is copied once it has been validated. The buffer is acquired when the
     * request is begun and released when it ends, on every path: the client of
     * a request owns its buffer and the server is a transient grantee
     * (docs/architecture/12-dma-transfers.md). -1 / NULL while none is
     * outstanding. */
    int32_t ident_bid;
    int32_t ident_borrow;
    wasmos_block_descriptor_t* ident_out;

    /* Single outstanding request + staged sector (the buffer is a 1-sector
     * cache tagged by loaded_lba). */
    int32_t cur_req_id; /* outstanding block request id, 0 if idle */
    /* The outstanding request as staged: its type and descriptor, which a
     * resend to a successor repeats. A held request has a fresh cur_req_id
     * that was never sent, so a late reply from the ended instance matches
     * nothing. */
    int32_t cur_req_type;
    wasmos_block_request_t cur_req;
    uint8_t held;        /* cur_req waits for a server; nothing is on the wire */
    uint8_t hold_logged; /* the hold of this outage has been reported */
    /* The hold window of the current outage closed with no server back, or
     * no server can be learned of: the disk is taken to be gone until a server
     * is bound, and every request fails with gone_err. */
    uint8_t gone;
    /* Why: WASMOS_ERR_BLOCK_DEV_GONE for a server that did not come back, the
     * process manager's code when its refusal left no way to find one. */
    int32_t gone_err;
    uint32_t hold_deadline;   /* sched tick the window closes at, while no server runs */
    uint32_t wait_lba;        /* lba of the outstanding request */
    int32_t wait_resp_type;   /* expected BLOCK_IPC_*_RESP */
    uint8_t copy_into_sector; /* pull phys->sector on completion (reads) */
    uint8_t direct_read;      /* outstanding request landed in the client buffer */
    uint8_t direct_pending;   /* a FAT_CO_READ_DIRECT is mid-flight (yield-once flag) */
    uint32_t direct_sectors;  /* sectors the server reported for the last direct read */
    uint8_t write_pending;    /* a FAT_CO_WRITE is mid-flight (yield-once flag) */
    uint8_t flush_pending;    /* a FAT_CO_FLUSH is mid-flight (yield-once flag) */
    uint8_t ident_pending;    /* a fat_block_identify is mid-flight (yield-once flag) */
    uint32_t loaded_lba;      /* lba currently staged, or FAT_BLOCK_NO_LBA */

    /* Bytes transferred per request.  Defaults to FAT_SECTOR_SIZE and is raised
     * to the volume's own bytes_per_sector once the BPB is parsed: the FAT and
     * directory code parses `bytes_per_sector` bytes out of every staged
     * sector, so transferring only 512 of a 1024/2048/4096-byte sector would
     * feed it stale bytes.  Bounded by FAT_MAX_SECTOR_BYTES, which is what
     * `sector` below is sized for. */
    uint32_t sector_bytes;

    /* FAT32 FSInfo free-cluster accounting.  Seeded from the volume at mount and
     * adjusted by fat_fatent_write, which is the single point every allocation
     * and free passes through.  It lives here rather than in fat_mount_t
     * because the allocation paths take the mount by const pointer, and because
     * this is per-run state rather than volume geometry.
     *
     * `valid` is 0 when the volume arrived with the count already unset
     * (0xFFFFFFFF): the specification permits that and recomputing it means a
     * full FAT scan, so the count is then left alone rather than guessed. */
    uint32_t free_count;
    uint8_t free_count_valid;

    /* The volume is mounted read-only (the `ro=1` startup argument): no write
     * and no flush is sent to the server. fat_block_write fails with
     * WASMOS_ERR_FS_READ_ONLY, and fat_block_flush completes at once, since a
     * volume this layer never wrote has nothing to commit. */
    uint8_t read_only;

    uint8_t sector[FAT_MAX_SECTOR_BYTES];

    fat_op_ctx_t* owner; /* active op to resume on completion */
} fat_block_t;

void fat_block_configure(fat_block_t* blk, int32_t block_endpoint, int32_t reply_endpoint,
                         uint32_t target);

/* Set the per-request transfer size from the mounted volume's bytes_per_sector.
 * Refuses anything above FAT_MAX_SECTOR_BYTES or not a multiple of 512, leaving
 * the previous value; returns 0 on success, -1 otherwise. */
int fat_block_set_sector_bytes(fat_block_t* blk, uint32_t bytes);

/* Seed the FAT32 free-cluster count from the volume's FSInfo block and mark it
 * maintainable.  Not called for a volume whose count arrived unset. */
void fat_block_set_free_count(fat_block_t* blk, uint32_t count);

/* Acquire the dedicated block-buffer physical handle and the request buffer,
 * and lend the request buffer to the server when the layer was configured with
 * one. Returns 0, or -1. */
int fat_block_setup(fat_block_t* blk);

/* Find the server and follow it across a restart: subscribe to the `block`
 * class with events delivered to `follow_endpoint`, then enumerate the class.
 * The subscription goes first, so a registration between the two is announced
 * rather than lost (docs/architecture/36-partition-manager-and-block-identity.md,
 * "Discovery: subscribe, then enumerate"). Neither is waited for: both answers
 * arrive on `follow_endpoint`, which the caller watches and hands to
 * fat_block_event. Returns 0, or a negative packed code when a request could
 * not be staged or sent. */
int32_t fat_block_follow(fat_block_t* blk, int32_t proc_endpoint, int32_t follow_endpoint);

/* Consume one message from the follow endpoint. The enumeration's answer, or
 * an ADD, naming the disk on an endpoint the layer is not bound to moves the
 * layer there and sends what is held; a REMOVE of the server holds a request
 * it never answered. A provider named after it has ended is not bound, and
 * what is held waits for the one named next.
 *
 * Returns the op to fail, with *out_ok = 0 and its err set, only when what was
 * held could not be sent, or when no server can be learned of at all: the
 * enumeration refused, or the subscription refused and the enumeration naming
 * no live server. The disk is then gone with the process manager's code, which
 * the held request and every later one fail with, whichever of the refusal
 * and the request comes first. NULL otherwise, including when nothing was
 * queued. */
fat_op_ctx_t* fat_block_event(fat_block_t* blk, int* out_ok);

/* 1 while a request is held for a server that ended. The caller then bounds
 * its wait and calls fat_block_expire when it wakes, whatever woke it. 0 for a
 * request held for a server that has not registered yet, which waits without
 * a deadline. */
int fat_block_holding(const fat_block_t* blk);

/* Close the hold window once WASMOS_BLOCK_HOLD_MS have passed since the server
 * ended: the held transfer's op is returned with *out_ok = 0 and its err set to
 * WASMOS_ERR_BLOCK_DEV_GONE, and later transfers fail at once until a server
 * registers. Returns NULL while the window is open or nothing is held. */
fat_op_ctx_t* fat_block_expire(fat_block_t* blk, int* out_ok);

uint8_t* fat_block_sector(fat_block_t* blk); /* the metadata/bounce buffer */
/* Endpoint of the block server, needed to reborrow a client buffer to it. */
int32_t fat_block_server_endpoint(const fat_block_t* blk);
int fat_block_idle(const fat_block_t* blk); /* 1 if no request is outstanding */

/* The reactor sets the op that owns the buffer for the current step (whom a
 * completion resumes) and records a failure code onto it (used by FAT_CO_FAIL). */
void fat_block_set_owner(fat_block_t* blk, fat_op_ctx_t* ctx);
void fat_block_set_err(fat_block_t* blk, int32_t err);

/* Op-facing, coroutine-driven I/O (return fat_r_t):
 *  fat_need_sector: ensure `lba` is staged in fat_block_sector(); FAT_R_DONE if
 *    already cached, FAT_R_WAIT if a read was submitted (resume on completion),
 *    FAT_R_ERR on a hard send failure (owner->err set to WASMOS_ERR_FS_IO, or
 *    WASMOS_ERR_BLOCK_DEV_GONE when no live instance serves the disk).
 *  fat_block_write: push fat_block_sector() to `lba`; FAT_R_WAIT on submit,
 *    FAT_R_ERR on a hard send failure (owner->err set as above) or on a
 *    read-only layer (owner->err WASMOS_ERR_FS_READ_ONLY, nothing sent), and
 *    FAT_R_DONE on the resume call the coroutine macro makes after completion. */
fat_r_t fat_need_sector(fat_block_t* blk, uint32_t lba);
fat_r_t fat_block_write(fat_block_t* blk, uint32_t lba);

/* Ask the server what the device is (BLOCK_IPC_IDENTIFY_REQ, arg0 = the disk's
 * class instance, arg1 = a buffer this layer owns and lends the server WRITE),
 * landing the descriptor in *out, which must stay valid until the request
 * ends. FAT_R_WAIT on submit and FAT_R_DONE on the resume call after
 * completion, as fat_block_write; held and resent across a server restart
 * like any request, with the buffer lent to the successor.
 *
 * FAT_R_ERR at once, or a failed completion, records on the owner:
 * the server's own code when it answers BLOCK_IPC_ERROR;
 * WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_MALFORMED for an answer that is not a whole
 * descriptor; WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_VERSION for a layout this driver
 * does not know; WASMOS_ERR_FS_VOLUME_TOO_LARGE for a device longer than the
 * 32-bit LBA this layer sends can address; WASMOS_ERR_FS_BUFFER when the
 * descriptor buffer could not be acquired, lent or read; WASMOS_ERR_FS_IO when
 * the request could not be sent; and WASMOS_ERR_BLOCK_DEV_GONE as
 * fat_need_sector. *out is written only by a completion that succeeds. */
fat_r_t fat_block_identify(fat_block_t* blk, wasmos_block_descriptor_t* out);

/* Submit BLOCK_IPC_FLUSH_REQ: the server commits everything already written to
 * durable media. Every earlier write has completed by the time a flush can be
 * issued, because the layer keeps one request in flight, so the flush covers
 * all of them. It moves no data: the staged sector and its cache tag are left
 * as they were. Same yield-once contract and failure codes as fat_block_write;
 * a hold across a server restart resends it like any transfer. On a read-only
 * layer it is FAT_R_DONE at once and nothing is sent. */
fat_r_t fat_block_flush(fat_block_t* blk);

/* Submit a zero-copy read of `count` whole sectors from `lba` straight into the
 * client's transfer buffer at `dst_offset`. Nothing is staged here, so the
 * sector cache is untouched and stays valid. The caller must already have
 * reborrowed the buffer to the block server, and passes that `borrow_id` so a
 * bus-master server can map the destination instead of copying into it.
 * FAT_R_WAIT on submit, FAT_R_DONE on the resume call after completion, and
 * FAT_R_ERR on bad arguments or a hard send failure, with owner->err set as
 * fat_need_sector sets it (WASMOS_ERR_FS_BAD_ARGS for bad arguments). */
fat_r_t fat_block_read_direct(fat_block_t* blk, uint32_t lba, uint32_t count, int32_t buffer_id,
                              int32_t borrow_id, uint32_t dst_offset);

/* Sectors the server actually transferred for the direct read that just
 * completed. It may be fewer than asked for, so the caller advances by this
 * rather than by what it requested. Zero when the server refused the
 * destination or moved nothing: the request still completes, and the caller
 * reads those sectors through the staged sector. */
uint32_t fat_block_direct_sectors(const fat_block_t* blk);

/* Invalidate the sector cache (call when the buffer is repurposed). */
void fat_block_invalidate(fat_block_t* blk);

/* Release the buffer owned by ctx (op finished/aborted).  No-op otherwise. */
void fat_block_release(fat_block_t* blk, fat_op_ctx_t* ctx);

/* Drain one reply.  Returns the active op to resume, with *out_ok = 1 on success
 * or 0 on a block error.  Returns NULL for a spurious/unmatched reply.  The
 * kernel's hangup for the server lands here too, and holds or fails a request
 * it never answered as a REMOVE does in fat_block_event. */
fat_op_ctx_t* fat_block_complete(fat_block_t* blk, int* out_ok);

/* --- the process manager's registry, as this driver asks it --------------- */

/* Ask the process manager for every provider of `class_name`
 * (SVC_IPC_LOOKUP_CLASS_REQ, docs/architecture/09-process-and-ipc.md,
 * "Class-Based Discovery"). The request is sent from `reply_endpoint` under
 * `request_id` and NOT waited for: its SVC_IPC_LOOKUP_CLASS_RESP, or
 * SVC_IPC_ERROR, arrives there, and the caller hands the count it carries to
 * fat_class_provider.
 *
 * The class name goes in, and the provider records come back, in a transfer
 * buffer acquired here, which the caller owns from then on and releases once
 * the answer has been read. It is a whole transfer buffer, so it holds every
 * record the process manager writes into one.
 *
 * Returns the buffer id, or WASMOS_ERR_FS_BUFFER when the buffer could not be
 * acquired or written and WASMOS_ERR_FS_IO when the request could not be sent;
 * nothing is left to release then. */
int32_t fat_class_enumerate(int32_t proc_endpoint, int32_t reply_endpoint, const char* class_name,
                            int32_t request_id);

/* The endpoint of the provider registered at `instance`, among the first
 * `count` records the process manager wrote into `buffer_id` -- `count` being
 * arg0 of the SVC_IPC_LOOKUP_CLASS_RESP. Returns -1 when none of them is. */
int32_t fat_class_provider(int32_t buffer_id, int32_t count, uint32_t instance);

/* The packed code a SVC_IPC_ERROR from the process manager carries. Its
 * dispatcher reports arg0 = the refused request's type and arg1 = the code,
 * and a refused registration reports the code in arg0
 * (process_manager_services.c, pm_service_register_refuse); a request type is
 * positive and a code negative, which is what tells the layouts apart.
 * WASMOS_ERR_FS_BACKEND_IPC for a message that carries no code.
 * TODO(#795): SVC_IPC_ERROR has no single argument layout, so the code is
 * found by its sign; with one layout this reads one argument. */
int32_t fat_svc_error_code(const wasmos_ipc_message_t* m);

#endif /* FS_FAT_FAT_BLOCK_H */

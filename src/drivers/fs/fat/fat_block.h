/* fat_block.h - block-I/O layer for the FAT reactor.
 *
 * fs_fat is a pure block CLIENT: it stages sectors in a dedicated buffer and
 * sends BLOCK_IPC_READ/WRITE requests.  Whether the block server services them
 * via PIO or DMA is its decision and opaque here.  The buffer holds METADATA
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
#include "wasmos_driver_abi.h"

#define FAT_BLOCK_NO_LBA 0xFFFFFFFFu /* loaded_lba sentinel: nothing staged */

typedef struct {
    /* The block server's endpoint, or -1 while no live instance serves the
     * disk. A supervised driver that ends comes back on a new endpoint under
     * the same `block` instance; the layer follows it (fat_block_follow), so
     * the mount and its open files carry over.
     *
     * A transfer the ended instance never answered, and one begun before its
     * successor registered, is HELD and resent to the successor, so a restart
     * is invisible above this layer. The hold lasts WASMOS_BLOCK_HOLD_MS from
     * the server's end (abi/constants.yaml, block_hold); a server not back by
     * then is taken to be gone, and every transfer fails with
     * WASMOS_ERR_BLOCK_DEV_GONE until one is. Holding does not stall the
     * restart: the successor's module is read through fs-manager, which never
     * waits on a backend (docs/architecture/18-filesystem-stack.md, "Deferred
     * Replies"). A layer that does not follow its server cannot learn of a
     * successor, holds nothing, and fails such a transfer at once. */
    int32_t block_endpoint;
    int32_t reply_endpoint;
    /* Where `block` class events and the subscription's answer arrive, or -1
     * when the layer does not follow its server. Kept apart from
     * reply_endpoint, whose messages are matched by request id. */
    int32_t follow_endpoint;
    /* The class name staged for the subscription, released when it is
     * answered; -1 otherwise. */
    int32_t follow_bid;
    /* The server's grant of req_bid, revoked when the layer rebinds. */
    int32_t req_borrow;
    int32_t buf_phys; /* dedicated block buffer physical handle */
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
    /* The hold window of the current outage closed with no server back: the
     * disk is taken to be gone until a server registers. */
    uint8_t gone;
    uint32_t hold_deadline;   /* sched tick the window closes at, while no server runs */
    uint32_t wait_lba;        /* lba of the outstanding request */
    int32_t wait_resp_type;   /* expected BLOCK_IPC_*_RESP */
    uint8_t copy_into_sector; /* pull phys->sector on completion (reads) */
    uint8_t direct_read;      /* outstanding request landed in the client buffer */
    uint8_t direct_pending;   /* a FAT_CO_READ_DIRECT is mid-flight (yield-once flag) */
    uint32_t direct_sectors;  /* sectors the server reported for the last direct read */
    uint8_t write_pending;    /* a FAT_CO_WRITE is mid-flight (yield-once flag) */
    uint8_t flush_pending;    /* a FAT_CO_FLUSH is mid-flight (yield-once flag) */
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

/* Acquire the dedicated block-buffer physical handle.  Returns 0, or -1. */
int fat_block_setup(fat_block_t* blk);

/* Follow the server across a restart: subscribe to the `block` class with
 * events delivered to `follow_endpoint`, which the caller watches and hands to
 * fat_block_event. Not waited for; the answer arrives there too. Returns 0, or
 * a negative packed code when the request could not be sent. */
int32_t fat_block_follow(fat_block_t* blk, int32_t proc_endpoint, int32_t follow_endpoint);

/* Consume one message from the follow endpoint. A REMOVE of the server holds a
 * transfer it never answered; the ADD of a successor on another endpoint moves
 * the layer there and resends what is held. Returns the op to fail, with
 * *out_ok = 0 and its err set, only when that resend could not be made; NULL
 * otherwise, including when nothing was queued. */
fat_op_ctx_t* fat_block_event(fat_block_t* blk, int* out_ok);

/* 1 while a transfer is held for a server that is not there. The caller then
 * bounds its wait and calls fat_block_expire when it wakes, whatever woke it. */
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
 *    FAT_R_ERR on a hard send failure (owner->err set as above), and
 *    FAT_R_DONE on the resume call the coroutine macro makes after completion. */
fat_r_t fat_need_sector(fat_block_t* blk, uint32_t lba);
fat_r_t fat_block_write(fat_block_t* blk, uint32_t lba);

/* Submit BLOCK_IPC_FLUSH_REQ: the server commits everything already written to
 * durable media. Every earlier write has completed by the time a flush can be
 * issued, because the layer keeps one request in flight, so the flush covers
 * all of them. It moves no data: the staged sector and its cache tag are left
 * as they were. Same yield-once contract and failure codes as fat_block_write;
 * a hold across a server restart resends it like any transfer. */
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
 * rather than by what it requested. */
uint32_t fat_block_direct_sectors(const fat_block_t* blk);

/* Invalidate the sector cache (call when the buffer is repurposed). */
void fat_block_invalidate(fat_block_t* blk);

/* Release the buffer owned by ctx (op finished/aborted).  No-op otherwise. */
void fat_block_release(fat_block_t* blk, fat_op_ctx_t* ctx);

/* Drain one reply.  Returns the active op to resume, with *out_ok = 1 on success
 * or 0 on a block error.  Returns NULL for a spurious/unmatched reply.  The
 * kernel's hangup for the server lands here too, and fails a transfer it held
 * as fat_block_event does. */
fat_op_ctx_t* fat_block_complete(fat_block_t* blk, int* out_ok);

#endif /* FS_FAT_FAT_BLOCK_H */

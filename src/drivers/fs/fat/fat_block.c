/* fat_block.c - single-buffer block-I/O layer.  See fat_block.h.  State is
 * caller-owned (fat_block_t); no globals.  The driver issues no PIO or DMA
 * itself (that is the block server's job).  Staged transfers are one 512-byte
 * sector each and blk->sector is a 1-sector cache tagged by loaded_lba; only
 * fat_block_read_direct moves more than a sector, and it lands in the client's
 * buffer without touching the cache.  No request is waited for here: each is
 * sent, or held, and its answer is taken by fat_block_complete when the
 * reactor finds one queued. */
#include "fat_block.h"

#include <string.h>

#include "wasmos/api.h"
#include "wasmos/libsys.h" /* wasmos_sys_ipc_report_discard */
#include "wasmos_driver_abi.h"

void fat_block_configure(fat_block_t* blk, int32_t block_endpoint, int32_t reply_endpoint,
                         uint32_t target) {
    blk->sector_bytes = FAT_SECTOR_SIZE;
    /* The FSInfo accounting starts unknown: a caller that did not zero the
     * struct would otherwise present a garbage free count as valid and write it
     * back to the volume on the first allocation. */
    blk->free_count = 0;
    blk->free_count_valid = 0;
    blk->block_endpoint = block_endpoint;
    blk->reply_endpoint = reply_endpoint;
    blk->follow_endpoint = -1;
    blk->follow_bid = -1;
    blk->lookup_bid = -1;
    blk->follow_err = 0;
    blk->gone_err = WASMOS_ERR_BLOCK_DEV_GONE;
    blk->bound = 0u;
    blk->req_borrow = -1;
    blk->target = target;
    blk->req_bid = -1;
    blk->stage_bid = -1;
    blk->stage_borrow = -1;
    blk->next_req_id = 1;
    blk->cur_req_id = 0;
    blk->wait_lba = 0;
    blk->wait_resp_type = 0;
    blk->copy_into_sector = 0;
    blk->direct_read = 0;
    blk->direct_pending = 0;
    blk->direct_sectors = 0;
    blk->write_pending = 0;
    blk->flush_pending = 0;
    blk->ident_pending = 0;
    blk->ident_bid = -1;
    blk->ident_borrow = -1;
    blk->ident_out = 0;
    blk->loaded_lba = FAT_BLOCK_NO_LBA;
    blk->cur_req_type = 0;
    memset(&blk->cur_req, 0, sizeof(blk->cur_req));
    blk->held = 0u;
    blk->hold_logged = 0u;
    blk->gone = 0u;
    blk->hold_deadline = 0u;
    blk->owner = 0;
}

/* fat_block_server_ready's answer when no server is there but the hold window
 * is open: the transfer is staged and held rather than sent or failed. */
#define FAT_BLOCK_HOLD 1

/* Ticks in the hold window, rounded up as the kernel rounds a millisecond
 * window, so the hold is never shorter than WASMOS_BLOCK_HOLD_MS. */
static uint32_t fat_block_hold_ticks(void) {
    return (uint32_t)(((uint64_t)WASMOS_BLOCK_HOLD_MS * WASMOS_SCHED_TICK_HZ + 999u) / 1000u);
}

/* 1 once the hold window of the current outage has closed. Compared as a
 * signed difference, so it holds across the tick counter's wrap. */
static int fat_block_window_closed(const fat_block_t* blk) {
    return (int32_t)((uint32_t)wasmos_sched_ticks() - blk->hold_deadline) >= 0;
}

static int32_t fat_block_next_id(fat_block_t* blk) {
    int32_t id = blk->next_req_id++;
    if (blk->next_req_id < 1) {
        blk->next_req_id = 1;
    }
    return id;
}

/* Give back what an IDENTIFY holds. Releasing the buffer revokes the server's
 * grant of it with it. Does nothing when no IDENTIFY is outstanding. */
static void fat_block_identify_end(fat_block_t* blk) {
    if (blk->ident_bid >= 0) {
        (void)wasmos_xfer_buffer_release(blk->ident_bid);
    }
    blk->ident_bid = -1;
    blk->ident_borrow = -1;
    blk->ident_out = 0;
}

/* End the outstanding request as failed with `err`. Returns its op. */
static fat_op_ctx_t* fat_block_fail_current(fat_block_t* blk, int32_t err) {
    blk->cur_req_id = 0;
    blk->held = 0u;
    blk->direct_read = 0u;
    blk->loaded_lba = FAT_BLOCK_NO_LBA;
    fat_block_identify_end(blk);
    fat_block_set_err(blk, err);
    return blk->owner;
}

/* Park the outstanding request until a server is there. It takes a fresh id:
 * the instance that ended may still have answered the old one, and that reply
 * must not complete the resend. A request parked for the first server to
 * register is the ordinary start of a mount and is not reported. */
static void fat_block_hold(fat_block_t* blk) {
    blk->cur_req_id = fat_block_next_id(blk);
    blk->held = 1u;
    if (blk->bound && !blk->hold_logged) {
        blk->hold_logged = 1u;
        (void)printf("[fat] holding a block transfer until the disk driver returns\n");
    }
}

/* Lend the descriptor buffer to the bound server and send the IDENTIFY. A
 * grant to an instance that ended is dropped first: a buffer is lent to one
 * borrower at a time. Returns 0 or a packed code, as fat_block_submit. */
static int32_t fat_block_submit_identify(fat_block_t* blk) {
    if (blk->ident_borrow >= 0) {
        (void)wasmos_xfer_buffer_unborrow(blk->ident_borrow);
        blk->ident_borrow = -1;
    }
    blk->ident_borrow =
        wasmos_xfer_buffer_borrow(blk->block_endpoint, blk->ident_bid, WASMOS_BUFFER_GRANT_WRITE);
    if (blk->ident_borrow < 0) {
        blk->ident_borrow = -1;
        return WASMOS_ERR_FS_BUFFER;
    }
    if (wasmos_ipc_send(blk->block_endpoint,
                        blk->reply_endpoint,
                        BLOCK_IPC_IDENTIFY_REQ,
                        blk->cur_req_id,
                        (int32_t)blk->target,
                        blk->ident_bid,
                        0,
                        0) != 0) {
        return WASMOS_ERR_FS_IO;
    }
    return 0;
}

/* Put the outstanding request on the wire: a transfer or a flush stages
 * cur_req in the request buffer the server already holds a grant of, an
 * IDENTIFY lends its own buffer. Returns 0; WASMOS_ERR_FS_BUFFER when an
 * IDENTIFY's buffer could not be lent; WASMOS_ERR_FS_IO when the request could
 * not be staged or sent. */
static int32_t fat_block_submit(fat_block_t* blk) {
    if (blk->cur_req_type == BLOCK_IPC_IDENTIFY_REQ) {
        return fat_block_submit_identify(blk);
    }
    if (blk->req_bid < 0 ||
        wasmos_xfer_buffer_write(blk->req_bid, &blk->cur_req, (int32_t)sizeof(blk->cur_req), 0) !=
            0) {
        return WASMOS_ERR_FS_IO;
    }
    if (wasmos_ipc_send(blk->block_endpoint,
                        blk->reply_endpoint,
                        blk->cur_req_type,
                        blk->cur_req_id,
                        blk->req_bid,
                        0,
                        (int32_t)sizeof(blk->cur_req),
                        0) != 0) {
        return WASMOS_ERR_FS_IO;
    }
    return 0;
}

static fat_op_ctx_t* fat_block_server_gone(fat_block_t* blk);

/* Send the held request to the server just bound. A direct read names a grant
 * of the client's buffer, and the ended instance's grant ended with it, so the
 * buffer is reborrowed to the successor first, and the op keeps the new grant
 * for its later reads. Returns the op to fail when the resend could not be
 * made, else NULL. */
static fat_op_ctx_t* fat_block_resend(fat_block_t* blk) {
    int32_t rc;
    if (!blk->held || blk->block_endpoint < 0) {
        return 0;
    }
    if (blk->direct_read) {
        fat_op_ctx_t* op = blk->owner;
        int32_t borrow;
        if (!op || op->arg3 <= 0) {
            return fat_block_fail_current(blk, WASMOS_ERR_FS_BUFFER);
        }
        if (op->zc_borrow > 0) {
            (void)wasmos_xfer_buffer_unborrow(op->zc_borrow);
        }
        borrow =
            wasmos_xfer_buffer_reborrow(blk->block_endpoint, op->arg3, WASMOS_BUFFER_GRANT_WRITE);
        if (borrow <= 0) {
            op->zc_borrow = -1;
            return fat_block_fail_current(blk, WASMOS_ERR_FS_BUFFER);
        }
        op->zc_borrow = borrow;
        blk->cur_req.dst_borrow_id = borrow;
    } else if (blk->cur_req.dst_kind == BLOCK_DST_XFER_BUFFER) {
        /* A staged transfer names the staging buffer, which the rebind lent the
         * successor afresh. */
        blk->cur_req.dst_borrow_id = blk->stage_borrow;
    }
    blk->held = 0u;
    rc = fat_block_submit(blk);
    if (rc != 0) {
        /* An instance that ended since it was bound takes nothing; the request
         * goes back on hold for the provider named next. Anything else that
         * stops the send is this layer's own failure. */
        if (blk->follow_endpoint >= 0 &&
            wasmos_ipc_peer_await(blk->reply_endpoint, blk->block_endpoint) == WASMOS_NOENT) {
            blk->held = 1u;
            (void)fat_block_server_gone(blk);
            return 0;
        }
        return fat_block_fail_current(blk, rc);
    }
    return 0;
}

/* The server ended: nothing is sent to its endpoint again, and the hold window
 * opens. A layer that follows its server holds a transfer the server never
 * answered and returns NULL; one that does not fails it, returning its op with
 * err set. NULL also when nothing was outstanding. */
static fat_op_ctx_t* fat_block_server_gone(fat_block_t* blk) {
    if (blk->block_endpoint < 0) {
        return 0;
    }
    blk->block_endpoint = -1;
    blk->hold_deadline = (uint32_t)wasmos_sched_ticks() + fat_block_hold_ticks();
    if (blk->cur_req_id == 0 || blk->held) {
        return 0;
    }
    /* A read the server never answered may have half-landed in the block
     * buffer; nothing it holds is known good. */
    blk->loaded_lba = FAT_BLOCK_NO_LBA;
    if (blk->follow_endpoint < 0) {
        return fat_block_fail_current(blk, WASMOS_ERR_BLOCK_DEV_GONE);
    }
    fat_block_hold(blk);
    return 0;
}

/* An instance serves the disk at `endpoint`: lend it the request buffer, and
 * the staging buffer READ|WRITE. The previous grants are revoked first; a
 * buffer is lent to one borrower at a time. Returns 0, or -1 with the layer
 * left without a server when a buffer could not be lent. */
static int fat_block_rebind(fat_block_t* blk, int32_t endpoint) {
    if (blk->req_borrow >= 0) {
        (void)wasmos_xfer_buffer_unborrow(blk->req_borrow);
        blk->req_borrow = -1;
    }
    if (blk->stage_borrow >= 0) {
        (void)wasmos_xfer_buffer_unborrow(blk->stage_borrow);
        blk->stage_borrow = -1;
    }
    blk->block_endpoint = -1;
    blk->req_borrow = wasmos_xfer_buffer_borrow(endpoint, blk->req_bid, WASMOS_BUFFER_GRANT_READ);
    if (blk->req_borrow < 0) {
        blk->req_borrow = -1;
        return -1;
    }
    blk->stage_borrow = wasmos_xfer_buffer_borrow(
        endpoint, blk->stage_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (blk->stage_borrow < 0) {
        blk->stage_borrow = -1;
        (void)wasmos_xfer_buffer_unborrow(blk->req_borrow);
        blk->req_borrow = -1;
        return -1;
    }
    blk->block_endpoint = endpoint;
    blk->bound = 1u;
    blk->gone = 0u;
    blk->gone_err = WASMOS_ERR_BLOCK_DEV_GONE;
    blk->hold_logged = 0u;
    return 0;
}

int fat_block_setup(fat_block_t* blk) {
    /* Both acquired ONCE and lent once per server instance. Doing either per
     * transfer would be the expensive shape people assume a descriptor forces;
     * it is not the shape the descriptor asks for, and a re-grant would fail
     * ALREADY_BORROWED anyway. A layer configured without a server lends them
     * when one is bound (fat_block_bind). */
    blk->req_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(wasmos_block_request_t));
    if (blk->req_bid < 0) {
        blk->req_bid = -1;
        return -1;
    }
    blk->stage_bid = wasmos_xfer_buffer_acquire((int32_t)FAT_MAX_SECTOR_BYTES);
    if (blk->stage_bid < 0) {
        blk->stage_bid = -1;
        (void)wasmos_xfer_buffer_release(blk->req_bid);
        blk->req_bid = -1;
        return -1;
    }
    if (blk->block_endpoint >= 0 && fat_block_rebind(blk, blk->block_endpoint) != 0) {
        (void)wasmos_xfer_buffer_release(blk->req_bid);
        blk->req_bid = -1;
        (void)wasmos_xfer_buffer_release(blk->stage_bid);
        blk->stage_bid = -1;
        return -1;
    }
    return 0;
}

/* No server can be learned of: the disk is taken to be gone for the reason
 * `err`, which every request fails with until a server is bound -- the one
 * held now, whose op is returned, and each one begun later
 * (fat_block_server_ready). NULL when nothing was held. */
static fat_op_ctx_t* fat_block_unresolvable(fat_block_t* blk, int32_t err) {
    blk->gone = 1u;
    blk->gone_err = err;
    return blk->held ? fat_block_fail_current(blk, err) : 0;
}

/* The provider just named cannot be used and the layer has never had a
 * server. With a subscription its successor's ADD is still to come and the
 * layer goes on waiting for it, untimed. Without one nothing announces
 * another provider, so the disk is unfindable for the reason the subscription
 * was refused. Returns the op of a request that failed, or NULL. */
static fat_op_ctx_t* fat_block_no_first_server(fat_block_t* blk) {
    if (blk->bound || blk->block_endpoint >= 0 || blk->follow_err == 0) {
        return 0;
    }
    return fat_block_unresolvable(blk, blk->follow_err);
}

/* An instance is named as serving the disk at `provider`, an endpoint the
 * layer is not bound to: what the previous instance left unanswered is held,
 * the layer moves, and what is held is sent. Returns the op of a request that
 * failed, or NULL.
 *
 * The naming may be stale -- an enumeration or an ADD read after the instance
 * it names has ended, whose REMOVE and whose successor's ADD are still queued.
 * wasmos_ipc_peer_await refuses an endpoint with no live owner with NOENT, as
 * in fat_block_server_ready, and such a provider is not bound: nothing is
 * lent or sent to an endpoint id anyone may own next. The same holds for an
 * instance that ends between that check and the send, or that cannot be lent
 * the request buffer. What is held stays held for the provider named next: a
 * layer that had a server keeps the hold window of its outage
 * (fat_block_expire), and one that never had one waits untimed
 * (fat_block_no_first_server). */
static fat_op_ctx_t* fat_block_bind(fat_block_t* blk, int32_t provider) {
    fat_op_ctx_t* failed;
    if (wasmos_ipc_peer_await(blk->reply_endpoint, provider) == WASMOS_NOENT) {
        return fat_block_no_first_server(blk);
    }
    failed = fat_block_server_gone(blk);
    if (failed) {
        return failed;
    }
    if (fat_block_rebind(blk, provider) != 0) {
        return fat_block_no_first_server(blk);
    }
    return fat_block_resend(blk);
}

/* The request ids of the two requests sent from the follow endpoint. Class
 * events carry none, and each answer is told apart by its type as well. */
#define FAT_BLOCK_RID_SUBSCRIBE 1
#define FAT_BLOCK_RID_ENUMERATE 2

/* The enumeration's answer: `count` provider records in lookup_bid. The disk's
 * instance among them binds the layer, unless an ADD already has. A disk not
 * among them is waited for through the subscription, when there is one. */
static fat_op_ctx_t* fat_block_on_enumerated(fat_block_t* blk, int32_t count) {
    int32_t provider;
    if (blk->lookup_bid < 0) {
        return 0;
    }
    provider = fat_class_provider(blk->lookup_bid, count, blk->target);
    (void)wasmos_xfer_buffer_release(blk->lookup_bid);
    blk->lookup_bid = -1;
    if (provider >= 0) {
        return provider != blk->block_endpoint ? fat_block_bind(blk, provider) : 0;
    }
    if (blk->block_endpoint < 0 && blk->follow_err != 0) {
        return fat_block_unresolvable(blk, blk->follow_err);
    }
    return 0;
}

/* Act on `m`, a message received on the follow endpoint: the answer to the
 * subscription or the enumeration, or a SVC_IPC_CLASS_EVENT for `block` (arg0
 * the kind, arg1 the instance, arg2 the provider's endpoint). One instance has
 * one live provider, so an ADD naming another endpoint is a new instance of
 * the server, and what the layer holds is sent to it. Returns the op of a
 * request that failed, or NULL. */
static fat_op_ctx_t* fat_block_on_follow(fat_block_t* blk, const wasmos_ipc_message_t* m) {
    int32_t type = m->type;
    int32_t kind = m->arg0;
    uint32_t instance = (uint32_t)m->arg1;
    int32_t provider = m->arg2;
    fat_op_ctx_t* failed = 0;

    if (type == SVC_IPC_LOOKUP_CLASS_RESP) {
        return fat_block_on_enumerated(blk, m->arg0);
    }
    if (type == SVC_IPC_ERROR && m->request_id == FAT_BLOCK_RID_ENUMERATE) {
        if (blk->lookup_bid >= 0) {
            (void)wasmos_xfer_buffer_release(blk->lookup_bid);
            blk->lookup_bid = -1;
        }
        (void)printf("[fat] block class enumeration refused\n");
        /* An ADD may already have bound the layer; only a layer still without
         * a server is left with no way to find one. */
        return blk->block_endpoint < 0 ? fat_block_unresolvable(blk, fat_svc_error_code(m)) : 0;
    }
    if (type == SVC_IPC_SUBSCRIBE_CLASS_RESP || type == SVC_IPC_ERROR) {
        if (blk->follow_bid >= 0) {
            (void)wasmos_xfer_buffer_release(blk->follow_bid);
            blk->follow_bid = -1;
        }
        if (type == SVC_IPC_ERROR) {
            blk->follow_err = fat_svc_error_code(m);
            (void)printf("[fat] block class subscription refused; a restarted disk driver "
                         "is not followed\n");
        }
        return 0;
    }
    if (type != SVC_IPC_CLASS_EVENT || instance != blk->target) {
        return 0;
    }
    if (kind == SVC_CLASS_EVENT_REMOVE) {
        if (provider == blk->block_endpoint) {
            failed = fat_block_server_gone(blk);
        }
    } else if (kind == SVC_CLASS_EVENT_ADD && provider >= 0 && provider != blk->block_endpoint) {
        failed = fat_block_bind(blk, provider);
    }
    return failed;
}

/* 0 when a live instance serves the disk; FAT_BLOCK_HOLD when none does but
 * the layer follows its server and either no instance has registered yet or
 * the hold window is open; otherwise the code the disk is gone with:
 * WASMOS_ERR_BLOCK_DEV_GONE, which also marks the disk gone once the window
 * has closed, or the process manager's code when no server can be learned of
 * (fat_block_unresolvable).
 *
 * The await registered here also makes the server's end reach reply_endpoint
 * if it never answers. Its refusal with NOENT says the endpoint has no live
 * owner already -- an end whose hangup is still queued -- so nothing is sent to
 * an endpoint id anyone may own next. With no live server, the follow events
 * queued so far are read first, since they may name its successor. Called with
 * nothing outstanding, so no op can fail here. */
static int32_t fat_block_server_ready(fat_block_t* blk) {
    if (blk->block_endpoint >= 0 &&
        wasmos_ipc_peer_await(blk->reply_endpoint, blk->block_endpoint) == WASMOS_NOENT) {
        (void)fat_block_server_gone(blk);
    }
    if (blk->block_endpoint < 0 && blk->follow_endpoint >= 0) {
        wasmos_ipc_message_t m;
        while (wasmos_ipc_try_recv_message(blk->follow_endpoint, &m) > 0) {
            (void)fat_block_on_follow(blk, &m);
        }
    }
    if (blk->block_endpoint >= 0) {
        return 0;
    }
    if (blk->gone) {
        return blk->gone_err;
    }
    if (blk->follow_endpoint < 0) {
        return WASMOS_ERR_BLOCK_DEV_GONE;
    }
    if (!blk->bound) {
        return FAT_BLOCK_HOLD;
    }
    if (fat_block_window_closed(blk)) {
        blk->gone = 1u;
        blk->gone_err = WASMOS_ERR_BLOCK_DEV_GONE;
        return WASMOS_ERR_BLOCK_DEV_GONE;
    }
    return FAT_BLOCK_HOLD;
}

/* Send the request just staged, or hold it when `ready` is FAT_BLOCK_HOLD.
 * Returns 0, or fat_block_submit's code when it could not be sent. */
static int32_t fat_block_dispatch(fat_block_t* blk, int32_t ready) {
    int32_t rc;
    if (ready == FAT_BLOCK_HOLD) {
        fat_block_hold(blk);
        return 0;
    }
    rc = fat_block_submit(blk);
    if (rc != 0) {
        blk->cur_req_id = 0;
    }
    return rc;
}

int32_t fat_block_follow(fat_block_t* blk, int32_t proc_endpoint, int32_t follow_endpoint) {
    static const char k_class[] = "block";
    int32_t lookup;
    int32_t bid = wasmos_xfer_stage(k_class, (int32_t)sizeof(k_class));
    if (bid < 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    if (wasmos_ipc_send(proc_endpoint,
                        follow_endpoint,
                        SVC_IPC_SUBSCRIBE_CLASS_REQ,
                        FAT_BLOCK_RID_SUBSCRIBE,
                        follow_endpoint,
                        bid,
                        0,
                        0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_IO;
    }
    blk->follow_bid = bid;
    blk->follow_endpoint = follow_endpoint;
    lookup = fat_class_enumerate(proc_endpoint, follow_endpoint, k_class, FAT_BLOCK_RID_ENUMERATE);
    if (lookup < 0) {
        return lookup;
    }
    blk->lookup_bid = lookup;
    return 0;
}

fat_op_ctx_t* fat_block_event(fat_block_t* blk, int* out_ok) {
    if (out_ok) {
        *out_ok = 0;
    }
    wasmos_ipc_message_t m;
    if (blk->follow_endpoint < 0 || wasmos_ipc_try_recv_message(blk->follow_endpoint, &m) <= 0) {
        return 0;
    }
    return fat_block_on_follow(blk, &m);
}

int fat_block_holding(const fat_block_t* blk) {
    return blk->held && blk->bound;
}

fat_op_ctx_t* fat_block_expire(fat_block_t* blk, int* out_ok) {
    if (out_ok) {
        *out_ok = 0;
    }
    if (!blk->held || !blk->bound || blk->block_endpoint >= 0 || !fat_block_window_closed(blk)) {
        return 0;
    }
    blk->gone = 1u;
    return fat_block_fail_current(blk, WASMOS_ERR_BLOCK_DEV_GONE);
}

uint8_t* fat_block_sector(fat_block_t* blk) {
    return blk->sector;
}

int fat_block_idle(const fat_block_t* blk) {
    return blk->cur_req_id == 0;
}

void fat_block_set_owner(fat_block_t* blk, fat_op_ctx_t* ctx) {
    blk->owner = ctx;
}

void fat_block_set_err(fat_block_t* blk, int32_t err) {
    if (blk->owner) {
        blk->owner->err = err;
    }
}

void fat_block_invalidate(fat_block_t* blk) {
    blk->loaded_lba = FAT_BLOCK_NO_LBA;
}

void fat_block_set_free_count(fat_block_t* blk, uint32_t count) {
    if (!blk) {
        return;
    }
    blk->free_count = count;
    blk->free_count_valid = 1;
}

int fat_block_set_sector_bytes(fat_block_t* blk, uint32_t bytes) {
    if (!blk || bytes < FAT_SECTOR_SIZE || bytes > FAT_MAX_SECTOR_BYTES ||
        (bytes % FAT_SECTOR_SIZE) != 0) {
        return -1;
    }
    blk->sector_bytes = bytes;
    return 0;
}

/* Submit one block transfer of blk->sector_bytes (count = 1), or hold it while
 * the disk's driver restarts.  Returns 0; WASMOS_ERR_BLOCK_DEV_GONE when no
 * instance serves the disk and none is waited for; or WASMOS_ERR_FS_IO when the
 * layer is unconfigured, when staging the write into the staging buffer failed,
 * or when the request could not be sent. */
static int32_t fat_block_start(fat_block_t* blk, uint32_t lba, int rw) {
    int32_t rc;

    if (blk->reply_endpoint < 0 || blk->stage_bid < 0) {
        return WASMOS_ERR_FS_IO;
    }
    rc = fat_block_server_ready(blk);
    if (rc < 0) {
        return rc;
    }
    if (rw == 1 /* write */ &&
        wasmos_xfer_buffer_write(blk->stage_bid, blk->sector, (int32_t)blk->sector_bytes, 0) != 0) {
        return WASMOS_ERR_FS_IO;
    }

    blk->cur_req_id = fat_block_next_id(blk);
    blk->wait_lba = lba;
    blk->wait_resp_type = rw ? BLOCK_IPC_WRITE_RESP : BLOCK_IPC_READ_RESP;
    blk->copy_into_sector = rw ? 0u : 1u;
    blk->cur_req_type = rw ? BLOCK_IPC_WRITE_REQ : BLOCK_IPC_READ_REQ;

    memset(&blk->cur_req, 0, sizeof(blk->cur_req));
    blk->cur_req.version = BLOCK_REQUEST_VERSION;
    blk->cur_req.target = blk->target;
    blk->cur_req.lba = lba;
    blk->cur_req.sector_count = 1u;
    blk->cur_req.dst_kind = BLOCK_DST_XFER_BUFFER;
    blk->cur_req.dst_buffer_id = blk->stage_bid;
    blk->cur_req.dst_borrow_id = blk->stage_borrow;
    return fat_block_dispatch(blk, rc);
}

uint32_t fat_block_direct_sectors(const fat_block_t* blk) {
    return blk->direct_sectors;
}

int32_t fat_block_server_endpoint(const fat_block_t* blk) {
    return blk->block_endpoint;
}

fat_r_t fat_block_read_direct(fat_block_t* blk, uint32_t lba, uint32_t count, int32_t buffer_id,
                              int32_t borrow_id, uint32_t dst_offset) {
    /* The coroutine macros re-invoke this on resume (the case label sits before
     * the call), so completion must be reported on the second entry — the same
     * yield-once contract fat_block_write uses. fat_need_sector gets away
     * without a flag only because its sector cache answers the repeat call. */
    if (blk->direct_pending) {
        blk->direct_pending = 0;
        return FAT_R_DONE;
    }
    if (blk->reply_endpoint < 0 || buffer_id < 0 || count == 0 ||
        count > WASMOS_BLOCK_ZC_MAX_SECTORS) {
        fat_block_set_err(blk, WASMOS_ERR_FS_BAD_ARGS);
        return FAT_R_ERR;
    }
    int32_t rc = fat_block_server_ready(blk);
    if (rc < 0) {
        fat_block_set_err(blk, rc);
        return FAT_R_ERR;
    }
    blk->cur_req_id = fat_block_next_id(blk);
    blk->wait_lba = lba;
    blk->wait_resp_type = BLOCK_IPC_READ_RESP;
    /* Nothing lands in the staged sector, so do not pull it on completion and do
     * not retag the cache: whatever it held before is still what it holds. */
    blk->copy_into_sector = 0u;
    blk->direct_read = 1u;

    /* Same opcode as a staged read; only the destination differs. The borrow is
     * carried so the server can map the destination for device DMA, and a server
     * that only copies ignores it. */
    blk->cur_req_type = BLOCK_IPC_READ_REQ;
    memset(&blk->cur_req, 0, sizeof(blk->cur_req));
    blk->cur_req.version = BLOCK_REQUEST_VERSION;
    blk->cur_req.target = blk->target;
    blk->cur_req.lba = lba;
    blk->cur_req.sector_count = count;
    blk->cur_req.dst_kind = BLOCK_DST_XFER_BUFFER;
    blk->cur_req.dst_buffer_id = buffer_id;
    blk->cur_req.dst_borrow_id = borrow_id;
    blk->cur_req.dst_offset = dst_offset;
    if (fat_block_dispatch(blk, rc) != 0) {
        blk->direct_read = 0u;
        fat_block_set_err(blk, WASMOS_ERR_FS_IO);
        return FAT_R_ERR;
    }
    blk->direct_pending = 1u;
    return FAT_R_WAIT;
}

fat_r_t fat_need_sector(fat_block_t* blk, uint32_t lba) {
    if (blk->loaded_lba == lba) {
        return FAT_R_DONE; /* cache hit */
    }
    int32_t rc = fat_block_start(blk, lba, 0);
    if (rc != 0) {
        fat_block_set_err(blk, rc);
        return FAT_R_ERR;
    }
    return FAT_R_WAIT;
}

fat_r_t fat_block_write(fat_block_t* blk, uint32_t lba) {
    if (blk->write_pending) {
        blk->write_pending = 0; /* resumed: the write completed */
        return FAT_R_DONE;
    }
    if (blk->read_only) {
        fat_block_set_err(blk, WASMOS_ERR_FS_READ_ONLY);
        return FAT_R_ERR;
    }
    int32_t rc = fat_block_start(blk, lba, 1);
    if (rc != 0) {
        fat_block_set_err(blk, rc);
        return FAT_R_ERR;
    }
    blk->write_pending = 1;
    return FAT_R_WAIT;
}

fat_r_t fat_block_flush(fat_block_t* blk) {
    int32_t rc;

    if (blk->flush_pending) {
        blk->flush_pending = 0; /* resumed: the flush completed */
        return FAT_R_DONE;
    }
    if (blk->read_only) {
        return FAT_R_DONE;
    }
    if (blk->reply_endpoint < 0) {
        fat_block_set_err(blk, WASMOS_ERR_FS_IO);
        return FAT_R_ERR;
    }
    rc = fat_block_server_ready(blk);
    if (rc < 0) {
        fat_block_set_err(blk, rc);
        return FAT_R_ERR;
    }
    blk->cur_req_id = fat_block_next_id(blk);
    blk->wait_lba = 0u;
    blk->wait_resp_type = BLOCK_IPC_FLUSH_RESP;
    blk->copy_into_sector = 0u;
    blk->cur_req_type = BLOCK_IPC_FLUSH_REQ;

    /* A flush carries a descriptor for one field, `target`: a server may serve
     * several disks on one endpoint and infers nothing from the sender. The
     * zeroed remainder names no sectors and no destination. */
    memset(&blk->cur_req, 0, sizeof(blk->cur_req));
    blk->cur_req.version = BLOCK_REQUEST_VERSION;
    blk->cur_req.target = blk->target;
    if (fat_block_dispatch(blk, rc) != 0) {
        fat_block_set_err(blk, WASMOS_ERR_FS_IO);
        return FAT_R_ERR;
    }
    blk->flush_pending = 1;
    return FAT_R_WAIT;
}

fat_r_t fat_block_identify(fat_block_t* blk, wasmos_block_descriptor_t* out) {
    int32_t rc;

    if (blk->ident_pending) {
        blk->ident_pending = 0; /* resumed: the descriptor is in *out */
        return FAT_R_DONE;
    }
    if (!out || blk->reply_endpoint < 0) {
        fat_block_set_err(blk, WASMOS_ERR_FS_BAD_ARGS);
        return FAT_R_ERR;
    }
    rc = fat_block_server_ready(blk);
    if (rc < 0) {
        fat_block_set_err(blk, rc);
        return FAT_R_ERR;
    }
    blk->ident_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(*out));
    if (blk->ident_bid < 0) {
        blk->ident_bid = -1;
        fat_block_set_err(blk, WASMOS_ERR_FS_BUFFER);
        return FAT_R_ERR;
    }
    blk->ident_out = out;
    blk->cur_req_id = fat_block_next_id(blk);
    blk->wait_lba = 0u;
    blk->wait_resp_type = BLOCK_IPC_IDENTIFY_RESP;
    blk->copy_into_sector = 0u;
    blk->cur_req_type = BLOCK_IPC_IDENTIFY_REQ;
    /* An IDENTIFY names its device in an argument and stages no descriptor. */
    memset(&blk->cur_req, 0, sizeof(blk->cur_req));
    rc = fat_block_dispatch(blk, rc);
    if (rc != 0) {
        fat_block_identify_end(blk);
        fat_block_set_err(blk, rc);
        return FAT_R_ERR;
    }
    blk->ident_pending = 1;
    return FAT_R_WAIT;
}

/* Take the answer to the outstanding IDENTIFY: validate it, copy the
 * descriptor out, and give the buffer back. Returns 0, or the packed code
 * fat_block_identify documents. */
static int32_t fat_block_identify_take(fat_block_t* blk, const wasmos_ipc_message_t* reply) {
    wasmos_block_descriptor_t desc;
    int32_t err = 0;

    if (reply->type == BLOCK_IPC_ERROR || reply->arg0 < 0) {
        /* The server's refusal, relayed: it names what the server could not
         * do, which nothing here can restate. */
        err = reply->arg0 < 0 ? reply->arg0 : WASMOS_ERR_FS_IO;
    } else if (reply->type != BLOCK_IPC_IDENTIFY_RESP || reply->arg0 != 0 ||
               reply->arg1 < (int32_t)sizeof(desc)) {
        err = WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_MALFORMED;
    } else if (wasmos_xfer_buffer_read(blk->ident_bid, &desc, (int32_t)sizeof(desc), 0) != 0) {
        err = WASMOS_ERR_FS_BUFFER;
    } else if (desc.version != BLOCK_DESCRIPTOR_VERSION) {
        (void)printf("[fat] identify descriptor version mismatch\n");
        err = WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_VERSION;
    } else if (desc.lba_count > 0xFFFFFFFFull) {
        /* This layer addresses sectors with a 32-bit LBA, so a volume longer
         * than that has a tail it cannot reach. Refused rather than silently
         * truncated: a filesystem mounted over part of itself corrupts the
         * rest of it on the first allocation past the boundary.
         * TODO(#793): fat_block_start's `lba` parameter is what caps this; the
         * request descriptor already carries 64 bits, so widening the layer
         * is what lifts the 2 TiB ceiling. */
        (void)printf("[fat] volume extends beyond the addressable range\n");
        err = WASMOS_ERR_FS_VOLUME_TOO_LARGE;
    } else if (blk->ident_out) {
        *blk->ident_out = desc;
    }
    fat_block_identify_end(blk);
    return err;
}

void fat_block_release(fat_block_t* blk, fat_op_ctx_t* ctx) {
    if (blk->owner == ctx) {
        blk->owner = 0;
        /* An op torn down mid-flight (a failed completion) must not leave a
         * yield-once latch armed, or the next op's first direct read or write
         * would report completion without ever submitting one. */
        blk->direct_pending = 0u;
        blk->direct_read = 0u;
        blk->write_pending = 0u;
        blk->flush_pending = 0u;
        blk->ident_pending = 0u;
        /* Nor may it leave *ident_out, which is the op's storage, to be
         * written by an answer that arrives after it. */
        fat_block_identify_end(blk);
    }
}

fat_op_ctx_t* fat_block_complete(fat_block_t* blk, int* out_ok) {
    fat_op_ctx_t* owner = blk->owner;
    int32_t rtype, rreq, rstatus;
    wasmos_ipc_message_t reply;

    if (out_ok) {
        *out_ok = 0;
    }
    if (wasmos_ipc_recv_message(blk->reply_endpoint, &reply) < 0) {
        return 0; /* spurious wake */
    }
    rtype = reply.type;
    rreq = reply.request_id;
    rstatus = reply.arg0;

    /* WASMOS_IPC_HANGUP: arg0 names the endpoint whose owner ended. Owed for a
     * server this layer has sent to, and for the one it last awaited. */
    if (rtype == WASMOS_IPC_HANGUP) {
        return rstatus == blk->block_endpoint ? fat_block_server_gone(blk) : 0;
    }

    if (blk->cur_req_id == 0 || rreq != blk->cur_req_id) {
        /* Consumed and dropped.  On this path that is a block reply nobody will
         * ever see again, and the operation waiting for it stalls the whole FS
         * chain behind it -- so it is reported rather than silently returned. */
        wasmos_sys_ipc_report_discard("fs-fat/block", blk->reply_endpoint, blk->cur_req_id, &reply);
        return 0; /* stale/unmatched reply */
    }
    blk->cur_req_id = 0;

    /* An IDENTIFY moved nothing through the staged sector either. */
    if (blk->cur_req_type == BLOCK_IPC_IDENTIFY_REQ) {
        int32_t err = fat_block_identify_take(blk, &reply);
        if (err != 0) {
            fat_block_set_err(blk, err);
        } else if (out_ok) {
            *out_ok = 1;
        }
        return owner;
    }

    /* A direct read never touched the staged sector, so its outcome says nothing
     * about the cache either way — leave loaded_lba exactly as it was.
     *
     * Any answer completes the request: a refusal refuses the DESTINATION (a
     * server that may not map the client's buffer for DMA, or takes no
     * transfer buffer), not the blocks, so it reports zero sectors moved and
     * the op reads them through the staged sector instead (fat_op_read). A
     * device that cannot read the blocks fails that staged read with its own
     * reason. */
    if (blk->direct_read) {
        int32_t rsectors = reply.arg1;
        uint8_t moved = (rtype == blk->wait_resp_type && rstatus == 0 && rsectors > 0) ? 1u : 0u;
        blk->direct_sectors = moved ? (uint32_t)rsectors : 0u;
        blk->direct_read = 0u;
        if (out_ok) {
            *out_ok = 1;
        }
        return owner;
    }

    if (rtype == BLOCK_IPC_ERROR || rstatus != 0 || rtype != blk->wait_resp_type) {
        blk->loaded_lba = FAT_BLOCK_NO_LBA;
        return owner; /* out_ok stays 0 */
    }
    /* A flush moved nothing, so the staged sector still holds what it held. */
    if (blk->cur_req_type == BLOCK_IPC_FLUSH_REQ) {
        if (out_ok) {
            *out_ok = 1;
        }
        return owner;
    }
    if (blk->copy_into_sector &&
        wasmos_xfer_buffer_read(blk->stage_bid, blk->sector, (int32_t)blk->sector_bytes, 0) != 0) {
        blk->loaded_lba = FAT_BLOCK_NO_LBA;
        return owner;
    }
    blk->loaded_lba = blk->wait_lba; /* sector now holds this lba (read or write) */
    if (out_ok) {
        *out_ok = 1;
    }
    return owner;
}

int32_t fat_class_enumerate(int32_t proc_endpoint, int32_t reply_endpoint, const char* class_name,
                            int32_t request_id) {
    const int32_t size = wasmos_xfer_buffer_size();
    const int32_t name_len = (int32_t)strlen(class_name) + 1;
    int32_t bid;

    if (name_len > (int32_t)WASMOS_SVC_CLASS_MAX || size < name_len) {
        return WASMOS_ERR_FS_BUFFER;
    }
    bid = wasmos_xfer_buffer_acquire(size);
    if (bid < 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    if (wasmos_xfer_buffer_write(bid, class_name, name_len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_BUFFER;
    }
    if (wasmos_ipc_send(proc_endpoint,
                        reply_endpoint,
                        SVC_IPC_LOOKUP_CLASS_REQ,
                        request_id,
                        bid,
                        size / (int32_t)sizeof(svc_class_entry_t),
                        0,
                        0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_FS_IO;
    }
    return bid;
}

int32_t fat_class_provider(int32_t buffer_id, int32_t count, uint32_t instance) {
    const int32_t cap = wasmos_xfer_buffer_size() / (int32_t)sizeof(svc_class_entry_t);
    if (count > cap) {
        count = cap;
    }
    for (int32_t i = 0; i < count; ++i) {
        svc_class_entry_t entry;
        if (wasmos_xfer_buffer_read(
                buffer_id, &entry, (int32_t)sizeof(entry), i * (int32_t)sizeof(entry)) != 0) {
            return -1;
        }
        if (entry.instance == instance) {
            return (int32_t)entry.endpoint;
        }
    }
    return -1;
}

int32_t fat_svc_error_code(const wasmos_ipc_message_t* m) {
    if (m->arg0 < 0) {
        return m->arg0;
    }
    if (m->arg1 < 0) {
        return m->arg1;
    }
    return WASMOS_ERR_FS_BACKEND_IPC;
}

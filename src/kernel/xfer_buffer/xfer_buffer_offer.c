/*
 * The borrow offer: the IPC/xfer glue behind BUFFER_BORROW_OFFER
 * (docs/architecture/33-completion-ports.md, "Opening a channel").
 *
 * Kept out of xfer_buffer.c, which knows nothing of IPC: the offer runs the
 * IPC reservation, the registry borrow and the IPC post as three steps with no
 * lock held across them, so the registry lock (g_xfer_lock) never nests an IPC
 * lock and no xfer->IPC edge exists (docs/LOCK_HIERARCHY.md).
 */
#include "ipc.h"
#include "xfer_buffer.h"

/* ipc_offer_reserve's refusals, as the borrow answers them. A grantee that is
 * not a live message endpoint would drop the notice (ipc_owed_deliver frees a
 * record for anything else), so it is the offer's own code; a lender that owns
 * no endpoint is ending and could never hear of its own end. */
static int xfer_offer_reserve_code(int rc) {
    switch (rc) {
    case IPC_ERR_NOENT:
    case IPC_ERR_UNSUPPORTED:
        return WASMOS_ERR_XFER_BUFFER_OFFER_TARGET;
    case IPC_ERR_PEER_GONE:
        return WASMOS_NOENT;
    case IPC_ERR_INVALID:
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    default:
        return rc; /* WASMOS_FULL, WASMOS_NOMEM */
    }
}

/* Contract on the declaration in xfer_buffer.h. */
int xfer_buffer_borrow_offer(uint32_t lender_context, uint32_t grantee_endpoint, uint32_t buffer_id,
                             uint32_t flags, uint32_t* out_borrow_id) {
    const uint32_t rights = flags & ~BUFFER_BORROW_OFFER;
    uint32_t grantee_context = 0;
    ipc_owed_t* offer = 0;

    if (!out_borrow_id) {
        return WASMOS_ERR_XFER_BUFFER_NULL_ARG;
    }
    *out_borrow_id = 0;
    if (lender_context == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT;
    }
    if (rights == 0u || (rights & ~(BUFFER_BORROW_READ | BUFFER_BORROW_WRITE)) != 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS;
    }
    int rc = ipc_offer_reserve(grantee_endpoint, lender_context, &grantee_context, &offer);
    if (rc != IPC_OK) {
        return xfer_offer_reserve_code(rc);
    }

    xfer_buffer_t key = {BUFFER_KIND_TRANSFER, buffer_id, 0u};
    xfer_buffer_owner_t owner;
    xfer_buffer_borrow_t borrow;
    rc = xfer_buffer_get_owned(&key, lender_context, &owner);
    if (rc == WASMOS_ERR_NONE) {
        rc = xfer_buffer_borrow(&owner, grantee_context, rights, &borrow);
    }
    if (rc != WASMOS_ERR_NONE) {
        ipc_offer_cancel(offer);
        return rc;
    }
    /* A lender that unborrows before the post leaves a notice naming a borrow
     * that is gone; the grantee's xfer_buffer_lent_borrow check of arg1 then
     * fails and it drops the notice. */
    ipc_owed_post(offer, buffer_id, borrow.borrow_id, lender_context, rights);
    *out_borrow_id = borrow.borrow_id;
    return WASMOS_ERR_NONE;
}

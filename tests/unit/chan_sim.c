/* chan_sim.c - the simulated kernel of chan_sim.h. */

#include "chan_sim.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos_opcodes.h"

/* C11's aligned_alloc, which the host's libc defines; declared for a suite
 * built against WASMOS libc's <stdlib.h>, which does not (fs_chan_host.h). */
void* aligned_alloc(size_t alignment, size_t size);

sim_t g_sim;

void sim_clear(void) {
    for (int i = 0; i < g_sim.nbufs; ++i) {
        free(g_sim.bufs[i].mem);
    }
    memset(&g_sim, 0, sizeof(g_sim));
}

int sim_take_msg(sim_t* s, uint32_t ep, wasmos_sys_chan_msg_t* out) {
    sep_t* e = sim_ep(s, ep);
    if (!e || e->n == 0) {
        return 0;
    }
    *out = e->inbox[e->head];
    e->head = (e->head + 1) % SIM_INBOX;
    e->n--;
    return 1;
}

sbuf_t* sim_buf(sim_t* s, uint32_t id) {
    if (id < BUF_BASE || id >= BUF_BASE + (uint32_t)s->nbufs) {
        return 0;
    }
    sbuf_t* b = &s->bufs[id - BUF_BASE];
    return b->live ? b : 0;
}

sborrow_t* sim_borrow(sim_t* s, uint32_t id) {
    if (id < BORROW_BASE || id >= BORROW_BASE + (uint32_t)s->nborrows) {
        return 0;
    }
    sborrow_t* b = &s->borrows[id - BORROW_BASE];
    return b->live ? b : 0;
}

sep_t* sim_ep(sim_t* s, uint32_t id) {
    if (id < EP_BASE || id >= EP_BASE + (uint32_t)s->neps) {
        return 0;
    }
    sep_t* e = &s->eps[id - EP_BASE];
    return e->live ? e : 0;
}

void sim_post(sim_t* s, uint32_t ep, wasmos_sys_chan_msg_t m) {
    sep_t* e = sim_ep(s, ep);
    if (!e || e->n == SIM_INBOX) {
        return;
    }
    e->inbox[(e->head + e->n) % SIM_INBOX] = m;
    e->n++;
}

/* A borrow ends with every borrow reborrowed beneath it. */
void sim_borrow_end(sim_t* s, uint32_t id) {
    sborrow_t* b = sim_borrow(s, id);
    if (!b) {
        return;
    }
    b->live = 0;
    for (int i = 0; i < s->nborrows; ++i) {
        if (s->borrows[i].live && s->borrows[i].upstream == id) {
            sim_borrow_end(s, BORROW_BASE + (uint32_t)i);
        }
    }
}

void sim_buf_release(sim_t* s, uint32_t id) {
    sbuf_t* b = sim_buf(s, id);
    if (!b) {
        return;
    }
    for (int i = 0; i < s->nborrows; ++i) {
        if (s->borrows[i].live && s->borrows[i].buffer == id) {
            sim_borrow_end(s, BORROW_BASE + (uint32_t)i);
        }
    }
    b->live = 0;
    free(b->mem);
    b->mem = 0;
}

uint32_t sim_ep_create(sim_t* s, uint32_t owner, int notif) {
    sep_t* e = &s->eps[s->neps];
    memset(e, 0, sizeof(*e));
    e->owner = owner;
    e->notif = notif;
    e->live = 1;
    return EP_BASE + (uint32_t)s->neps++;
}

/* A party ends: what the kernel's release pass does for it. */
void sim_kill(sim_t* s, uint32_t ctx) {
    for (int i = 0; i < s->nbufs; ++i) {
        if (s->bufs[i].live && s->bufs[i].owner == ctx) {
            sim_buf_release(s, BUF_BASE + (uint32_t)i);
        }
    }
    for (int i = 0; i < s->nborrows; ++i) {
        if (s->borrows[i].live && s->borrows[i].borrower == ctx) {
            sim_borrow_end(s, BORROW_BASE + (uint32_t)i);
        }
    }
    for (int i = 0; i < s->neps; ++i) {
        sep_t* e = &s->eps[i];
        for (int g = 0; g < e->ngrants; ++g) {
            if (e->grants[g] == ctx) {
                e->grants[g--] = e->grants[--e->ngrants];
            }
        }
    }
    for (int i = 0; i < s->nawaits; ++i) {
        if (s->awaits[i].owner == ctx) {
            wasmos_sys_chan_msg_t m = {WASMOS_IPC_HANGUP, 0, s->awaits[i].awaited, ctx, 0, 0};
            sim_post(s, s->awaits[i].waiter, m);
            s->awaits[i] = s->awaits[--s->nawaits];
            i--;
        }
    }
    for (int i = 0; i < s->nwatches; ++i) {
        if (s->watches[i].lender == ctx) {
            wasmos_sys_chan_msg_t m = {
                WASMOS_IPC_HANGUP, 0, WASMOS_SYS_CHAN_NO_ENDPOINT, ctx, 0, 0};
            sim_post(s, s->watches[i].dest, m);
            s->watches[i] = s->watches[--s->nwatches];
            i--;
        }
    }
    for (int i = 0; i < s->neps; ++i) {
        if (s->eps[i].live && s->eps[i].owner == ctx) {
            s->eps[i].live = 0;
        }
    }
}

/* --- the kops over the simulated kernel --- */

#define SIM_PAGE 4096u

int32_t k_acquire(void* k, uint32_t size, uint32_t* out_id, void** out_base, uint32_t* out_size) {
    kparty_t* p = k;
    sim_t* s = p->s;
    uint32_t id;
    if (s->reuse_buffer_id) {
        id = (uint32_t)s->reuse_buffer_id;
        s->reuse_buffer_id = 0;
    } else {
        id = BUF_BASE + (uint32_t)s->nbufs++;
    }
    sbuf_t* b = &s->bufs[id - BUF_BASE];
    b->owner = p->ctx;
    b->size = size;
    /* Page-aligned, as the kernel's mapping of an object's whole pages is
     * (wasmos_sys_chan_kops_t, acquire): the ring headers at an object's
     * start rely on it. */
    size_t span = ((size_t)size + SIM_PAGE - 1u) & ~(size_t)(SIM_PAGE - 1u);
    b->mem = aligned_alloc(SIM_PAGE, span ? span : SIM_PAGE);
    if (b->mem) {
        memset(b->mem, 0, span ? span : SIM_PAGE);
    }
    b->live = 1;
    *out_id = id;
    *out_base = b->mem;
    *out_size = size;
    return 0;
}

void k_release(void* k, uint32_t id) {
    kparty_t* p = k;
    sbuf_t* b = sim_buf(p->s, id);
    if (b && b->owner == p->ctx) {
        sim_buf_release(p->s, id);
    }
}

int32_t sim_new_borrow(sim_t* s, uint32_t buffer, uint32_t lender, uint32_t borrower,
                       uint32_t rights, uint32_t upstream) {
    for (int i = 0; i < s->nborrows; ++i) {
        sborrow_t* b = &s->borrows[i];
        if (b->live && b->buffer == buffer && b->borrower == borrower) {
            return WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED;
        }
    }
    if (s->nborrows < 0 || s->nborrows >= SIM_BORROWS) {
        return WASMOS_NOMEM;
    }
    sborrow_t* b = &s->borrows[s->nborrows];
    memset(b, 0, sizeof(*b));
    b->buffer = buffer;
    b->lender = lender;
    b->borrower = borrower;
    b->rights = rights;
    b->upstream = upstream;
    b->live = 1;
    return (int32_t)(BORROW_BASE + (uint32_t)s->nborrows++);
}

int32_t k_borrow(void* k, uint32_t grantee_ep, uint32_t id, uint32_t flags) {
    kparty_t* p = k;
    sim_t* s = p->s;
    sbuf_t* b = sim_buf(s, id);
    sep_t* e = sim_ep(s, grantee_ep);
    if (!b || b->owner != p->ctx) {
        return WASMOS_ERR_XFER_BUFFER_NOT_OWNER;
    }
    if (!e) {
        return WASMOS_ERR_XFER_BUFFER_OFFER_TARGET;
    }
    int32_t borrow = sim_new_borrow(s, id, p->ctx, e->owner, flags & ~WASMOS_SYS_CHAN_OFFER, 0u);
    if (borrow < 0) {
        return borrow;
    }
    if (flags & WASMOS_SYS_CHAN_OFFER) {
        wasmos_sys_chan_msg_t m = {WASMOS_IPC_BORROW_OFFER, 0, id, (uint32_t)borrow, p->ctx, flags};
        sim_post(s, grantee_ep, m);
        int have = 0;
        for (int i = 0; i < s->nwatches; ++i) {
            have |= s->watches[i].lender == p->ctx && s->watches[i].dest == grantee_ep;
        }
        if (!have) {
            s->watches[s->nwatches].lender = p->ctx;
            s->watches[s->nwatches].dest = grantee_ep;
            s->nwatches++;
        }
    }
    return borrow;
}

int32_t k_reborrow(void* k, uint32_t upstream, uint32_t grantee_ep, uint32_t flags) {
    kparty_t* p = k;
    sim_t* s = p->s;
    sborrow_t* up = sim_borrow(s, upstream);
    sep_t* e = sim_ep(s, grantee_ep);
    if (!up || up->borrower != p->ctx) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if ((flags & ~up->rights) != 0u) {
        return WASMOS_ERR_XFER_BUFFER_RIGHTS_AMPLIFICATION;
    }
    if (!e) {
        return WASMOS_NOENT;
    }
    return sim_new_borrow(s, up->buffer, p->ctx, e->owner, flags, upstream);
}

int32_t k_unborrow(void* k, uint32_t id) {
    kparty_t* p = k;
    sim_t* s = p->s;
    s->unborrow_calls++;
    sborrow_t* b = sim_borrow(s, id);
    if (!b || b->lender != p->ctx) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if (b->dma_mapped) {
        return WASMOS_ERR_XFER_BUFFER_DMA_MAPPED;
    }
    sim_borrow_end(s, id);
    return 0;
}

int32_t k_lent_borrow(void* k, uint32_t id, uint32_t lender, uint32_t flags) {
    kparty_t* p = k;
    sim_t* s = p->s;
    for (int i = 0; i < s->nborrows; ++i) {
        sborrow_t* b = &s->borrows[i];
        if (b->live && b->buffer == id && b->lender == lender && b->borrower == p->ctx &&
            (flags & ~b->rights) == 0u) {
            return (int32_t)(BORROW_BASE + (uint32_t)i);
        }
    }
    return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
}

int32_t k_borrow_size(void* k, uint32_t borrow) {
    kparty_t* p = k;
    sborrow_t* b = sim_borrow(p->s, borrow);
    if (!b || b->borrower != p->ctx) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    return (int32_t)sim_buf(p->s, b->buffer)->size;
}

int32_t k_map(void* k, uint32_t id, uint32_t borrow, void** out_base) {
    kparty_t* p = k;
    sim_t* s = p->s;
    sborrow_t* b = sim_borrow(s, borrow);
    if (!b || b->borrower != p->ctx || b->buffer != id) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if (s->fail_map) {
        s->fail_map = 0;
        return WASMOS_ERR_LINMEM_NO_WINDOW;
    }
    b->mapped++;
    *out_base = sim_buf(s, id)->mem;
    return 0;
}

void k_unmap(void* k, uint32_t borrow) {
    kparty_t* p = k;
    sim_t* s = p->s;
    if (borrow >= BORROW_BASE && borrow < BORROW_BASE + (uint32_t)s->nborrows) {
        sborrow_t* b = &s->borrows[borrow - BORROW_BASE];
        if (b->borrower == p->ctx && b->mapped > 0) {
            b->mapped--;
        }
    }
}

uint8_t* sim_access(kparty_t* p, uint32_t id, uint32_t borrow, uint32_t off, uint32_t n,
                    uint32_t right, int32_t* rc) {
    sim_t* s = p->s;
    sbuf_t* buf = sim_buf(s, id);
    if (!buf) {
        *rc = WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
        return 0;
    }
    if (borrow == 0u) {
        if (buf->owner != p->ctx) {
            *rc = WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
            return 0;
        }
    } else {
        sborrow_t* b = sim_borrow(s, borrow);
        if (!b || b->borrower != p->ctx || b->buffer != id) {
            *rc = WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
            return 0;
        }
        if ((b->rights & right) == 0u) {
            *rc = WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS;
            return 0;
        }
    }
    if ((uint64_t)off + n > buf->size) {
        *rc = WASMOS_ERR_XFER_BUFFER_RANGE;
        return 0;
    }
    *rc = 0;
    return buf->mem + off;
}

int32_t k_read(void* k, uint32_t id, uint32_t borrow, uint32_t off, void* dst, uint32_t n) {
    int32_t rc;
    uint8_t* src = sim_access(k, id, borrow, off, n, WASMOS_SYS_CHAN_READ, &rc);
    if (src) {
        memcpy(dst, src, n);
        kparty_t* p = k;
        if (p->s->after_read) {
            p->s->after_read(id, sim_buf(p->s, id)->mem);
        }
    }
    return rc;
}

int32_t k_write(void* k, uint32_t id, uint32_t borrow, uint32_t off, const void* src, uint32_t n) {
    int32_t rc;
    uint8_t* dst = sim_access(k, id, borrow, off, n, WASMOS_SYS_CHAN_WRITE, &rc);
    if (dst) {
        memcpy(dst, src, n);
    }
    return rc;
}

int32_t k_notification_create(void* k) {
    kparty_t* p = k;
    return (int32_t)sim_ep_create(p->s, p->ctx, 1);
}

int sim_may_ring(sep_t* e, uint32_t ctx) {
    if (e->owner == ctx) {
        return 1;
    }
    for (int g = 0; g < e->ngrants; ++g) {
        if (e->grants[g] == ctx) {
            return 1;
        }
    }
    return 0;
}

int32_t k_notify(void* k, uint32_t ep) {
    kparty_t* p = k;
    sep_t* e = sim_ep(p->s, ep);
    if (!e || !e->notif) {
        return WASMOS_NOENT;
    }
    if (!sim_may_ring(e, p->ctx)) {
        return WASMOS_DENIED;
    }
    e->count++;
    e->notifies++;
    return 0;
}

int32_t k_take(void* k, uint32_t ep) {
    kparty_t* p = k;
    sep_t* e = sim_ep(p->s, ep);
    if (!e || e->owner != p->ctx) {
        return WASMOS_NOENT;
    }
    uint32_t c = e->count;
    e->count = 0;
    return (int32_t)c;
}

int32_t k_grant(void* k, uint32_t bell, uint32_t grantee_ep) {
    kparty_t* p = k;
    sim_t* s = p->s;
    sep_t* e = sim_ep(s, bell);
    sep_t* g = sim_ep(s, grantee_ep);
    if (!e || e->owner != p->ctx || !g) {
        return WASMOS_NOENT;
    }
    if (s->fail_grant_full) {
        s->fail_grant_full = 0;
        return WASMOS_FULL;
    }
    if (!sim_may_ring(e, g->owner)) {
        e->grants[e->ngrants++] = g->owner;
    }
    return 0;
}

int32_t k_revoke(void* k, uint32_t bell, uint32_t ctx) {
    kparty_t* p = k;
    sep_t* e = sim_ep(p->s, bell);
    p->s->revoke_calls++;
    if (!e || e->owner != p->ctx) {
        return WASMOS_NOENT;
    }
    for (int g = 0; g < e->ngrants; ++g) {
        if (e->grants[g] == ctx) {
            e->grants[g] = e->grants[--e->ngrants];
            return 0;
        }
    }
    return 0;
}

int32_t k_peer_await(void* k, uint32_t waiter, uint32_t awaited) {
    kparty_t* p = k;
    sim_t* s = p->s;
    sep_t* a = sim_ep(s, awaited);
    if (!a) {
        return WASMOS_NOENT;
    }
    /* One record per (waiter, awaited) pair, as the kernel keeps
     * (ipc_peer_await). */
    for (int i = 0; i < s->nawaits; ++i) {
        if (s->awaits[i].waiter == waiter && s->awaits[i].awaited == awaited) {
            return 0;
        }
    }
    if (s->nawaits >= SIM_AWAITS) {
        return WASMOS_FULL;
    }
    s->awaits[s->nawaits].waiter = waiter;
    s->awaits[s->nawaits].awaited = awaited;
    s->awaits[s->nawaits].owner = a->owner;
    s->nawaits++;
    return 0;
}

int32_t k_endpoint_owner(void* k, uint32_t ep) {
    kparty_t* p = k;
    sep_t* e = sim_ep(p->s, ep);
    return e ? (int32_t)e->owner : WASMOS_NOENT;
}

uint32_t k_ticks(void* k) {
    kparty_t* p = k;
    p->s->tick_reads++;
    return p->s->ticks;
}

const wasmos_sys_chan_kops_t g_kops = {
    k_acquire,     k_release, k_borrow, k_reborrow, k_unborrow,   k_lent_borrow,
    k_borrow_size, k_map,     k_unmap,  k_read,     k_write,      k_notification_create,
    k_notify,      k_take,    k_grant,  k_revoke,   k_peer_await, k_endpoint_owner,
    k_ticks,
};

/* ===================================================================== */
/* Parties                                                               */
/* ===================================================================== */

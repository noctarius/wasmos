/* fs_manager_dispatch.c - when fs-manager takes a record off a client's SQ.
 * See fs_manager_dispatch.h for the contract. */
#include "fs_manager_dispatch.h"

#include <string.h>

static fsmgr_dispatch_ctx_t* dispatch_find(const fsmgr_dispatch_t* d, uint32_t context) {
    for (fsmgr_dispatch_ctx_t* c = d->contexts; c; c = c->next) {
        if (c->context == context) {
            return c;
        }
    }
    return 0;
}

/* Free a context's state once nothing is in flight and no resume is owed. */
static void dispatch_release_idle(fsmgr_dispatch_t* d, fsmgr_dispatch_ctx_t* c) {
    if (c->inflight != 0u || c->busy_fds != 0u || c->deferred) {
        return;
    }
    for (fsmgr_dispatch_ctx_t** p = &d->contexts; *p; p = &(*p)->next) {
        if (*p == c) {
            *p = c->next;
            fsmgr_dispatch_mem_free(c);
            return;
        }
    }
}

static uint32_t dispatch_fd_bit(int32_t fd) {
    return fd >= 0 && fd < 32 ? 1u << (uint32_t)fd : 0u;
}

void fsmgr_dispatch_init(fsmgr_dispatch_t* d) {
    memset(d, 0, sizeof(*d));
}

int fsmgr_dispatch_take(fsmgr_dispatch_t* d, uint32_t context, const fsmgr_dispatch_req_t* req) {
    fsmgr_dispatch_ctx_t* c;
    if (req->exempt) {
        return FSMGR_DISPATCH_TAKE;
    }
    c = dispatch_find(d, context);
    if (!c) {
        c = (fsmgr_dispatch_ctx_t*)fsmgr_dispatch_mem_alloc(sizeof(*c));
        if (!c) {
            d->alloc_deferred = 1;
            return FSMGR_DISPATCH_DEFER;
        }
        memset(c, 0, sizeof(*c));
        c->context = context;
        c->next = d->contexts;
        d->contexts = c;
    }
    if (c->inflight >= FSMGR_CLIENT_INFLIGHT ||
        (req->ordered && (c->busy_fds & dispatch_fd_bit(req->fd)) != 0u)) {
        c->deferred = 1;
        return FSMGR_DISPATCH_DEFER;
    }
    c->inflight++;
    if (req->ordered) {
        c->busy_fds |= dispatch_fd_bit(req->fd);
    }
    return FSMGR_DISPATCH_TAKE;
}

static void dispatch_uncount(fsmgr_dispatch_ctx_t* c, const fsmgr_dispatch_req_t* req) {
    if (c->inflight > 0u) {
        c->inflight--;
    }
    if (req->ordered) {
        c->busy_fds &= ~dispatch_fd_bit(req->fd);
    }
}

void fsmgr_dispatch_untake(fsmgr_dispatch_t* d, uint32_t context, const fsmgr_dispatch_req_t* req) {
    fsmgr_dispatch_ctx_t* c;
    if (req->exempt) {
        return;
    }
    c = dispatch_find(d, context);
    if (!c) {
        return;
    }
    dispatch_uncount(c, req);
    dispatch_release_idle(d, c);
}

int fsmgr_dispatch_end(fsmgr_dispatch_t* d, uint32_t context, const fsmgr_dispatch_req_t* req) {
    fsmgr_dispatch_ctx_t* c;
    int resume;
    if (req->exempt) {
        return 0;
    }
    c = dispatch_find(d, context);
    if (!c) {
        return 0;
    }
    dispatch_uncount(c, req);
    resume = c->deferred;
    c->deferred = 0;
    dispatch_release_idle(d, c);
    return resume;
}

void fsmgr_dispatch_alloc_failed(fsmgr_dispatch_t* d) {
    d->alloc_deferred = 1;
}

int fsmgr_dispatch_record_freed(fsmgr_dispatch_t* d) {
    int resume = d->alloc_deferred;
    d->alloc_deferred = 0;
    return resume;
}

uint32_t fsmgr_dispatch_inflight(const fsmgr_dispatch_t* d, uint32_t context) {
    const fsmgr_dispatch_ctx_t* c = dispatch_find(d, context);
    return c ? c->inflight : 0u;
}

void fsmgr_dispatch_forget(fsmgr_dispatch_t* d, uint32_t context) {
    for (fsmgr_dispatch_ctx_t** p = &d->contexts; *p; p = &(*p)->next) {
        if ((*p)->context == context) {
            fsmgr_dispatch_ctx_t* c = *p;
            *p = c->next;
            fsmgr_dispatch_mem_free(c);
            return;
        }
    }
}

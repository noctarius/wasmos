/* chan_wasm.c - the completion-channel library's WASM glue: the kernel ops over
 * the wasmos host calls and the loop-less initialisers over them. The loop form
 * is chan_loop_wasm.c. Contract in wasmos/libsys.h ("completion channels") and
 * wasmos/chan.h; design in docs/architecture/33-completion-ports.md. */
#include "wasmos/libsys.h"

/* --- kernel ops over the host calls --- */

static int32_t cw_acquire(void* k, uint32_t size, uint32_t* out_id, void** out_base,
                          uint32_t* out_size) {
    (void)k;
    int32_t id = wasmos_xfer_buffer_acquire((int32_t)size);
    if (id < 0) {
        return id;
    }
    int32_t off = wasmos_xfer_buffer_map(id);
    if (off < 0) {
        (void)wasmos_xfer_buffer_release(id);
        return off;
    }
    /* The kernel rounds an acquire up to whole pages (abi/hostcalls.yaml,
     * xfer_buffer_acquire). */
    uint32_t real = (size + 4095u) & ~4095u;
    void* base = (void*)(uintptr_t)(uint32_t)off;
    memset(base, 0, real);
    *out_id = (uint32_t)id;
    *out_base = base;
    *out_size = real;
    return 0;
}

static void cw_release(void* k, uint32_t buffer_id) {
    (void)k;
    /* The owner's release detaches its window and revokes every borrow. */
    (void)wasmos_xfer_buffer_release((int32_t)buffer_id);
}

static int32_t cw_borrow(void* k, uint32_t grantee_ep, uint32_t buffer_id, uint32_t flags) {
    (void)k;
    return wasmos_xfer_buffer_borrow((int32_t)grantee_ep, (int32_t)buffer_id, (int32_t)flags);
}

static int32_t cw_reborrow(void* k, uint32_t upstream, uint32_t grantee_ep, uint32_t flags) {
    (void)k;
    return wasmos_xfer_buffer_reborrow((int32_t)grantee_ep, (int32_t)upstream, (int32_t)flags);
}

static int32_t cw_unborrow(void* k, uint32_t borrow_id) {
    (void)k;
    return wasmos_xfer_buffer_unborrow((int32_t)borrow_id);
}

static int32_t cw_lent_borrow(void* k, uint32_t buffer_id, uint32_t lender, uint32_t flags) {
    (void)k;
    return wasmos_xfer_buffer_lent_borrow((int32_t)buffer_id, (int32_t)lender, (int32_t)flags);
}

static int32_t cw_borrow_size(void* k, uint32_t borrow_id) {
    (void)k;
    return wasmos_xfer_buffer_borrow_size((int32_t)borrow_id);
}

static int32_t cw_map_borrowed(void* k, uint32_t buffer_id, uint32_t borrow_id, void** out_base) {
    (void)k;
    (void)buffer_id;
    int32_t off = wasmos_xfer_buffer_map_borrow(
        (int32_t)borrow_id, (int32_t)(WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE));
    if (off < 0) {
        return off;
    }
    *out_base = (void*)(uintptr_t)(uint32_t)off;
    return 0;
}

static void cw_unmap_borrowed(void* k, uint32_t borrow_id) {
    (void)k;
    (void)wasmos_xfer_buffer_unmap_borrow((int32_t)borrow_id);
}

/* The kernel finds the caller's right to the object itself, as owner or as
 * borrower, so the borrow id is not passed. */
static int32_t cw_read(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off, void* dst,
                       uint32_t n) {
    (void)k;
    (void)borrow_id;
    return wasmos_xfer_buffer_read((int32_t)buffer_id, dst, (int32_t)n, (int32_t)off);
}

static int32_t cw_write(void* k, uint32_t buffer_id, uint32_t borrow_id, uint32_t off,
                        const void* src, uint32_t n) {
    (void)k;
    (void)borrow_id;
    return wasmos_xfer_buffer_write((int32_t)buffer_id, src, (int32_t)n, (int32_t)off);
}

static int32_t cw_notification_create(void* k) {
    (void)k;
    uint32_t ep = 0;
    int32_t rc = wasmos_ipc_notification_create(&ep);
    return rc < 0 ? rc : (int32_t)ep;
}

static int32_t cw_notify(void* k, uint32_t endpoint) {
    (void)k;
    return wasmos_ipc_notify((int32_t)endpoint);
}

static int32_t cw_take(void* k, uint32_t endpoint) {
    (void)k;
    return wasmos_ipc_notification_take((int32_t)endpoint);
}

static int32_t cw_grant(void* k, uint32_t bell, uint32_t grantee_ep) {
    (void)k;
    return wasmos_ipc_notify_grant((int32_t)bell, (int32_t)grantee_ep);
}

static int32_t cw_revoke(void* k, uint32_t bell, uint32_t context) {
    (void)k;
    return wasmos_ipc_notify_revoke((int32_t)bell, (int32_t)context);
}

static int32_t cw_peer_await(void* k, uint32_t waiter, uint32_t awaited) {
    (void)k;
    return wasmos_ipc_peer_await((int32_t)waiter, (int32_t)awaited);
}

static int32_t cw_endpoint_owner(void* k, uint32_t endpoint) {
    (void)k;
    return wasmos_ipc_endpoint_owner((int32_t)endpoint);
}

static uint32_t cw_ticks(void* k) {
    (void)k;
    return (uint32_t)wasmos_sched_ticks();
}

const wasmos_sys_chan_kops_t wasmos_sys_chan_kops_wasm = {
    cw_acquire,        cw_release,        cw_borrow,      cw_reborrow,
    cw_unborrow,       cw_lent_borrow,    cw_borrow_size, cw_map_borrowed,
    cw_unmap_borrowed, cw_read,           cw_write,       cw_notification_create,
    cw_notify,         cw_take,           cw_grant,       cw_revoke,
    cw_peer_await,     cw_endpoint_owner, cw_ticks,
};

int32_t wasmos_sys_chan_client_init(wasmos_sys_chan_client_t* cl, uint32_t hangup_endpoint) {
    return wasmos_sys_chan_client_init_ops(cl, &wasmos_sys_chan_kops_wasm, 0, hangup_endpoint);
}

int32_t wasmos_sys_chan_service_init(wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_limits_t* limits,
                                     const wasmos_sys_chan_service_ops_t* ops, void* user) {
    return wasmos_sys_chan_service_init_ops(svc, &wasmos_sys_chan_kops_wasm, 0, limits, ops, user);
}

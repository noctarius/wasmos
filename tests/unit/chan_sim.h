/* chan_sim.h - a simulated kernel for the completion-channel library's host
 * tests (test_libsys_chan.c, test_chan_zig.zig): transfer buffers, borrows
 * with upstreams and DMA pins, message and notification endpoints with
 * grants, peer awaits and offer watches, and the wasmos_sys_chan_kops_t
 * table over them. Each party is a kparty_t naming its context; one process
 * holds them all, so a test steps every party in turn. The semantics follow
 * the kernel's contracts (docs/architecture/12-dma-transfers.md for buffers, doc 09 for
 * notify grants, doc 33 for the offer), not its data structures. */

#ifndef WASMOS_TEST_CHAN_SIM_H
#define WASMOS_TEST_CHAN_SIM_H

#include <stdint.h>

#include "wasmos/chan.h"

#define SIM_BUFS 512
#define SIM_BORROWS 1024
#define SIM_EPS 64
#define SIM_INBOX 128
#define SIM_GRANTS 16
#define SIM_AWAITS 64
#define SIM_WATCHES 64
#define BUF_BASE 100u
#define BORROW_BASE 1000u
#define EP_BASE 10u

typedef struct {
    uint32_t owner;
    uint32_t size;
    uint8_t* mem;
    int live;
} sbuf_t;

typedef struct {
    uint32_t buffer;
    uint32_t lender;
    uint32_t borrower;
    uint32_t rights;
    uint32_t upstream;
    int live;
    int dma_mapped; /* unborrow refused with DMA_MAPPED while set */
    int mapped;
} sborrow_t;

typedef struct {
    uint32_t owner;
    int notif;
    int live;
    uint32_t count;    /* notification: raised since the last take */
    uint32_t notifies; /* notification: every raise, for the tests */
    uint32_t grants[SIM_GRANTS];
    int ngrants;
    wasmos_sys_chan_msg_t inbox[SIM_INBOX];
    int head, n;
} sep_t;

typedef struct {
    sbuf_t bufs[SIM_BUFS];
    int nbufs;
    sborrow_t borrows[SIM_BORROWS];
    int nborrows;
    sep_t eps[SIM_EPS];
    int neps;
    struct {
        uint32_t waiter, awaited, owner;
    } awaits[SIM_AWAITS];
    int nawaits;
    struct {
        uint32_t lender, dest;
    } watches[SIM_WATCHES];
    int nwatches;
    uint32_t ticks;
    uint32_t tick_reads; /* k_ticks calls */
    int fail_map;        /* the next map_borrowed fails */
    int fail_grant_full; /* the next grant fails WASMOS_FULL */
    int reuse_buffer_id; /* the next acquire reuses this released id */
    uint32_t unborrow_calls;
    uint32_t revoke_calls;
    /* Runs after every read through a borrow: the peer changing the bytes the
     * instant after the reader copied them. */
    void (*after_read)(uint32_t buffer, uint8_t* mem);
} sim_t;

typedef struct {
    sim_t* s;
    uint32_t ctx;
} kparty_t;

extern sim_t g_sim;
extern const wasmos_sys_chan_kops_t g_kops;

/* Free every buffer and forget everything: a fresh kernel. */
void sim_clear(void);
/* Pop the next message queued on endpoint `ep`: 1 with *out set, else 0. */
int sim_take_msg(sim_t* s, uint32_t ep, wasmos_sys_chan_msg_t* out);

sbuf_t* sim_buf(sim_t* s, uint32_t id);
sborrow_t* sim_borrow(sim_t* s, uint32_t id);
sep_t* sim_ep(sim_t* s, uint32_t id);
void sim_post(sim_t* s, uint32_t ep, wasmos_sys_chan_msg_t m);
void sim_borrow_end(sim_t* s, uint32_t id);
void sim_buf_release(sim_t* s, uint32_t id);
uint32_t sim_ep_create(sim_t* s, uint32_t owner, int notif);
void sim_kill(sim_t* s, uint32_t ctx);
int32_t k_acquire(void* k, uint32_t size, uint32_t* out_id, void** out_base, uint32_t* out_size);
void k_release(void* k, uint32_t id);
int32_t sim_new_borrow(sim_t* s, uint32_t buffer, uint32_t lender, uint32_t borrower,
                       uint32_t rights, uint32_t upstream);
int32_t k_borrow(void* k, uint32_t grantee_ep, uint32_t id, uint32_t flags);
int32_t k_reborrow(void* k, uint32_t upstream, uint32_t grantee_ep, uint32_t flags);
int32_t k_unborrow(void* k, uint32_t id);
int32_t k_lent_borrow(void* k, uint32_t id, uint32_t lender, uint32_t flags);
int32_t k_borrow_size(void* k, uint32_t borrow);
int32_t k_map(void* k, uint32_t id, uint32_t borrow, void** out_base);
void k_unmap(void* k, uint32_t borrow);
uint8_t* sim_access(kparty_t* p, uint32_t id, uint32_t borrow, uint32_t off, uint32_t n,
                    uint32_t right, int32_t* rc);
int32_t k_read(void* k, uint32_t id, uint32_t borrow, uint32_t off, void* dst, uint32_t n);
int32_t k_write(void* k, uint32_t id, uint32_t borrow, uint32_t off, const void* src, uint32_t n);
int32_t k_notification_create(void* k);
int sim_may_ring(sep_t* e, uint32_t ctx);
int32_t k_notify(void* k, uint32_t ep);
int32_t k_take(void* k, uint32_t ep);
int32_t k_grant(void* k, uint32_t bell, uint32_t grantee_ep);
int32_t k_revoke(void* k, uint32_t bell, uint32_t ctx);
int32_t k_peer_await(void* k, uint32_t waiter, uint32_t awaited);
int32_t k_endpoint_owner(void* k, uint32_t ep);
uint32_t k_ticks(void* k);

#endif /* WASMOS_TEST_CHAN_SIM_H */

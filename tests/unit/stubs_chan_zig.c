/* stubs_chan_zig.c - the C side of tests/unit/test_chan_zig.zig: one client
 * party over the simulated kernel of chan_sim.c, driving a channel to the
 * Zig-bound service under test, and the C layouts the binding's records must
 * match. The service party's kernel handle and the kernel-ops table are
 * handed to the Zig side, which runs the service core through
 * src/libc/zig/chan.zig. */

#include <stddef.h>
#include <string.h>

#include "chan_sim.h"

static kparty_t g_client_k;
static kparty_t g_service_k;
static uint32_t g_client_ep;
static uint32_t g_service_ep;
static wasmos_sys_chan_client_t g_client;
static wasmos_sys_chan_t g_chan;
static int32_t g_open_status;
static int g_open_done;

typedef struct {
    int calls;
    int32_t status;
    uint32_t reply0;
    uint32_t len;
    uint8_t data[256];
} zrec_t;

static zrec_t g_rec;

static void z_open_cb(void* user, int32_t status) {
    (void)user;
    g_open_done = 1;
    g_open_status = status;
}

static void z_rec_cb(void* user, wasmos_sys_chan_op_t* op) {
    zrec_t* r = user;
    r->calls++;
    r->status = op->status;
    r->reply0 = op->reply[0];
    r->len = op->result_length;
    if (op->result && op->result_length <= sizeof(r->data)) {
        memcpy(r->data, op->result, op->result_length);
    }
}

/* A fresh simulated kernel with the client (context 1) and the service
 * (context 2) and their message endpoints; the client core set up. */
int32_t chan_zig_setup(void) {
    sim_clear();
    memset(&g_rec, 0, sizeof(g_rec));
    g_open_done = 0;
    g_client_k.s = &g_sim;
    g_client_k.ctx = 1;
    g_service_k.s = &g_sim;
    g_service_k.ctx = 2;
    g_client_ep = sim_ep_create(&g_sim, 1, 0);
    g_service_ep = sim_ep_create(&g_sim, 2, 0);
    return wasmos_sys_chan_client_init_ops(&g_client, &g_kops, &g_client_k, g_client_ep);
}

const wasmos_sys_chan_kops_t* chan_zig_kops(void) {
    return &g_kops;
}

void* chan_zig_service_k(void) {
    return &g_service_k;
}

int32_t chan_zig_open(uint32_t protocol) {
    return wasmos_sys_chan_open_cb(&g_client, &g_chan, g_service_ep, protocol, 0, 0, z_open_cb, 0);
}

/* The open's status once it ended, else WASMOS_ERR_CHAN_PENDING. */
int32_t chan_zig_open_status(void) {
    return g_open_done ? g_open_status : WASMOS_ERR_CHAN_PENDING;
}

int32_t chan_zig_submit(uint32_t opcode, const void* payload, uint32_t length,
                        uint32_t result_max) {
    memset(&g_rec, 0, sizeof(g_rec));
    return wasmos_sys_chan_submit_cb(
        &g_chan, 0, opcode, payload, length, result_max, 0, 0, z_rec_cb, &g_rec);
}

/* How often the request's callback ran; its status, reply[0] and result. */
int chan_zig_result(int32_t* status, uint32_t* reply0, uint8_t* out, uint32_t cap, uint32_t* len) {
    *status = g_rec.status;
    *reply0 = g_rec.reply0;
    *len = g_rec.len;
    memcpy(out, g_rec.data, g_rec.len < cap ? g_rec.len : cap);
    return g_rec.calls;
}

/* The client's turn: its hangups, then its poll. */
void chan_zig_client_turn(void) {
    wasmos_sys_chan_msg_t m;
    while (sim_take_msg(&g_sim, g_client_ep, &m)) {
        (void)wasmos_sys_chan_client_on_message(&g_client, &m);
    }
    wasmos_sys_chan_client_poll(&g_client);
}

/* The next message queued for the service: 1 with *out set, else 0. */
int chan_zig_service_msg(wasmos_sys_chan_msg_t* out) {
    return sim_take_msg(&g_sim, g_service_ep, out);
}

/* C sizes and offsets the binding's records must match, in the order
 * test_chan_zig.zig reads them. */
void chan_zig_layout(uint32_t out[12]) {
    out[0] = (uint32_t)sizeof(wasmos_sys_chan_service_t);
    out[1] = (uint32_t)offsetof(wasmos_sys_chan_service_t, user);
    out[2] = (uint32_t)offsetof(wasmos_sys_chan_service_t, resume_owed);
    out[3] = (uint32_t)sizeof(wasmos_sys_chan_svc_chan_t);
    out[4] = (uint32_t)offsetof(wasmos_sys_chan_svc_chan_t, user);
    out[5] = (uint32_t)offsetof(wasmos_sys_chan_svc_chan_t, cq);
    out[6] = (uint32_t)sizeof(wasmos_sys_chan_req_t);
    out[7] = (uint32_t)offsetof(wasmos_sys_chan_req_t, chan);
    out[8] = (uint32_t)sizeof(wasmos_sys_chan_limits_t);
    out[9] = (uint32_t)sizeof(wasmos_sys_chan_service_ops_t);
    out[10] = (uint32_t)sizeof(wasmos_sys_chan_result_target_t);
    out[11] = (uint32_t)sizeof(wasmos_sys_chan_msg_t);
}

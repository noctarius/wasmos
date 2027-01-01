/* test_net_stack_class.c -- host tests for net-stack's class requests to PM
 * (src/services/net_stack/net_stack_class.c; contract in net_stack_class.h):
 * the request's arguments and buffer, its hold of the buffer from the send to
 * the reply, and a send that fails.
 *
 * The native event loop is the real source; the driver API is a fake that
 * records sends and counts the transfer buffers the process holds.
 *
 * Regression: #1336 -- a refused SUBSCRIBE_CLASS or LOOKUP_CLASS kept its
 * buffer with nothing pending, and net-stack never sent it again. */
#include <stdio.h>
#include <string.h>

#include "net_stack_class.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

#define PM_EP 3u
#define CONTROL_EP 5u
#define SUBSCRIBER_EP 7u

/* --------------------------------------------------------- the fake API */

static nd_ipc_message_t g_sent[8];
static int g_nsent;
/* What the next ipc_send returns: 0, or the code a refusal carries. */
static int g_send_result;

/* The transfer buffers the process holds, by id (1..4); 0 is free. */
static uint8_t g_buf_mem[4][64];
static int g_buf_held[4];
static int g_acquires;
static int g_fail_acquire;

static int fake_send(uint32_t sender, uint32_t ep, const nd_ipc_message_t* m) {
    (void)sender;
    if (g_send_result != 0) {
        return g_send_result;
    }
    if (g_nsent < 8) {
        g_sent[g_nsent] = *m;
        g_sent[g_nsent].destination = ep;
    }
    g_nsent++;
    return 0;
}

static void* fake_acquire(uint32_t kind, uint32_t size, uint32_t* out_id) {
    (void)kind;
    if (g_fail_acquire || size > sizeof(g_buf_mem[0])) {
        return NULL;
    }
    for (uint32_t i = 0; i < 4u; ++i) {
        if (!g_buf_held[i]) {
            g_buf_held[i] = 1;
            g_acquires++;
            *out_id = i + 1u;
            memset(g_buf_mem[i], 0xA5, sizeof(g_buf_mem[i]));
            return g_buf_mem[i];
        }
    }
    return NULL;
}

static int fake_release(uint32_t id) {
    if (id == 0u || id > 4u || !g_buf_held[id - 1u]) {
        return WASMOS_NOENT;
    }
    g_buf_held[id - 1u] = 0;
    return 0;
}

static uint32_t fake_pid(void) {
    return 9u;
}

static int held_buffers(void) {
    return g_buf_held[0] + g_buf_held[1] + g_buf_held[2] + g_buf_held[3];
}

static wasmos_driver_api_t g_api;
static wasmos_sys_native_event_loop_t g_loop;
static int g_replies;

static void on_reply(void* user, const nd_ipc_message_t* reply) {
    (void)user;
    (void)reply;
    g_replies++;
}

static void setup(void) {
    memset(&g_api, 0, sizeof(g_api));
    g_api.ipc_send = fake_send;
    g_api.xfer_buffer_acquire = fake_acquire;
    g_api.xfer_buffer_release = fake_release;
    g_api.sched_current_pid = fake_pid;
    memset(g_buf_held, 0, sizeof(g_buf_held));
    g_nsent = 0;
    g_send_result = 0;
    g_acquires = 0;
    g_fail_acquire = 0;
    g_replies = 0;
    wasmos_sys_native_event_loop_init(&g_loop, &g_api, CONTROL_EP, 1u);
}

/* ---------------------------------------------------------------- cases */

/* A subscription carries the subscriber in arg0 and the buffer in arg1, a
 * lookup the buffer in arg0 and one entry in arg1 (abi/opcodes.yaml); the
 * buffer holds the class name and stays held until the reply. */
static void test_send_carries_the_name_in_a_held_buffer(void) {
    net_stack_class_req_t sub;
    net_stack_class_req_t look;
    setup();
    memset(&sub, 0, sizeof(sub));
    memset(&look, 0, sizeof(look));
    CHECK(net_stack_class_send(&sub,
                               &g_api,
                               &g_loop,
                               PM_EP,
                               CONTROL_EP,
                               SVC_IPC_SUBSCRIBE_CLASS_REQ,
                               SUBSCRIBER_EP,
                               "net.ifc",
                               on_reply) == 0,
          "the subscription is sent");
    CHECK(sub.pending && sub.buffer_id != 0u, "it is pending and holds its buffer");
    CHECK(g_nsent == 1 && g_sent[0].type == SVC_IPC_SUBSCRIBE_CLASS_REQ &&
              g_sent[0].destination == PM_EP && g_sent[0].source == CONTROL_EP &&
              g_sent[0].arg0 == SUBSCRIBER_EP && g_sent[0].arg1 == sub.buffer_id,
          "SUBSCRIBE_CLASS arg0=subscriber arg1=buffer");
    CHECK(strcmp((const char*)sub.buffer, "net.ifc") == 0, "the buffer holds the class name");
    CHECK(net_stack_class_send(&look,
                               &g_api,
                               &g_loop,
                               PM_EP,
                               CONTROL_EP,
                               SVC_IPC_LOOKUP_CLASS_REQ,
                               0u,
                               "net.ifc",
                               on_reply) == 0,
          "the lookup is sent");
    CHECK(g_nsent == 2 && g_sent[1].type == SVC_IPC_LOOKUP_CLASS_REQ &&
              g_sent[1].arg0 == look.buffer_id && g_sent[1].arg1 == 1u,
          "LOOKUP_CLASS arg0=buffer arg1=one entry");
    CHECK(net_stack_class_send(&look,
                               &g_api,
                               &g_loop,
                               PM_EP,
                               CONTROL_EP,
                               SVC_IPC_LOOKUP_CLASS_REQ,
                               0u,
                               "net.ifc",
                               on_reply) == WASMOS_AGAIN,
          "a second send while one is pending is refused");
    CHECK(held_buffers() == 2, "each pending request holds one buffer");
    net_stack_class_done(&sub, &g_api);
    net_stack_class_done(&look, &g_api);
    CHECK(!sub.pending && sub.buffer_id == 0u && !look.pending && look.buffer_id == 0u,
          "done: nothing pending, nothing held");
    CHECK(held_buffers() == 0, "both buffers are released");
}

/* A send PM's endpoint refuses leaves nothing held and nothing pending, and
 * the next send goes out. Regression: #1336. */
static void test_refused_send_holds_nothing_and_is_sent_again(void) {
    static const uint32_t opcodes[2] = {SVC_IPC_SUBSCRIBE_CLASS_REQ, SVC_IPC_LOOKUP_CLASS_REQ};
    for (int i = 0; i < 2; ++i) {
        net_stack_class_req_t req;
        setup();
        memset(&req, 0, sizeof(req));
        g_send_result = WASMOS_FULL;
        CHECK(net_stack_class_send(&req,
                                   &g_api,
                                   &g_loop,
                                   PM_EP,
                                   CONTROL_EP,
                                   opcodes[i],
                                   SUBSCRIBER_EP,
                                   "net.ifc",
                                   on_reply) != 0,
              "the refused send reports a code");
        CHECK(!req.pending, "nothing is pending");
        CHECK(req.buffer_id == 0u && req.buffer == NULL, "no buffer is held");
        CHECK(held_buffers() == 0, "the buffer is released");
        g_send_result = 0;
        CHECK(net_stack_class_send(&req,
                                   &g_api,
                                   &g_loop,
                                   PM_EP,
                                   CONTROL_EP,
                                   opcodes[i],
                                   SUBSCRIBER_EP,
                                   "net.ifc",
                                   on_reply) == 0,
              "the next send goes out");
        CHECK(req.pending && g_nsent == 1 && held_buffers() == 1, "and holds one buffer");
    }
}

/* A buffer that cannot be acquired sends nothing and holds nothing; a class
 * name longer than WASMOS_SVC_CLASS_MAX is refused. */
static void test_no_buffer_or_bad_name_sends_nothing(void) {
    net_stack_class_req_t req;
    setup();
    memset(&req, 0, sizeof(req));
    g_fail_acquire = 1;
    CHECK(net_stack_class_send(&req,
                               &g_api,
                               &g_loop,
                               PM_EP,
                               CONTROL_EP,
                               SVC_IPC_LOOKUP_CLASS_REQ,
                               0u,
                               "hrng",
                               on_reply) == WASMOS_NOMEM,
          "no buffer: WASMOS_NOMEM");
    CHECK(!req.pending && req.buffer_id == 0u && g_nsent == 0, "nothing sent or held");
    g_fail_acquire = 0;
    CHECK(net_stack_class_send(&req,
                               &g_api,
                               &g_loop,
                               PM_EP,
                               CONTROL_EP,
                               SVC_IPC_LOOKUP_CLASS_REQ,
                               0u,
                               "a-class-name-too-long",
                               on_reply) == WASMOS_INVAL,
          "an overlong name: WASMOS_INVAL");
    CHECK(g_acquires == 0 && g_nsent == 0, "nothing acquired or sent");
}

int main(void) {
    printf("test_net_stack_class\n");
    test_send_carries_the_name_in_a_held_buffer();
    test_refused_send_holds_nothing_and_is_sent_again();
    test_no_buffer_or_bad_name_sends_nothing();
    printf("  %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}

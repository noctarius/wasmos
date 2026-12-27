/* test_pm_fs_send_gate.c -- the process manager's send gate in front of its
 * fs-manager reply endpoints (pm_fs_send_gate.h;
 * docs/architecture/33-completion-ports.md, "The Process Manager").
 *
 * Regression: #1138 -- the process manager sent its path-read steps with
 * ipc_send_from, so a full fs-manager queue refused a step and failed the spawn
 * by path. Its requests are now owed sends, which no queue refuses, and this
 * gate bounds them to the answers each reply endpoint can hold. The path jobs
 * are not built on the host; these cases drive the gate through the same
 * sends, answers, hangups and give-ups.
 *
 * ipc_kernel_send_owed and ipc_send_from are stubbed here: each records the
 * message it was handed and answers what the case sets. container_alloc is
 * defined here too, so a case can refuse the FIFO's allocation.
 *
 * The cases report through assert(); main() prints "ok" only if all ran. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "container_alloc.h"
#include "ipc.h"
#include "pm_fs_send_gate.h"
#include "wasmos_opcodes.h"
#include "wasmos_status.h"

#define FS_EP 7u
#define FS_CTX 70u
#define OTHER_FS_EP 9u
#define OTHER_FS_CTX 90u
#define PM_CTX 3u
#define REPLY_EP 20u
#define CTRL_EP 21u

/* ---- stubs ---------------------------------------------------------------- */

static int g_alloc_fail;

void* container_alloc(size_t size) {
    return g_alloc_fail ? 0 : malloc(size);
}

void container_free(void* ptr) {
    free(ptr);
}

/* What the gate sent, by which call, and what the next send answers. */
static uint32_t g_owed_sends;
static uint32_t g_plain_sends;
static uint32_t g_last_destination;
static uint32_t g_last_sender;
static ipc_message_t g_last_msg;
static int g_send_rc;

int ipc_kernel_send_owed(uint32_t destination, const ipc_message_t* message) {
    if (g_send_rc != IPC_OK) {
        return g_send_rc;
    }
    g_owed_sends++;
    g_last_destination = destination;
    g_last_msg = *message;
    return IPC_OK;
}

int ipc_send_from(uint32_t sender_context_id, uint32_t endpoint, const ipc_message_t* message) {
    if (g_send_rc != IPC_OK) {
        return g_send_rc;
    }
    g_plain_sends++;
    g_last_sender = sender_context_id;
    g_last_destination = endpoint;
    g_last_msg = *message;
    return IPC_OK;
}

static void reset_stubs(void) {
    g_alloc_fail = 0;
    g_owed_sends = 0;
    g_plain_sends = 0;
    g_last_destination = 0;
    g_last_sender = 0;
    memset(&g_last_msg, 0, sizeof(g_last_msg));
    g_send_rc = IPC_OK;
}

/* ---- fixtures ------------------------------------------------------------- */

static uint32_t g_next_id = 1000u;

static ipc_message_t request_of(uint32_t source, uint32_t type) {
    ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.source = source;
    m.destination = FS_EP;
    m.request_id = g_next_id++;
    return m;
}

static ipc_message_t answer_to(uint32_t request_id) {
    ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = FS_IPC_RESP;
    m.source = FS_EP;
    m.destination = REPLY_EP;
    m.request_id = request_id;
    return m;
}

static ipc_message_t hangup_of(uint32_t context, uint32_t request_id) {
    ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = WASMOS_IPC_HANGUP;
    m.source = IPC_ENDPOINT_NONE;
    m.destination = REPLY_EP;
    m.request_id = request_id;
    m.arg0 = FS_EP;
    m.arg1 = context;
    return m;
}

static void gate_open(pm_fs_send_gate_t* gate) {
    reset_stubs();
    assert(pm_fs_send_gate_init(gate) == 0);
    pm_fs_send_gate_peer(gate, FS_EP, FS_CTX);
}

/* Holds every place with a sent request; ids[i] is the i-th request's id. */
static void fill(pm_fs_send_gate_t* gate, uint32_t* ids) {
    static int s_tag;
    for (uint32_t i = 0; i < PM_FS_SEND_GATE_PLACES; ++i) {
        ipc_message_t m = request_of(REPLY_EP, FS_IPC_READ_REQ);
        assert(pm_fs_send_gate_request(gate, &s_tag, FS_EP, &m) == 0);
        ids[i] = m.request_id;
    }
    assert(pm_fs_send_gate_held(gate) == PM_FS_SEND_GATE_PLACES);
}

/* ---- cases ---------------------------------------------------------------- */

/* At most IPC_QUEUE_DEPTH requests are outstanding per reply endpoint: each is
 * sent as an owed message until every place is held, and the next is not sent
 * but waits. */
static void test_at_most_queue_depth_requests_are_outstanding(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    int waiter = 0;
    gate_open(&gate);

    fill(&gate, ids);
    assert(PM_FS_SEND_GATE_PLACES == IPC_QUEUE_DEPTH);
    assert(g_owed_sends == PM_FS_SEND_GATE_PLACES && g_plain_sends == 0u);
    assert(g_last_destination == FS_EP && g_last_msg.request_id == ids[PM_FS_SEND_GATE_PLACES - 1]);

    ipc_message_t next = request_of(REPLY_EP, FS_IPC_READ_REQ);
    assert(pm_fs_send_gate_request(&gate, &waiter, FS_EP, &next) == PM_FS_SEND_GATE_WAITING);
    assert(g_owed_sends == PM_FS_SEND_GATE_PLACES);
    assert(pm_fs_send_gate_waiting(&gate) == 1u);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    assert(pm_fs_send_gate_next(&gate) == 0);
    /* Asking again keeps the one entry. */
    assert(pm_fs_send_gate_request(&gate, &waiter, FS_EP, &next) == PM_FS_SEND_GATE_WAITING);
    assert(pm_fs_send_gate_waiting(&gate) == 1u);
    pm_fs_send_gate_destroy(&gate);
}

/* Waiters are released first in, first out, one per place an answer frees, and
 * a released waiter's request goes out in the place kept for it. */
static void test_waiters_are_released_in_order_by_answers(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    int a = 0, b = 0, c = 0;
    gate_open(&gate);
    fill(&gate, ids);

    ipc_message_t m = request_of(REPLY_EP, FS_IPC_STAT_REQ);
    assert(pm_fs_send_gate_request(&gate, &a, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    assert(pm_fs_send_gate_request(&gate, &b, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    assert(pm_fs_send_gate_request(&gate, &c, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);

    ipc_message_t ans = answer_to(ids[5]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_next(&gate) == &a);
    /* Its place is kept: nobody else is released, and a newcomer waits. */
    assert(pm_fs_send_gate_next(&gate) == 0);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    int d = 0;
    ipc_message_t late = request_of(REPLY_EP, FS_IPC_OPEN_REQ);
    assert(pm_fs_send_gate_request(&gate, &d, FS_EP, &late) == PM_FS_SEND_GATE_WAITING);
    uint32_t before = g_owed_sends;
    ipc_message_t sent = request_of(REPLY_EP, FS_IPC_OPEN_REQ);
    assert(pm_fs_send_gate_send_released(&gate, FS_EP, &sent) == 0);
    assert(g_owed_sends == before + 1u && g_last_msg.request_id == sent.request_id);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    /* No place was kept for a second send. */
    assert(pm_fs_send_gate_send_released(&gate, FS_EP, &sent) == WASMOS_FULL);
    assert(g_owed_sends == before + 1u);

    ans = answer_to(ids[0]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_next(&gate) == &b);
    ipc_message_t sent_b = request_of(REPLY_EP, FS_IPC_STAT_REQ);
    assert(pm_fs_send_gate_send_released(&gate, FS_EP, &sent_b) == 0);
    ans = answer_to(sent.request_id);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_next(&gate) == &c);
    pm_fs_send_gate_leave(&gate, &c); /* already released: no effect */
    assert(pm_fs_send_gate_waiting(&gate) == 1u);
    pm_fs_send_gate_destroy(&gate);
}

/* A released waiter whose send is refused gives its place back, so the next
 * waiter is released into it. */
static void test_a_refused_released_send_frees_its_place(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    int a = 0, b = 0;
    gate_open(&gate);
    fill(&gate, ids);

    ipc_message_t m = request_of(REPLY_EP, FS_IPC_STAT_REQ);
    assert(pm_fs_send_gate_request(&gate, &a, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    assert(pm_fs_send_gate_request(&gate, &b, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    ipc_message_t ans = answer_to(ids[1]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_next(&gate) == &a);
    g_send_rc = IPC_ERR_NOENT;
    assert(pm_fs_send_gate_send_released(&gate, FS_EP, &m) == IPC_ERR_NOENT);
    g_send_rc = IPC_OK;
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES - 1u);
    assert(pm_fs_send_gate_next(&gate) == &b);
    pm_fs_send_gate_destroy(&gate);
}

/* A late answer -- one arriving after its job's step deadline failed the job --
 * still frees its place and releases the next waiter. The deadline itself
 * frees nothing. */
static void test_a_late_answer_releases_the_next_waiter(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    int timed_out = 0, waiter = 0;
    gate_open(&gate);
    fill(&gate, ids);

    ipc_message_t m = request_of(REPLY_EP, FS_IPC_READ_REQ);
    assert(pm_fs_send_gate_request(&gate, &waiter, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    /* The job whose request was ids[3] reaches its deadline and is failed: it
     * does not wait in the FIFO, so leaving it frees nothing. */
    pm_fs_send_gate_leave(&gate, &timed_out);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    assert(pm_fs_send_gate_next(&gate) == 0);

    ipc_message_t ans = answer_to(ids[3]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_next(&gate) == &waiter);
    pm_fs_send_gate_destroy(&gate);
}

/* Only an answer matching an outstanding request id frees a place: a message
 * matching nothing, and a second answer under an id already counted, free
 * nothing. */
static void test_an_unmatched_message_frees_nothing(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    gate_open(&gate);
    fill(&gate, ids);

    ipc_message_t stray = answer_to(1u);
    assert(pm_fs_send_gate_received(&gate, &stray) == 0u);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);

    ipc_message_t ans = answer_to(ids[7]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_received(&gate, &ans) == 0u);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES - 1u);
    pm_fs_send_gate_destroy(&gate);
}

/* An answer is fs-manager's only when it comes from the gate's peer
 * endpoint: any context can send to the process manager's reply and control
 * endpoints, and the request ids are sequential, so a stranger's message
 * naming an outstanding id frees nothing -- else the gate would undercount
 * and let more than the queue's depth be in flight at fs-manager. */
static void test_a_strangers_answer_frees_nothing(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    gate_open(&gate);
    fill(&gate, ids);

    ipc_message_t forged = answer_to(ids[3]);
    forged.source = 55u;
    assert(pm_fs_send_gate_received(&gate, &forged) == 0u);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    forged.source = OTHER_FS_EP;
    assert(pm_fs_send_gate_received(&gate, &forged) == 0u);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    ipc_message_t ans = answer_to(ids[3]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES - 1u);
    pm_fs_send_gate_destroy(&gate);
}

/* A hangup frees nothing by itself, even one carrying an outstanding request's
 * id: only the end of the gate's own fs-manager does, and then every place. */
static void test_a_hangup_frees_nothing(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    gate_open(&gate);
    fill(&gate, ids);

    ipc_message_t h = hangup_of(OTHER_FS_CTX, ids[2]);
    assert(pm_fs_send_gate_received(&gate, &h) == 0u);
    h = hangup_of(0u, ids[2]);
    assert(pm_fs_send_gate_received(&gate, &h) == 0u);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    pm_fs_send_gate_destroy(&gate);
}

/* A job dropped while it waits holds no place and leaves the FIFO: the next
 * free place goes to the waiter behind it. A job dropped after its request was
 * sent frees nothing: the request is still outstanding at fs-manager. */
static void test_a_dropped_job_frees_no_place_and_leaves_the_fifo(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    int dropped = 0, behind = 0, sent_job = 0;
    gate_open(&gate);
    fill(&gate, ids);
    (void)sent_job;

    ipc_message_t m = request_of(REPLY_EP, FS_IPC_STAT_REQ);
    assert(pm_fs_send_gate_request(&gate, &dropped, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    assert(pm_fs_send_gate_request(&gate, &behind, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    pm_fs_send_gate_leave(&gate, &dropped);
    assert(pm_fs_send_gate_waiting(&gate) == 1u);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    assert(pm_fs_send_gate_next(&gate) == 0);
    pm_fs_send_gate_leave(&gate, &sent_job);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);

    ipc_message_t ans = answer_to(ids[9]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_next(&gate) == &behind);
    assert(pm_fs_send_gate_next(&gate) == 0);
    pm_fs_send_gate_destroy(&gate);
}

/* fs_reply_endpoint and fs_ctrl_endpoint count separately: a full reply gate
 * leaves the control gate's places free, and an answer on one frees nothing on
 * the other. */
static void test_the_control_endpoint_counts_separately(void) {
    pm_fs_send_gate_t reply_gate;
    pm_fs_send_gate_t ctrl_gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    gate_open(&reply_gate);
    assert(pm_fs_send_gate_init(&ctrl_gate) == 0);
    pm_fs_send_gate_peer(&ctrl_gate, FS_EP, FS_CTX);
    fill(&reply_gate, ids);

    ipc_message_t cwd = request_of(CTRL_EP, FSMGR_IPC_CLONE_CWD_REQ);
    assert(pm_fs_send_gate_try_plain(&ctrl_gate, PM_CTX, FS_EP, &cwd) == 0);
    assert(pm_fs_send_gate_held(&ctrl_gate) == 1u);
    ipc_message_t wrong = answer_to(cwd.request_id);
    assert(pm_fs_send_gate_received(&reply_gate, &wrong) == 0u);
    assert(pm_fs_send_gate_held(&reply_gate) == PM_FS_SEND_GATE_PLACES);
    assert(pm_fs_send_gate_received(&ctrl_gate, &wrong) == 1u);
    assert(pm_fs_send_gate_held(&ctrl_gate) == 0u);
    ipc_message_t ans = answer_to(ids[0]);
    assert(pm_fs_send_gate_received(&ctrl_gate, &ans) == 0u);
    pm_fs_send_gate_destroy(&reply_gate);
    pm_fs_send_gate_destroy(&ctrl_gate);
}

/* fs-manager's end frees every place, whether its hangup arrives or its
 * endpoint changes: no answer can come then. The waiters are released into
 * the freed places, in order. */
static void test_fs_managers_end_releases_every_place(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    int a = 0, b = 0;
    gate_open(&gate);
    fill(&gate, ids);
    ipc_message_t m = request_of(REPLY_EP, FS_IPC_STAT_REQ);
    assert(pm_fs_send_gate_request(&gate, &a, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    assert(pm_fs_send_gate_request(&gate, &b, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);

    ipc_message_t h = hangup_of(FS_CTX, 0u);
    assert(pm_fs_send_gate_received(&gate, &h) == PM_FS_SEND_GATE_PLACES);
    assert(pm_fs_send_gate_held(&gate) == 0u);
    assert(pm_fs_send_gate_next(&gate) == &a);
    assert(pm_fs_send_gate_next(&gate) == &b);
    assert(pm_fs_send_gate_held(&gate) == 2u);
    /* A late answer of the ended fs-manager matches nothing any more. */
    ipc_message_t ans = answer_to(ids[4]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 0u);
    pm_fs_send_gate_destroy(&gate);

    /* The endpoint changes: a new fs-manager registered. */
    gate_open(&gate);
    fill(&gate, ids);
    pm_fs_send_gate_peer(&gate, FS_EP, FS_CTX); /* the same peer frees nothing */
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    pm_fs_send_gate_peer(&gate, OTHER_FS_EP, OTHER_FS_CTX);
    assert(pm_fs_send_gate_held(&gate) == 0u);
    /* The old fs-manager's hangup, arriving later, frees nothing of the new. */
    m = request_of(REPLY_EP, FS_IPC_STAT_REQ);
    assert(pm_fs_send_gate_request(&gate, &a, OTHER_FS_EP, &m) == 0);
    h = hangup_of(FS_CTX, 0u);
    assert(pm_fs_send_gate_received(&gate, &h) == 0u);
    assert(pm_fs_send_gate_held(&gate) == 1u);
    pm_fs_send_gate_destroy(&gate);

    /* The endpoint's owner is gone: the same id with no owner. */
    gate_open(&gate);
    fill(&gate, ids);
    pm_fs_send_gate_peer(&gate, FS_EP, 0u);
    assert(pm_fs_send_gate_held(&gate) == 0u);
    pm_fs_send_gate_destroy(&gate);
}

/* FSMGR_IPC_CLONE_CWD_REQ is a plain send made only while fs_ctrl_endpoint has
 * a free place, holding one. At the bound it is dropped -- the child starts at
 * the root -- and never queued, so it can never arrive after the child runs. */
static void test_clone_cwd_is_sent_at_once_or_dropped(void) {
    pm_fs_send_gate_t ctrl;
    gate_open(&ctrl);

    for (uint32_t i = 0; i < PM_FS_SEND_GATE_PLACES; ++i) {
        ipc_message_t cwd = request_of(CTRL_EP, FSMGR_IPC_CLONE_CWD_REQ);
        assert(pm_fs_send_gate_try_plain(&ctrl, PM_CTX, FS_EP, &cwd) == 0);
        assert(g_last_sender == PM_CTX && g_last_destination == FS_EP);
        assert(g_last_msg.request_id == cwd.request_id);
    }
    assert(g_plain_sends == PM_FS_SEND_GATE_PLACES && g_owed_sends == 0u);
    assert(pm_fs_send_gate_held(&ctrl) == PM_FS_SEND_GATE_PLACES);

    ipc_message_t dropped = request_of(CTRL_EP, FSMGR_IPC_CLONE_CWD_REQ);
    assert(pm_fs_send_gate_try_plain(&ctrl, PM_CTX, FS_EP, &dropped) == WASMOS_FULL);
    assert(g_plain_sends == PM_FS_SEND_GATE_PLACES);
    assert(pm_fs_send_gate_waiting(&ctrl) == 0u);
    /* A freed place later sends nothing on its behalf. */
    ipc_message_t ans = answer_to(dropped.request_id - 1u);
    assert(pm_fs_send_gate_received(&ctrl, &ans) == 1u);
    assert(pm_fs_send_gate_next(&ctrl) == 0);
    assert(g_plain_sends == PM_FS_SEND_GATE_PLACES);

    /* A refused send holds no place. */
    g_send_rc = IPC_ERR_FULL;
    assert(pm_fs_send_gate_try_plain(&ctrl, PM_CTX, FS_EP, &dropped) == IPC_ERR_FULL);
    g_send_rc = IPC_OK;
    assert(pm_fs_send_gate_held(&ctrl) == PM_FS_SEND_GATE_PLACES - 1u);
    pm_fs_send_gate_destroy(&ctrl);
}

/* A send that goes at once or not at all (an orphan's CLOSE) does not pass the
 * waiters: with senders waiting it is refused although a place is free, and
 * the place goes to the oldest waiter. */
static void test_an_immediate_send_never_passes_the_waiters(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    int waiter = 0;
    gate_open(&gate);
    fill(&gate, ids);
    ipc_message_t m = request_of(REPLY_EP, FS_IPC_STAT_REQ);
    assert(pm_fs_send_gate_request(&gate, &waiter, FS_EP, &m) == PM_FS_SEND_GATE_WAITING);
    ipc_message_t ans = answer_to(ids[11]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);

    uint32_t before = g_owed_sends;
    ipc_message_t close = request_of(REPLY_EP, FS_IPC_CLOSE_REQ);
    assert(pm_fs_send_gate_try_owed(&gate, FS_EP, &close) == WASMOS_FULL);
    assert(g_owed_sends == before);
    assert(pm_fs_send_gate_next(&gate) == &waiter);
    assert(pm_fs_send_gate_send_released(&gate, FS_EP, &m) == 0);

    /* With nobody waiting and a place free, it goes out owed and holds it. */
    ans = answer_to(ids[12]);
    assert(pm_fs_send_gate_received(&gate, &ans) == 1u);
    assert(pm_fs_send_gate_try_owed(&gate, FS_EP, &close) == 0);
    assert(g_owed_sends == before + 2u && g_last_msg.request_id == close.request_id);
    assert(pm_fs_send_gate_held(&gate) == PM_FS_SEND_GATE_PLACES);
    pm_fs_send_gate_destroy(&gate);
}

/* A request the owed send refuses (fs-manager gone, no memory for the record)
 * holds no place and is not queued; a FIFO entry that cannot be allocated is
 * WASMOS_NOMEM and sends nothing. */
static void test_refusals_hold_nothing(void) {
    pm_fs_send_gate_t gate;
    uint32_t ids[PM_FS_SEND_GATE_PLACES];
    int waiter = 0;
    gate_open(&gate);

    ipc_message_t m = request_of(REPLY_EP, FS_IPC_STAT_REQ);
    g_send_rc = WASMOS_NOMEM;
    assert(pm_fs_send_gate_request(&gate, &waiter, FS_EP, &m) == WASMOS_NOMEM);
    g_send_rc = IPC_ERR_NOENT;
    assert(pm_fs_send_gate_request(&gate, &waiter, FS_EP, &m) == IPC_ERR_NOENT);
    g_send_rc = IPC_OK;
    assert(pm_fs_send_gate_held(&gate) == 0u && pm_fs_send_gate_waiting(&gate) == 0u);

    fill(&gate, ids);
    g_alloc_fail = 1;
    assert(pm_fs_send_gate_request(&gate, &waiter, FS_EP, &m) == WASMOS_NOMEM);
    g_alloc_fail = 0;
    assert(pm_fs_send_gate_waiting(&gate) == 0u);
    assert(g_owed_sends == PM_FS_SEND_GATE_PLACES);
    pm_fs_send_gate_destroy(&gate);
}

int main(void) {
    test_at_most_queue_depth_requests_are_outstanding();
    test_waiters_are_released_in_order_by_answers();
    test_a_refused_released_send_frees_its_place();
    test_a_late_answer_releases_the_next_waiter();
    test_an_unmatched_message_frees_nothing();
    test_a_strangers_answer_frees_nothing();
    test_a_hangup_frees_nothing();
    test_a_dropped_job_frees_no_place_and_leaves_the_fifo();
    test_the_control_endpoint_counts_separately();
    test_fs_managers_end_releases_every_place();
    test_clone_cwd_is_sent_at_once_or_dropped();
    test_an_immediate_send_never_passes_the_waiters();
    test_refusals_hold_nothing();
    printf("test_pm_fs_send_gate: ok\n");
    return 0;
}

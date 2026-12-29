/* Host unit test for the app registry's waiters and progress notices
 * (src/services/appreg/appreg_waiters.c; APPREG_IPC_PROGRESS in
 * abi/opcodes.yaml, docs/architecture/23-cli-and-user-space.md, "App
 * Registry").
 *
 * Every send is recorded. The cases pin the step count (scan answers counted
 * from the pass's start, then packages verified), the pace (at most one notice
 * per APPREG_PROGRESS_TICKS, none while nothing moved), who is told (the
 * requests of the running pass and those queued for the next, each with its own
 * request id), and that a new pass starts the count and the pace over. */
#include "wasmos/ipc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "appreg_waiters.h"
#include "wasmos_driver_abi.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

#define REGISTRY_EP 77

static wasmos_ipc_message_t g_sent[32];
static int g_sent_count;
static int32_t g_send_result;

int32_t wasmos_ipc_send(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                        int32_t a0, int32_t a1, int32_t a2, int32_t a3) {
    if (g_send_result != 0)
        return g_send_result;
    if (g_sent_count < 32) {
        wasmos_ipc_message_t* m = &g_sent[g_sent_count++];
        memset(m, 0, sizeof(*m));
        m->destination = destination;
        m->source = source;
        m->type = type;
        m->request_id = request_id;
        m->arg0 = a0;
        m->arg1 = a1;
        m->arg2 = a2;
        m->arg3 = a3;
    }
    return 0;
}

static appreg_waiters_t g_this, g_next;

static void reset(void) {
    free(g_this.items);
    free(g_next.items);
    memset(&g_this, 0, sizeof(g_this));
    memset(&g_next, 0, sizeof(g_next));
    g_sent_count = 0;
    g_send_result = 0;
}

/* The notice sent to `endpoint`, or NULL. */
static const wasmos_ipc_message_t* sent_to(int32_t endpoint) {
    for (int i = 0; i < g_sent_count; ++i)
        if (g_sent[i].destination == endpoint)
            return &g_sent[i];
    return NULL;
}

static void test_steps_count_from_the_pass_start(void) {
    appreg_progress_t p;
    appreg_progress_start(&p, 500, 1000);
    expect(appreg_progress_steps(&p, 500) == 0, "a new pass has taken no steps");
    expect(appreg_progress_steps(&p, 530) == 30, "its scan's answers count from its start");
    appreg_progress_verified(&p);
    appreg_progress_verified(&p);
    expect(appreg_progress_steps(&p, 530) == 32, "then each package verified");
    appreg_progress_start(&p, 530, 2000);
    expect(appreg_progress_steps(&p, 530) == 0, "the next pass starts over");
}

static void test_a_notice_goes_at_most_once_per_period_and_only_on_progress(void) {
    reset();
    appreg_progress_t p;
    expect(appreg_waiters_add(&g_this, 10, 5, 0, 0) == WASMOS_ERR_NONE, "a waiter is added");
    appreg_progress_start(&p, 0, 1000);
    expect(appreg_progress_tick(
               &p, 9, 1000 + APPREG_PROGRESS_TICKS - 1, REGISTRY_EP, &g_this, &g_next) == 0,
           "nothing before a period has passed");
    expect(appreg_progress_tick(
               &p, 9, 1000 + APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next) == 1,
           "one notice once it has");
    const wasmos_ipc_message_t* m = sent_to(10);
    expect(m && m->type == APPREG_IPC_PROGRESS && m->source == REGISTRY_EP && m->request_id == 0 &&
               m->arg0 == 5 && m->arg1 == 9,
           "PROGRESS, request id 0, the waiter's request id and the steps");
    expect(appreg_progress_tick(
               &p, 9, 1000 + 3 * APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next) == 0,
           "nothing while the pass has not moved");
    expect(appreg_progress_tick(
               &p, 12, 1000 + 3 * APPREG_PROGRESS_TICKS + 1, REGISTRY_EP, &g_this, &g_next) == 1,
           "the next once it has moved and a period passed since the last notice");
    reset();
}

/* A REFRESH that came while a pass ran is answered by the next pass, which
 * waits for the running one: its requester is told the running pass moves,
 * or it would time out behind a long pass. */
static void test_a_request_queued_for_the_next_pass_is_told(void) {
    reset();
    appreg_progress_t p;
    (void)appreg_waiters_add(&g_next, 20, 8, 0, 0);
    appreg_progress_start(&p, 0, 1000);
    expect(appreg_progress_tick(
               &p, 4, 1000 + APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next) == 1,
           "the queued request is told while no request waits on the running pass");
    const wasmos_ipc_message_t* m = sent_to(20);
    expect(m && m->type == APPREG_IPC_PROGRESS && m->arg0 == 8 && m->arg1 == 4,
           "with its own request id");
    reset();
}

static void test_both_passes_requests_are_told_each_with_its_id(void) {
    reset();
    appreg_progress_t p;
    (void)appreg_waiters_add(&g_this, 10, 5, 0, 0);
    (void)appreg_waiters_add(&g_this, 11, 6, 2, 1); /* an INSTALL's trust */
    (void)appreg_waiters_add(&g_next, 20, 8, 0, 0);
    appreg_progress_start(&p, 0, 1000);
    expect(appreg_progress_tick(
               &p, 3, 1000 + APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next) == 3,
           "every waiter of both passes is told");
    const wasmos_ipc_message_t* a = sent_to(10);
    const wasmos_ipc_message_t* b = sent_to(11);
    const wasmos_ipc_message_t* c = sent_to(20);
    expect(a && b && c && a->arg0 == 5 && b->arg0 == 6 && c->arg0 == 8,
           "each with its own request id");
    reset();
}

static void test_a_full_queue_drops_the_notice(void) {
    reset();
    appreg_progress_t p;
    (void)appreg_waiters_add(&g_this, 10, 5, 0, 0);
    appreg_progress_start(&p, 0, 1000);
    g_send_result = WASMOS_FULL;
    expect(appreg_progress_tick(
               &p, 3, 1000 + APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next) == 0,
           "a refused send is not counted");
    g_send_result = 0;
    expect(appreg_progress_tick(
               &p, 5, 1000 + 2 * APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next) == 1 &&
               sent_to(10) && sent_to(10)->arg1 == 5,
           "the next carries the newer count");
    reset();
}

static void test_a_new_pass_restarts_the_pace(void) {
    reset();
    appreg_progress_t p;
    (void)appreg_waiters_add(&g_this, 10, 5, 0, 0);
    appreg_progress_start(&p, 0, 1000);
    (void)appreg_progress_tick(&p, 3, 1000 + APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next);
    g_sent_count = 0;
    appreg_progress_start(&p, 3, 5000);
    expect(appreg_progress_tick(
               &p, 3, 5000 + APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next) == 0,
           "a pass that has not moved since it began tells nothing");
    expect(appreg_progress_tick(
               &p, 4, 5000 + APPREG_PROGRESS_TICKS, REGISTRY_EP, &g_this, &g_next) == 1 &&
               sent_to(10) && sent_to(10)->arg1 == 1,
           "its first step is told counted from its own start");
    reset();
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"steps count from the pass start", test_steps_count_from_the_pass_start},
        {"a notice goes at most once per period and only on progress",
         test_a_notice_goes_at_most_once_per_period_and_only_on_progress},
        {"a request queued for the next pass is told",
         test_a_request_queued_for_the_next_pass_is_told},
        {"both passes' requests are told, each with its id",
         test_both_passes_requests_are_told_each_with_its_id},
        {"a full queue drops the notice", test_a_full_queue_drops_the_notice},
        {"a new pass restarts the pace", test_a_new_pass_restarts_the_pace},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_appreg_waiters: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}

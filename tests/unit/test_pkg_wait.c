/* Host unit test for how long `pkg` waits for the app registry
 * (src/utils/pkg/pkg.c, docs/architecture/23-cli-and-user-space.md, "App
 * Registry").
 *
 * pkg runs here over the real event loop; this file stands in for the kernel's
 * IPC calls, the service-name watch and the registry. The watch binds the name
 * at once and counts pkg's idle polls (pkg runs its expiry once per poll that
 * took nothing); the registry is a script driven by those polls, which answers
 * a REFRESH after a set number of them and sends APPREG_IPC_PROGRESS on the
 * way. The cases pin that a refresh the registry reports progress on is waited
 * for however long it takes, and that one without progress still ends after
 * pkg's idle deadline with WASMOS_TIMEOUT. */

/* The libsys headers first: the in-tree string.h must be parsed before any host
 * header that would turn its declarations into fortify macros. */
#include "wasmos/libsys.h"

#include <stdio.h>

#include "test_shuffle.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

#define PROC_EP 2
#define PKG_EP 40
#define REGISTRY_EP 77

/* ---- the kernel's IPC calls -------------------------------------------------- */

#define INBOX_MAX 8
static wasmos_ipc_message_t g_inbox[INBOX_MAX];
static int g_inbox_head, g_inbox_count;
static int32_t g_ticks = 1000;

static int32_t g_push_source = REGISTRY_EP; /* the endpoint a pushed message is from */

static void push(int32_t type, int32_t request_id, int32_t a0, int32_t a1) {
    expect(g_inbox_count < INBOX_MAX, "the inbox has room");
    if (g_inbox_count >= INBOX_MAX)
        return;
    wasmos_ipc_message_t* m = &g_inbox[(g_inbox_head + g_inbox_count++) % INBOX_MAX];
    memset(m, 0, sizeof(*m));
    m->type = type;
    m->request_id = request_id;
    m->arg0 = a0;
    m->arg1 = a1;
    m->source = g_push_source;
    m->destination = PKG_EP;
}

static int32_t take(wasmos_ipc_message_t* out) {
    if (g_inbox_count == 0)
        return 0;
    *out = g_inbox[g_inbox_head];
    g_inbox_head = (g_inbox_head + 1) % INBOX_MAX;
    g_inbox_count--;
    return 1;
}

/* The registry's side of every request pkg sends it. */
static int32_t g_refresh_request; /* the REFRESH's request id, 0 before it */
static int g_refreshes;

int32_t wasmos_ipc_send(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                        int32_t a0, int32_t a1, int32_t a2, int32_t a3) {
    (void)source;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    if (destination == REGISTRY_EP && type == APPREG_IPC_REFRESH_REQ) {
        g_refresh_request = request_id;
        g_refreshes++;
    }
    return 0;
}
int32_t wasmos_ipc_create_endpoint(void) {
    return PKG_EP;
}
int32_t wasmos_startup_arg(uint32_t index) {
    return index == 0 ? PROC_EP : 0;
}
int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)endpoint;
    (void)len;
    return take(out);
}
int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    (void)sel;
    (void)endpoint;
    (void)len;
    (void)timeout_ms;
    const int32_t n = take(out);
    return n != 0 ? n : WASMOS_TIMEOUT;
}
/* No select set, so a poll never parks: it takes what the script queued. */
int32_t wasmos_ipc_select_create(void) {
    return -1;
}
int32_t wasmos_ipc_select_add(int32_t s, int32_t e) {
    (void)s;
    (void)e;
    return -1;
}
int32_t wasmos_ipc_select_destroy(int32_t s) {
    (void)s;
    return 0;
}
int32_t wasmos_ipc_notification_take(int32_t e) {
    (void)e;
    return 0;
}
int32_t wasmos_sched_ticks(void) {
    return g_ticks;
}
/* A refresh lends no buffer. */
int32_t wasmos_xfer_buffer_acquire(int32_t n) {
    (void)n;
    return WASMOS_NOMEM;
}
int32_t wasmos_xfer_buffer_borrow(int32_t e, int32_t b, int32_t f) {
    (void)e;
    (void)b;
    (void)f;
    return WASMOS_NOMEM;
}
int32_t wasmos_xfer_buffer_release(int32_t b) {
    (void)b;
    return 0;
}
int32_t wasmos_xfer_buffer_read(int32_t b, void* dst, int32_t len, int32_t off) {
    (void)b;
    (void)dst;
    (void)len;
    (void)off;
    return WASMOS_INVAL;
}
int32_t wasmos_xfer_buffer_write(int32_t b, const void* src, int32_t len, int32_t off) {
    (void)b;
    (void)src;
    (void)len;
    (void)off;
    return WASMOS_INVAL;
}

/* ---- the service-name watch and the registry's script ------------------------- */

static int g_idle_polls;           /* pkg's polls that took nothing */
static int g_answer_after;         /* idle polls after the REFRESH until its answer */
static int g_progress_every;       /* idle polls between PROGRESS notices, 0: none */
static int g_progress_until;       /* the last idle poll a PROGRESS may follow */
static int g_since_refresh;        /* idle polls since the REFRESH */
static int32_t g_progress_source;  /* the endpoint PROGRESS comes from */
static int32_t g_progress_id_skew; /* added to the request id PROGRESS names */
static int32_t g_steps;            /* the pass's step count PROGRESS carries */

int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint) {
    memset(set, 0, sizeof(*set));
    set->loop = loop;
    set->proc_endpoint = proc_endpoint;
    return 0;
}
int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    (void)timeout_ms;
    (void)on_fail;
    expect(strcmp(name, WASMOS_APPREG_NAME) == 0, "pkg follows the registry's name");
    watch->set = set;
    watch->active = 1;
    watch->endpoint = REGISTRY_EP;
    on_bind(user, watch, REGISTRY_EP);
    return 0;
}
void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    watch->active = 0;
}
/* Once per idle poll of pkg's: a quarter second passes, and the registry's
 * pass moves on. */
void wasmos_sys_svc_watch_set_expire(wasmos_sys_svc_watch_set_t* set) {
    (void)set;
    g_idle_polls++;
    g_ticks += WASMOS_SCHED_TICK_HZ / 4;
    if (g_refresh_request == 0)
        return;
    g_since_refresh++;
    if (g_since_refresh == g_answer_after) {
        push(APPREG_IPC_RESP, g_refresh_request, 0, 5);
        g_refresh_request = 0;
        return;
    }
    if (g_progress_every > 0 && g_since_refresh <= g_progress_until &&
        g_since_refresh % g_progress_every == 0) {
        g_steps += 7;
        g_push_source = g_progress_source;
        push(APPREG_IPC_PROGRESS, 0, g_refresh_request + g_progress_id_skew, g_steps);
        g_push_source = REGISTRY_EP;
    }
}

/* ---- pkg under test ----------------------------------------------------------- */

#define main pkg_main
#include "pkg.c"
#undef main

/* Run `pkg refresh` against a registry that answers `answer_after` idle polls
 * after the REFRESH and sends PROGRESS every `progress_every` idle polls up to
 * the `progress_until`th, from `source`, naming the REFRESH's request id plus
 * `id_skew`. */
static int32_t run_refresh_from(int answer_after, int progress_every, int progress_until,
                                int32_t source, int32_t id_skew) {
    memset(g_inbox, 0, sizeof(g_inbox));
    g_inbox_head = g_inbox_count = 0;
    g_refresh_request = 0;
    g_refreshes = 0;
    g_idle_polls = 0;
    g_since_refresh = 0;
    g_steps = 0;
    g_answer_after = answer_after;
    g_progress_every = progress_every;
    g_progress_until = progress_until;
    g_progress_source = source;
    g_progress_id_skew = id_skew;
    g_done = 0;
    g_status = WASMOS_TIMEOUT;
    g_registry = -1;
    g_buffer = -1;
    g_request_id = 0;
    g_progressed = 0;
    char arg0[] = "pkg", arg1[] = "refresh";
    char* argv[] = {arg0, arg1, NULL};
    return pkg_main(2, argv);
}

static int32_t run_refresh(int answer_after, int progress_every, int progress_until) {
    return run_refresh_from(answer_after, progress_every, progress_until, REGISTRY_EP, 0);
}

/* Regression: #1179 -- pkg gave up on a refresh after a fixed DEADLINE_POLLS
 * idle polls (~30 s), while a full refresh on aarch64 TCG takes about that
 * long and grows with the package count. A refresh the registry reports
 * progress on is waited for, here 2.5 times that deadline. */
static void test_a_refresh_making_progress_is_waited_for(void) {
    const int32_t rc = run_refresh(DEADLINE_POLLS * 5 / 2, 8, DEADLINE_POLLS * 5 / 2);
    expect(g_refreshes == 1, "pkg asks for one refresh");
    expect(rc == WASMOS_ERR_NONE, "the refresh is answered, not timed out");
    expect(g_idle_polls == DEADLINE_POLLS * 5 / 2, "pkg waited for the answer");
}

static void test_a_refresh_without_progress_times_out(void) {
    const int32_t rc = run_refresh(DEADLINE_POLLS * 5 / 2, 0, 0);
    expect(rc == WASMOS_TIMEOUT, "a registry that reports nothing is given up on");
    expect(g_idle_polls == DEADLINE_POLLS, "after pkg's idle deadline");
}

/* A notice keeps pkg waiting only when the bound registry sends it about the
 * request pkg waits on. */
static void test_a_notice_about_another_request_is_ignored(void) {
    const int32_t rc =
        run_refresh_from(DEADLINE_POLLS * 5 / 2, 8, DEADLINE_POLLS * 5 / 2, REGISTRY_EP, 1);
    expect(rc == WASMOS_TIMEOUT && g_idle_polls == DEADLINE_POLLS,
           "a notice naming another request id renews nothing");
}

static void test_a_notice_from_another_endpoint_is_ignored(void) {
    const int32_t rc = run_refresh_from(DEADLINE_POLLS * 5 / 2, 8, DEADLINE_POLLS * 5 / 2, 99, 0);
    expect(rc == WASMOS_TIMEOUT && g_idle_polls == DEADLINE_POLLS,
           "a notice from an endpoint that is not the registry renews nothing");
}

static void test_progress_that_stops_times_out_from_the_last_notice(void) {
    /* Progress every 8 idle polls up to the 200th; no answer ever comes. */
    const int32_t rc = run_refresh(DEADLINE_POLLS * 10, 8, 200);
    expect(rc == WASMOS_TIMEOUT, "a pass that stops moving is given up on");
    expect(g_idle_polls == 200 + DEADLINE_POLLS, "the idle deadline after the last notice");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"a refresh making progress is waited for", test_a_refresh_making_progress_is_waited_for},
        {"a refresh without progress times out", test_a_refresh_without_progress_times_out},
        {"a notice about another request is ignored",
         test_a_notice_about_another_request_is_ignored},
        {"a notice from another endpoint is ignored",
         test_a_notice_from_another_endpoint_is_ignored},
        {"progress that stops times out from the last notice",
         test_progress_that_stops_times_out_from_the_last_notice},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_pkg_wait: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}

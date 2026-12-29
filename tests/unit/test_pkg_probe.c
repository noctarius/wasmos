/* test_pkg_probe.c - the package probe (src/services/workbench/pkg_probe.c)
 * and appreg's describe job over it (src/services/appreg/appreg_describe.c)
 * against a fake libsys fs layer.
 *
 * pkg_probe_tick gives up probes whose request stalled. Each give-up runs the
 * probe's done callback outside every fs callback, and that callback may
 * start another probe whose send replaces the loop's fs channel (after an
 * fs-manager restart): the layer then ends the requests waiting on the old
 * channel inside the send (wasmos/libsys.h, the callback form), and those
 * probes end and are freed there. The tick's walk survives probes freed
 * under it, and every probe ends once. The ASan arm turns a walk through a
 * freed probe into a failure.
 *
 * A describe is busy before its probe's send: a callback that send runs, from
 * which appreg starts the next describe (appreg.c describe_next), finds it
 * taken (WASMOS_AGAIN) rather than starting it a second time. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "appreg_describe.h"
#include "pkg_probe.h"
#include "wasmos_driver_abi.h"

static int g_failures;
static int g_checks;

static void check(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("  [FAIL] %s\n", what);
    }
}

/* ---- the fake fs layer -------------------------------------------------------- */

/* Requests taken and not ended. With g_replace set, a send ends every one of
 * them WASMOS_PEER_GONE before it is taken, as a send that replaces the
 * loop's channel does; their callbacks run inside that send. A cancel ends a
 * request at once with WASMOS_ERR_CHAN_CANCELLED. */
typedef struct {
    wasmos_sys_wasm_fs_request_t* req;
    wasmos_sys_wasm_fs_done_fn done;
    void* user;
    int live;
} sent_t;

static sent_t g_sent[64];
static int g_sent_count;
static int g_replace;
static int32_t g_ticks = 100;

int32_t wasmos_sched_ticks(void) {
    return g_ticks;
}

static void end_request(sent_t* m, int32_t status) {
    m->live = 0;
    memset(&m->req->reply, 0, sizeof(m->req->reply));
    m->done(m->user, m->req, status);
}

int32_t wasmos_sys_wasm_fs_request_send_cb(wasmos_sys_event_loop_t* loop,
                                           wasmos_sys_wasm_fs_request_t* request,
                                           int32_t fs_endpoint, uint32_t opcode,
                                           const void* payload, uint32_t length, void* dst,
                                           uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                           void* user) {
    (void)opcode;
    (void)payload;
    (void)length;
    (void)dst;
    (void)result_max;
    if (!loop || !request || !done || fs_endpoint < 0 || g_sent_count >= 64)
        return WASMOS_ERR_FS_BAD_ARGS;
    if (g_replace) {
        g_replace = 0;
        for (int i = 0; i < g_sent_count; ++i)
            if (g_sent[i].live)
                end_request(&g_sent[i], WASMOS_PEER_GONE);
    }
    g_sent[g_sent_count++] = (sent_t){.req = request, .done = done, .user = user, .live = 1};
    return WASMOS_ERR_NONE;
}

int32_t wasmos_sys_wasm_fs_path_send_cb(wasmos_sys_event_loop_t* loop,
                                        wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                        uint32_t opcode, const char* path, int32_t flags, void* dst,
                                        uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                        void* user) {
    (void)flags;
    if (!path || !path[0])
        return WASMOS_ERR_FS_BAD_ARGS;
    return wasmos_sys_wasm_fs_request_send_cb(loop,
                                              request,
                                              fs_endpoint,
                                              opcode,
                                              path,
                                              (uint32_t)strlen(path),
                                              dst,
                                              result_max,
                                              done,
                                              user);
}

void wasmos_sys_wasm_fs_request_cancel(wasmos_sys_wasm_fs_request_t* request) {
    for (int i = 0; i < g_sent_count; ++i)
        if (g_sent[i].live && g_sent[i].req == request) {
            end_request(&g_sent[i], WASMOS_ERR_CHAN_CANCELLED);
            return;
        }
}

/* The wasm libc's assert.h, which TinyCBOR includes here, reports through this. */
void wasmos_assert_fail(const char* expr, const char* file, int line) {
    printf("[fail] assertion %s at %s:%d\n", expr, file, line);
    abort();
}

/* ---- what appreg_describe needs besides the probe; a describe here never
 * reaches its verify ---- */
int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    return WASMOS_NOMEM;
}
int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    (void)grantee;
    (void)buffer_id;
    (void)flags;
    return WASMOS_NOMEM;
}
int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    (void)buffer_id;
    (void)dst;
    (void)len;
    (void)offset;
    return WASMOS_NOMEM;
}
int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)buffer_id;
    (void)src;
    (void)len;
    (void)offset;
    return WASMOS_NOMEM;
}
int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    return 0;
}
int32_t wasmos_sys_intent_send(wasmos_sys_event_loop_t* loop, int32_t destination_endpoint,
                               int32_t source_endpoint, int32_t type, int32_t arg0, int32_t arg1,
                               int32_t arg2, int32_t arg3,
                               void (*on_resolve)(void* user, const wasmos_ipc_message_t* msg),
                               void* user, int32_t* out_request_id) {
    (void)loop;
    (void)destination_endpoint;
    (void)source_endpoint;
    (void)type;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)on_resolve;
    (void)user;
    (void)out_request_id;
    return WASMOS_NOMEM;
}
void wasmos_sys_intent_cancel(wasmos_sys_event_loop_t* loop, int32_t request_id) {
    (void)loop;
    (void)request_id;
}

/* ---- probes ---------------------------------------------------------------------- */

#define FS_EP 4
#define STALL 50

static wasmos_sys_event_loop_t g_loop;

typedef struct {
    int calls;
    int32_t status;
    int start_on_done; /* start "/c.wap" from the callback, replacing the channel */
} ends_t;

static ends_t g_c;

static void on_probed(void* user, int32_t status, uint32_t cap_mask) {
    ends_t* e = user;
    (void)cap_mask;
    e->calls++;
    e->status = status;
    if (e->start_on_done) {
        e->start_on_done = 0;
        g_replace = 1;
        check(pkg_probe_start(&g_loop, FS_EP, "/c.wap", on_probed, &g_c) == WASMOS_ERR_NONE,
              "a probe starts from a done callback");
    }
}

/* Two probes stall; the tick gives the first up, and its done callback starts
 * a probe whose send replaces the channel, ending the second inside it. The
 * walk goes on without the freed second probe, each ends once, and the new
 * probe stays in flight. */
static void test_a_tick_survives_probes_freed_by_a_done_callback(void) {
    ends_t a = {.start_on_done = 1};
    ends_t b = {0};
    memset(&g_c, 0, sizeof(g_c));
    check(pkg_probe_start(&g_loop, FS_EP, "/b.wap", on_probed, &b) == WASMOS_ERR_NONE,
          "the second probe starts");
    check(pkg_probe_start(&g_loop, FS_EP, "/a.wap", on_probed, &a) == WASMOS_ERR_NONE,
          "the first probe starts");
    g_ticks += STALL + 1;
    pkg_probe_tick(g_ticks, STALL);
    check(a.calls == 1 && a.status == WASMOS_TIMEOUT, "the stalled probe ended TIMEOUT, once");
    check(b.calls == 1 && b.status != WASMOS_ERR_NONE,
          "the probe on the replaced channel ended once");
    check(g_c.calls == 0, "the probe started from the callback is in flight");
    g_ticks += 1;
    pkg_probe_tick(g_ticks, STALL);
    check(a.calls == 1 && b.calls == 1 && g_c.calls == 0, "a later tick ends nothing again");
}

/* ---- describes ---- */

static appreg_describe_t* g_job;
static int32_t g_restart_rc;
static int g_described;

static void on_described(void* user, int32_t status, app_entry_t* entry) {
    (void)user;
    (void)status;
    (void)entry;
    g_described++;
}

/* A probe on the old channel ends inside the describe's send and, as
 * describe_next does, tries to start the describe again. */
static void on_probed_restarts_describe(void* user, int32_t status, uint32_t cap_mask) {
    (void)user;
    (void)status;
    (void)cap_mask;
    g_restart_rc =
        appreg_describe_start(g_job, &g_loop, 11, FS_EP, 12, "/apps/x.wap", on_described, NULL);
}

static void test_a_describe_is_busy_inside_its_send(void) {
    g_job = appreg_describe_create();
    check(g_job != NULL, "a describe record");
    g_restart_rc = 1;
    g_described = 0;
    check(pkg_probe_start(&g_loop, FS_EP, "/old.wap", on_probed_restarts_describe, NULL) ==
              WASMOS_ERR_NONE,
          "a probe waits on the channel about to be replaced");
    g_replace = 1;
    check(appreg_describe_start(g_job, &g_loop, 11, FS_EP, 12, "/apps/x.wap", on_described, NULL) ==
              WASMOS_ERR_NONE,
          "the describe starts");
    check(g_restart_rc == WASMOS_AGAIN, "a start from inside its send finds it busy");
    check(appreg_describe_busy(g_job), "the describe is in flight");
    check(g_described == 0, "and has not ended");
}

int main(void) {
    printf("test_pkg_probe\n");
    test_a_tick_survives_probes_freed_by_a_done_callback();
    test_a_describe_is_busy_inside_its_send();
    printf("test_pkg_probe: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}

/* test_warp_exception_checkpoint.c - which WARP C++ exception checkpoint
 * warp_exception_get_checkpoint, and which WARP log line warp_log_line_current
 * (src/kernel/warp/exception_checkpoint.c), hand out as threads are switched on
 * a CPU and moved between CPUs, and what a throw settles in each.
 *
 * No real concurrency is needed: the test plays the scheduler, setting each
 * fake CPU's current_thread and pointing the host cpu_local() at the CPU a
 * thread is running on, exactly as a context switch and a migration leave them. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu_local.h"
#include "test_shuffle.h"
#include "thread.h"
#include "warp/cxa_guard.h"
#include "warp_exception.h"
#include "warp_log.h"

cpu_local_t g_cpus[WASMOS_MAX_CPUS];
_Thread_local cpu_local_t* g_host_cpu_local;

static thread_t g_t1;
static thread_t g_t2;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                          \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

/* preempt_disable/enable from process.c: the host has no preemption to hold
 * off, so they only count, and the test checks they balance. */
static int g_preempt_depth;
void preempt_disable(void) {
    ++g_preempt_depth;
}
void preempt_enable(void) {
    if (g_preempt_depth > 0) {
        --g_preempt_depth;
    }
}

/* klog_write from klog.c: the last line warp_log_line_abandon wrote, and how
 * many it wrote. */
static char g_klog_last[WARP_LOG_LINE_MAX];
static int g_klog_writes;
void klog_write(const char* s) {
    snprintf(g_klog_last, sizeof(g_klog_last), "%s", s);
    ++g_klog_writes;
}

static void reset(void) {
    g_klog_last[0] = '\0';
    g_klog_writes = 0;
    memset(g_cpus, 0, sizeof(g_cpus));
    memset(&g_t1, 0, sizeof(g_t1));
    memset(&g_t2, 0, sizeof(g_t2));
    for (uint32_t i = 0; i < WASMOS_MAX_CPUS; ++i) {
        g_cpus[i].cpu_id = i;
        g_cpus[i].self = &g_cpus[i];
    }
    g_preempt_depth = 0;
}

static void run_on(uint32_t cpu, thread_t* t) {
    g_cpus[cpu].current_thread = t;
    g_host_cpu_local = &g_cpus[cpu];
}

/* Regression: 2026-11-27-warp-checkpoint-per-cpu -- the checkpoint was one per
 * CPU, but a ring-0 WARP call (a module's start function) runs with preemption
 * enabled and can block in a host call. Another thread then armed the same
 * CPU's checkpoint over the first thread's jbuf, and a thread resumed on another
 * CPU found that CPU's checkpoint instead of its own: a WARP throw longjmped
 * into a different thread's stack frame, or panicked on a checkpoint it had
 * armed itself. */
static void test_a_switched_out_thread_keeps_its_checkpoint(void) {
    reset();
    run_on(0, &g_t1);
    warp_exception_checkpoint_t* c1 = warp_exception_get_checkpoint();
    c1->active = 1;
    c1->jbuf[0] = &g_t1;

    run_on(0, &g_t2);
    warp_exception_checkpoint_t* c2 = warp_exception_get_checkpoint();
    CHECK(c2 != c1, "a second thread on the same CPU got the first thread's checkpoint");
    c2->active = 1;
    c2->jbuf[0] = &g_t2;
    c2->active = 0;

    run_on(0, &g_t1);
    CHECK(warp_exception_get_checkpoint() == c1, "the first thread lost its checkpoint");
    CHECK(c1->active == 1 && c1->jbuf[0] == &g_t1, "the first thread's checkpoint was overwritten");
    CHECK(g_preempt_depth == 0, "preemption left disabled");
}

static void test_a_migrated_thread_finds_its_checkpoint(void) {
    reset();
    run_on(0, &g_t1);
    warp_exception_checkpoint_t* c1 = warp_exception_get_checkpoint();
    c1->active = 1;

    g_cpus[0].current_thread = NULL;
    run_on(1, &g_t1);
    CHECK(warp_exception_get_checkpoint() == c1, "a migrated thread got its new CPU's checkpoint");
    CHECK(c1->active == 1, "the migrated thread's checkpoint is no longer armed");
}

/* Before the scheduler runs a thread there is no thread to own one: each CPU has
 * its own, and they are distinct. */
static void test_without_a_thread_each_cpu_has_its_own(void) {
    reset();
    run_on(0, NULL);
    warp_exception_checkpoint_t* a = warp_exception_get_checkpoint();
    run_on(1, NULL);
    warp_exception_checkpoint_t* b = warp_exception_get_checkpoint();
    CHECK(a != NULL && b != NULL && a != b, "CPUs without a thread share a checkpoint");
}

/* Review of PR #93 -- a WARP throw from inside a function-local static's
 * initializer longjmps to the checkpoint without unwinding, so
 * __cxa_guard_abort never ran and the guard stayed BUSY. Every later use of
 * that static, including the AOT-to-JIT retry on the same thread, spun in
 * __cxa_guard_acquire forever. */
static void test_a_throw_abandons_the_statics_it_was_initializing(void) {
    reset();
    run_on(0, &g_t1);
    warp_exception_checkpoint_t* c = warp_exception_get_checkpoint();
    c->active = 1;
    unsigned long long done = 0;
    CHECK(warp_cxa_guard_acquire(&done) == 1, "first acquire of a fresh guard refused");
    warp_cxa_guard_release(&done);
    unsigned long long outer = 0;
    unsigned long long inner = 0;
    CHECK(warp_cxa_guard_acquire(&outer) == 1, "outer acquire refused");
    CHECK(warp_cxa_guard_acquire(&inner) == 1, "nested acquire refused");

    warp_exception_abandon(c);

    CHECK(outer == 0 && inner == 0, "a guard was left BUSY after the throw");
    CHECK(done == WARP_CXA_GUARD_DONE, "a completed static was reset by the throw");
    CHECK(c->active == 0, "the checkpoint is still armed");
    CHECK(warp_cxa_guard_acquire(&outer) == 1, "the abandoned static cannot be retried");
    warp_cxa_guard_release(&outer);
}

/* Review of PR #93 -- the SJLJ context stack top lives in the checkpoint, and a
 * throw's longjmp discards every frame registered since arming without
 * unregistering it. The thread kept a pointer into its own dead frames, which
 * the next register linked beneath a live one. */
static void test_a_throw_drops_the_sjlj_frames_it_discards(void) {
    reset();
    run_on(0, &g_t1);
    warp_exception_checkpoint_t* c = warp_exception_get_checkpoint();
    c->active = 1;
    int dead_frame;
    c->sjlj_top = &dead_frame;
    warp_exception_abandon(c);
    CHECK(c->sjlj_top == NULL, "the SJLJ stack still points at a discarded frame");
}

/* A WARP log statement's pieces can be separated by a switch or a migration
 * (warp_log.h): the line follows the thread, and two threads, or two CPUs with
 * no thread, never share one. */
static void test_a_thread_keeps_its_log_line_across_switches_and_cpus(void) {
    reset();
    run_on(0, &g_t1);
    warp_log_line_t* l1 = warp_log_line_current();
    run_on(0, &g_t2);
    warp_log_line_t* l2 = warp_log_line_current();
    CHECK(l1 != l2, "two threads on one CPU share a log line");
    g_cpus[0].current_thread = NULL;
    run_on(1, &g_t1);
    CHECK(warp_log_line_current() == l1, "a migrated thread got another log line");
    run_on(0, NULL);
    warp_log_line_t* c0 = warp_log_line_current();
    run_on(1, NULL);
    warp_log_line_t* c1 = warp_log_line_current();
    CHECK(c0 != c1 && c0 != l1 && c0 != l2, "CPUs without a thread share a log line");
    CHECK(g_preempt_depth == 0, "preemption left disabled");
}

/* A throw longjmps past the rest of the statement the thread was collecting:
 * its text is written, ended, and does not open the thread's next statement. */
static void test_a_throw_writes_the_statement_it_cut_short(void) {
    reset();
    run_on(0, &g_t1);
    warp_exception_checkpoint_t* c = warp_exception_get_checkpoint();
    c->active = 1;
    warp_log_line_append(warp_log_line_current(), "Linking failed for: ", 20);
    warp_exception_abandon(c);
    CHECK(g_klog_writes == 1, "the cut-short statement was not written once");
    CHECK(strcmp(g_klog_last, "[warp] Linking failed for: \n") == 0,
          "the cut-short statement was not written whole and ended");
    CHECK(warp_log_line_current()->len == 0, "the cut-short statement stayed in the line");
    warp_exception_abandon(c);
    CHECK(g_klog_writes == 1, "abandoning an empty line wrote something");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_thread_keeps_its_log_line_across_switches_and_cpus),
        WASMOS_TEST_CASE(test_a_throw_writes_the_statement_it_cut_short),
        WASMOS_TEST_CASE(test_a_switched_out_thread_keeps_its_checkpoint),
        WASMOS_TEST_CASE(test_a_migrated_thread_finds_its_checkpoint),
        WASMOS_TEST_CASE(test_without_a_thread_each_cpu_has_its_own),
        WASMOS_TEST_CASE(test_a_throw_abandons_the_statics_it_was_initializing),
        WASMOS_TEST_CASE(test_a_throw_drops_the_sjlj_frames_it_discards),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_warp_exception_checkpoint: ok\n");
    return 0;
}

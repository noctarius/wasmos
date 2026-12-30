/* test_fs_manager_pending.c — the FS manager's table of requests in flight to
 * backends (fs_manager_pending.h): a table with no fixed size, the process
 * manager's reserved records, the refusal of every other plain-IPC FS_IPC_*
 * sender, the stream-READ cap, what ends a record's claim on a client, and
 * finding the records a backend holds between steps.
 *
 * src/services/fs_manager/fs_manager_pending.c is the only source linked in.
 * fsmgr_pending_mem_alloc is supplied here over malloc and can be told to fail,
 * which is how a case exhausts the heap.
 *
 * The cases report through assert(), not through a failure counter: the first
 * failure aborts the process, and main() prints "ok" only if every case ran to
 * completion. The suite is compiled without -DNDEBUG, which those asserts
 * depend on.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "fs_manager_pending.h"
#include "wasmos_driver_abi.h"

/* Allocations left before the heap reports exhaustion; negative: unlimited. */
static int32_t g_heap_left = -1;
static uint32_t g_heap_live;

void* fsmgr_pending_mem_alloc(uint32_t size) {
    if (g_heap_left == 0) {
        return 0;
    }
    if (g_heap_left > 0) {
        g_heap_left--;
    }
    g_heap_live++;
    return malloc(size);
}

void fsmgr_pending_mem_free(void* p) {
    g_heap_live--;
    free(p);
}

static void table_setup(fsmgr_pending_table_t* table) {
    g_heap_left = -1;
    g_heap_live = 0;
    assert(fsmgr_pending_init(table) == FSMGR_PENDING_PM_RESERVE);
}

/* Free every record in flight and the reserve, so a case leaks nothing. */
static void table_teardown(fsmgr_pending_table_t* table) {
    while (table->live) {
        fsmgr_pending_free(table, table->live);
    }
    while (table->reserve) {
        fsmgr_pending_t* next = table->reserve->next;
        fsmgr_pending_mem_free(table->reserve);
        table->reserve = next;
    }
    assert(g_heap_live == 0u);
    g_heap_left = -1;
}

static void test_a_new_record_is_in_flight_with_nothing_attached(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    fsmgr_pending_t* entry = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0);
    assert(entry);
    assert(entry->in_use);
    assert(entry->backend == 40);
    assert(entry->step == FSMGR_STEP_FORWARD);
    /* Nothing lent, owned, submitted or answered until the caller says so. */
    assert(entry->sink.kind == FSMGR_SINK_NONE && entry->dispatch.fd == -1);
    assert(entry->context == -1);
    assert(entry->client_grant == -1);
    assert(entry->client_buffer == -1);
    assert(entry->publish_ep == -1);
    assert(entry->sub == 0);
    assert(!entry->aborting);
    assert(entry->req_type == 0);
    assert(entry->hops == 0);
    assert(fsmgr_pending_count(&table) == 1u);
    table_teardown(&table);
}

/* The table has no fixed size (doc 33, "Plain IPC"): the 65th record in flight
 * is taken like the first, and a freed one goes back to the heap. */
static void test_the_table_grows_past_64(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    for (uint32_t i = 0; i < 200u; ++i) {
        fsmgr_pending_t* entry = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0);
        assert(entry);
        entry->context = (int32_t)(1000u + i); /* 200 contexts: no cap reached */
    }
    assert(fsmgr_pending_count(&table) == 200u);
    /* Not one of the process manager's reserved records was taken. */
    assert(table.reserve_free == FSMGR_PENDING_PM_RESERVE);
    table_teardown(&table);
}

/* fs-manager's intake of a plain-IPC FS_IPC_* request (doc 33, "Plain IPC"):
 * from any context but the process manager's it is refused
 * WASMOS_ERR_FS_NOT_AUTHORIZED, the first one already, whatever the request
 * is; the process manager's is taken; fs-manager's own protocol (FSMGR_IPC_*)
 * and the types outside the fs request range are served as plain IPC from
 * anyone. Who sent it is the source endpoint's owner
 * (fsmgr_link_is_process_manager), never anything the request names. */
static void test_a_plain_ipc_request_of_another_context_is_not_authorized(void) {
    assert(fsmgr_pending_ipc_admit(FS_IPC_STAT_REQ, 0) == WASMOS_ERR_FS_NOT_AUTHORIZED);
    assert(fsmgr_pending_ipc_admit(FS_IPC_OPEN_REQ, 0) == WASMOS_ERR_FS_NOT_AUTHORIZED);
    assert(fsmgr_pending_ipc_admit(FS_IPC_READ_PATH_REQ, 0) == WASMOS_ERR_FS_NOT_AUTHORIZED);
    assert(fsmgr_pending_ipc_admit(FS_IPC_READLINK_REQ, 0) == WASMOS_ERR_FS_NOT_AUTHORIZED);
    assert(fsmgr_pending_ipc_admit(FS_IPC_STAT_REQ, 1) == 0);
    assert(fsmgr_pending_ipc_admit(FS_IPC_READ_REQ, 1) == 0);
    assert(fsmgr_pending_ipc_admit(FSMGR_IPC_MOUNT_REQ, 0) == 0);
    assert(fsmgr_pending_ipc_admit(FSMGR_IPC_UNMOUNT_REQ, 0) == 0);
    assert(fsmgr_pending_ipc_admit(FSMGR_IPC_QUERY_MOUNTS_REQ, 0) == 0);
    assert(fsmgr_pending_ipc_admit(FSMGR_IPC_MOUNT_WAIT_REQ, 0) == 0);
    assert(fsmgr_pending_ipc_admit(FS_IPC_RESP, 0) == 0);
}

/* The process manager is never capped: its requests count as nothing, however
 * many of them are in flight (here three times the reserve). */
static void test_the_process_managers_requests_are_never_capped(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    for (uint32_t i = 0; i < 3u * FSMGR_PENDING_PM_RESERVE; ++i) {
        assert(fsmgr_pending_admit(&table, 1, FSMGR_COUNT_NONE) == 0);
        fsmgr_pending_t* entry = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 1);
        assert(entry);
        entry->context = 1;
        entry->count = FSMGR_COUNT_NONE;
    }
    assert(fsmgr_pending_admit(&table, 1, FSMGR_COUNT_NONE) == 0);
    table_teardown(&table);
}

/* A context's stream READs count against FSMGR_CLIENT_STREAM_READS, and the
 * 17th is WASMOS_ERR_FS_STREAM_LIMIT (final); another context is not
 * affected, and the context's other requests count against nothing here. */
static void test_stream_reads_have_their_own_cap(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    for (uint32_t i = 0; i < FSMGR_CLIENT_STREAM_READS; ++i) {
        assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_STREAM) == 0);
        fsmgr_pending_t* entry = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 50, 0);
        entry->context = 7;
        entry->count = FSMGR_COUNT_STREAM;
    }
    assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_STREAM) == WASMOS_ERR_FS_STREAM_LIMIT);
    assert(fsmgr_pending_admit(&table, 8, FSMGR_COUNT_STREAM) == 0);
    assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_NONE) == 0);
    table_teardown(&table);
}

/* A context other than the process manager holds at most
 * FSMGR_CLIENT_RESOLVES (1) resolving STAT of a MOUNT or UNMOUNT: the next
 * is refused WASMOS_ERR_FS_MOUNT_PENDING, so one process cannot fill
 * fs-manager's heap and a backend's data channel with lookups. Another
 * context's lookup is not refused (no system-wide flag the device manager's
 * boot mounts could stall on), and the context's next one is taken once its
 * lookup ended. */
static void test_one_resolving_lookup_per_context(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    assert(FSMGR_CLIENT_RESOLVES == 1u);
    assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_RESOLVE) == 0);
    fsmgr_pending_t* entry = fsmgr_pending_alloc(&table, FSMGR_STEP_UNMOUNT_RESOLVE, -1, 0);
    entry->context = 7;
    entry->count = FSMGR_COUNT_RESOLVE;
    assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_RESOLVE) == WASMOS_ERR_FS_MOUNT_PENDING);
    assert(fsmgr_pending_admit(&table, 8, FSMGR_COUNT_RESOLVE) == 0);
    assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_NONE) == 0);
    assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_STREAM) == 0);
    fsmgr_pending_free(&table, entry);
    assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_RESOLVE) == 0);
    table_teardown(&table);
}

/* The process manager's records come from its reserve first, so an exhausted
 * heap does not fail its module reads; past the reserve they come from the
 * heap, and with both spent the allocation fails (the caller answers
 * WASMOS_NOMEM). Any other record fails as soon as the heap is spent. A
 * reserved record goes back to the reserve, not the heap. */
static void test_the_process_manager_draws_on_its_reserve_first(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    g_heap_left = 0;
    assert(fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0) == 0);
    fsmgr_pending_t* held[FSMGR_PENDING_PM_RESERVE];
    for (uint32_t i = 0; i < FSMGR_PENDING_PM_RESERVE; ++i) {
        held[i] = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 1);
        assert(held[i] && held[i]->from_reserve);
    }
    assert(table.reserve_free == 0u);
    assert(fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 1) == 0);
    g_heap_left = 1;
    fsmgr_pending_t* from_heap = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 1);
    assert(from_heap && !from_heap->from_reserve);
    fsmgr_pending_free(&table, held[0]);
    assert(table.reserve_free == 1u);
    g_heap_left = 0;
    assert(fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 1) == held[0]);
    table_teardown(&table);
}

/* A record taken again carries none of the last request over: a stale client,
 * fd, grant or submission would be answered or cancelled on the next request's
 * behalf. */
static void test_a_reused_record_carries_nothing_over(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    g_heap_left = 0; /* every record is a reserved one, reused in turn */
    fsmgr_pending_t* entry = fsmgr_pending_alloc(&table, FSMGR_STEP_CHDIR_STAT, 40, 1);
    entry->sink = fsmgr_sink_ipc(100, 5, 9);
    entry->context = 9;
    entry->from_chan = 1;
    entry->target_kind = 2;
    entry->result_max = 64;
    entry->client_fd = 3;
    entry->fd = 4;
    entry->result = 77;
    entry->client_grant = 7;
    entry->client_buffer = 6;
    entry->aborting = 1;
    entry->quiesce_sent = 1;
    entry->sub = (struct fsmgr_sub*)entry;
    entry->req_type = FS_IPC_STAT_REQ;
    entry->hops = 39;
    strcpy(entry->path, "/wfs/docs");
    strcpy(entry->path2, "/wfs/other");
    fsmgr_pending_free(&table, entry);
    fsmgr_pending_t* reused = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 41, 1);
    assert(reused == entry);
    assert(reused->sink.kind == FSMGR_SINK_NONE);
    assert(reused->context == -1);
    assert(!reused->from_chan && reused->target_kind == 0 && reused->result_max == 0);
    assert(reused->client_fd == -1);
    assert(reused->fd == -1);
    assert(reused->result == 0);
    assert(reused->client_grant == -1);
    assert(reused->client_buffer == -1);
    assert(!reused->aborting && !reused->quiesce_sent);
    assert(reused->sub == 0);
    assert(reused->req_type == 0);
    assert(reused->hops == 0);
    assert(reused->path[0] == '\0');
    assert(reused->path2[0] == '\0');
    table_teardown(&table);
}

/* A client that ended is answered by nobody, but its records stay in flight:
 * their submissions still end, and what they name is still reborrowed. */
static void test_an_ended_client_leaves_its_records_in_flight_unanswered(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    fsmgr_pending_t* gone = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0);
    fsmgr_pending_t* also_gone = fsmgr_pending_alloc(&table, FSMGR_STEP_READ_PATH_READ, 41, 0);
    fsmgr_pending_t* other = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0);
    gone->sink = fsmgr_sink_ipc(100, 1, 9);
    gone->context = 9;
    gone->client_grant = 5;
    also_gone->sink = fsmgr_sink_ipc(100, 2, 9);
    also_gone->context = 9;
    other->sink = fsmgr_sink_ipc(200, 3, 10);
    other->context = 10;
    assert(fsmgr_pending_orphan_client(&table, 100) == 2u);
    assert(gone->in_use);
    assert(gone->sink.orphaned);
    assert(gone->context == -1);
    assert(gone->client_grant == 5);
    assert(also_gone->sink.orphaned);
    assert(!other->sink.orphaned);
    assert(other->context == 10);
    /* Orphaned once: a second hangup of the endpoint finds nothing new. */
    assert(fsmgr_pending_orphan_client(&table, 100) == 0u);
    /* No record answers nobody: the internal requests are not anyone's. */
    assert(fsmgr_pending_orphan_client(&table, -1) == 0u);
    assert(fsmgr_pending_count(&table) == 3u);
    table_teardown(&table);
}

/* A context that ended (a context-watch hangup) marks every record whose sink
 * names it orphaned, channel and IPC alike, and leaves them in flight;
 * fs-manager's own records and other contexts' are untouched. */
static void test_an_ended_context_orphans_its_channel_and_ipc_records(void) {
    fsmgr_pending_table_t table;
    wasmos_sys_chan_req_ref_t ref = {3, 1};
    table_setup(&table);
    fsmgr_pending_t* chan = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0);
    fsmgr_pending_t* ipc = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0);
    fsmgr_pending_t* other = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0);
    fsmgr_pending_t* own = fsmgr_pending_alloc(&table, FSMGR_STEP_MKDIR, 40, 0);
    chan->sink = fsmgr_sink_chan(ref, 9);
    chan->context = 9;
    ipc->sink = fsmgr_sink_ipc(100, 1, 9);
    ipc->context = 9;
    other->sink = fsmgr_sink_chan(ref, 10);
    other->context = 10;
    assert(fsmgr_pending_orphan_context(&table, 9) == 2u);
    assert(chan->sink.orphaned && chan->in_use && chan->context == -1);
    assert(chan->sink.kind == FSMGR_SINK_CHAN && chan->sink.context == 9);
    assert(ipc->sink.orphaned && ipc->context == -1);
    assert(!other->sink.orphaned && other->context == 10);
    assert(own->sink.kind == FSMGR_SINK_NONE && !own->sink.orphaned);
    assert(fsmgr_pending_orphan_context(&table, 9) == 0u);
    assert(fsmgr_pending_orphan_context(&table, 0) == 0u);
    assert(fsmgr_pending_orphan_context(&table, -1) == 0u);
    table_teardown(&table);
}

/* A backend that ended fails the records it holds between steps -- an unmount
 * waiting to send its quiesce -- each found, failed and freed in turn. A
 * record with a submission outstanding is not handed out: it ends in its
 * callback, so a hangup and a class REMOVE that race end it once. */
static void test_only_a_backends_records_between_steps_are_found(void) {
    fsmgr_pending_table_t table;
    table_setup(&table);
    fsmgr_pending_t* submitted = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 40, 0);
    submitted->sub = (struct fsmgr_sub*)submitted;
    fsmgr_pending_t* kept = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 41, 0);
    (void)fsmgr_pending_alloc(&table, FSMGR_STEP_UNMOUNT, 40, 0);
    (void)fsmgr_pending_alloc(&table, FSMGR_STEP_UNMOUNT, 40, 0);
    uint32_t failed = 0;
    fsmgr_pending_t* entry;
    while ((entry = fsmgr_pending_next_idle_for_backend(&table, 40)) != 0) {
        assert(entry->backend == 40 && entry->sub == 0);
        fsmgr_pending_free(&table, entry);
        failed++;
    }
    assert(failed == 2u);
    assert(fsmgr_pending_count(&table) == 2u);
    assert(fsmgr_pending_next_idle_for_backend(&table, 41) == kept);
    submitted->sub = 0;
    fsmgr_pending_free(&table, submitted);
    assert(fsmgr_pending_count(&table) == 1u);
    /* A reserved record stays the table's memory once freed, so freeing it
     * again finds it idle and is a no-op. */
    fsmgr_pending_t* reserved = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 9, 1);
    assert(reserved && reserved->from_reserve);
    fsmgr_pending_free(&table, reserved);
    fsmgr_pending_free(&table, reserved);
    assert(table.reserve_free == FSMGR_PENDING_PM_RESERVE);
    assert(fsmgr_pending_count(&table) == 1u);
    table_teardown(&table);
}

/* A record of the process manager's with its deadline set, as fs-manager arms
 * one at intake (doc 33, "The Process Manager", D-i). */
static fsmgr_pending_t* pm_record(fsmgr_pending_table_t* table, uint32_t now_ms) {
    fsmgr_pending_t* e = fsmgr_pending_alloc(table, FSMGR_STEP_FORWARD, 9, 1);
    assert(e);
    e->pm = 1;
    e->deadline_ms = now_ms + FSMGR_PM_REQUEST_TIMEOUT_MS;
    return e;
}

/* Regression: #1138 -- the process manager's place on its reply endpoint is
 * freed only by an answer, so every request of its gets one in bounded time.
 * The deadline is 15 s from intake, enters the next-deadline computation, and
 * hands out each overdue record of the process manager's until it is answered;
 * an answered record and anyone else's record have no deadline. */
static void test_the_process_managers_requests_time_out_at_15_s(void) {
    fsmgr_pending_table_t table;
    uint32_t next = 0;
    table_setup(&table);
    assert(FSMGR_PM_REQUEST_TIMEOUT_MS == 15000u);
    assert(!fsmgr_pending_next_deadline(&table, 0, &next));
    fsmgr_pending_t* other = fsmgr_pending_alloc(&table, FSMGR_STEP_FORWARD, 9, 0);
    assert(other && !fsmgr_pending_next_deadline(&table, 0, &next));
    fsmgr_pending_t* first = pm_record(&table, 1000);
    fsmgr_pending_t* second = pm_record(&table, 4000);
    assert(fsmgr_pending_next_deadline(&table, 2000, &next) && next == 16000u);
    assert(fsmgr_pending_next_overdue(&table, 15999) == 0);
    assert(fsmgr_pending_next_overdue(&table, 16000) == first);
    fsmgr_pending_answered(&table, first);
    assert(first->answered);
    assert(fsmgr_pending_next_overdue(&table, 16000) == 0);
    assert(fsmgr_pending_next_deadline(&table, 16000, &next) && next == 19000u);
    assert(fsmgr_pending_next_overdue(&table, 30000) == second);
    fsmgr_pending_answered(&table, second);
    assert(fsmgr_pending_next_overdue(&table, 30000) == 0);
    assert(!fsmgr_pending_next_deadline(&table, 30000, &next));
    table_teardown(&table);
}

/* The millisecond clock wraps; a deadline past the wrap is still ahead. */
static void test_a_deadline_across_the_clock_wrap(void) {
    fsmgr_pending_table_t table;
    uint32_t next = 0;
    table_setup(&table);
    fsmgr_pending_t* e = pm_record(&table, 0xFFFFF000u);
    assert(fsmgr_pending_next_overdue(&table, 0xFFFFFFF0u) == 0);
    assert(fsmgr_pending_next_deadline(&table, 0xFFFFFFF0u, &next) && next == e->deadline_ms);
    assert(fsmgr_pending_next_overdue(&table, e->deadline_ms) == e);
    table_teardown(&table);
}

/* Read-hang (D-i): a backend that never answers holds every record answered at
 * the deadline until its late callback. Answered records leave the reserve, so
 * 100 of them held at once still leave the process manager its 64 reserved
 * records, and each held one goes back to the heap, not the reserve. */
static void test_answered_records_leave_the_reserve(void) {
    fsmgr_pending_table_t table;
    fsmgr_pending_t* held[100];
    table_setup(&table);
    for (int i = 0; i < 100; ++i) {
        held[i] = pm_record(&table, 0);
        fsmgr_pending_answered(&table, held[i]);
        assert(!held[i]->from_reserve);
    }
    assert(table.reserve_free == FSMGR_PENDING_PM_RESERVE);
    assert(fsmgr_pending_count(&table) == 100u);
    for (int i = 0; i < 100; ++i) {
        fsmgr_pending_free(&table, held[i]);
    }
    assert(table.reserve_free == FSMGR_PENDING_PM_RESERVE);
    assert(fsmgr_pending_count(&table) == 0u);
    /* A heap with nothing to give leaves an answered record in the reserve. */
    fsmgr_pending_t* e = pm_record(&table, 0);
    assert(e->from_reserve);
    g_heap_left = 0;
    fsmgr_pending_answered(&table, e);
    assert(e->answered && e->from_reserve);
    g_heap_left = -1;
    fsmgr_pending_free(&table, e);
    assert(table.reserve_free == FSMGR_PENDING_PM_RESERVE);
    table_teardown(&table);
}

/* Regression: #1234 -- a record created from a completion took the identity
 * of whatever request fs-manager had served last. An ordinary process's
 * UNMOUNT, continued from its resolving STAT's completion after a request of
 * the process manager's was served, was created as the process manager's: it
 * drew on the process manager's reserve and carried its 15 s deadline, at
 * which fsmgr_pm_time_out answered the client WASMOS_TIMEOUT and ended the
 * record while the quiesce still waited, so the quiesce was never sent. The
 * UNMOUNT record continues the resolving record's request: that process's
 * context, sink, PM flag and channel kind, counted as nothing. */
static void test_a_continued_record_keeps_its_own_requests_identity(void) {
    fsmgr_pending_table_t table;
    uint32_t next = 0;
    const fsmgr_req_ident_t app = {0, FSMGR_COUNT_RESOLVE, 1 /* FSMGR_LINK_DATA */, 0u};
    const fsmgr_req_ident_t pm = {1, FSMGR_COUNT_NONE, 0 /* FSMGR_LINK_CONTROL */, 16000u};
    table_setup(&table);

    /* The application's UNMOUNT, whose path is no mount as written, takes its
     * resolving record on its own turn. */
    fsmgr_pending_serve(&table, &app);
    fsmgr_pending_t* resolve = fsmgr_pending_claim(&table, FSMGR_STEP_UNMOUNT_RESOLVE, -1, 7, 0);
    assert(resolve && !resolve->pm && resolve->count == FSMGR_COUNT_RESOLVE);
    resolve->sink = fsmgr_sink_ipc(300, 21, 7);
    /* The process manager's module read is served next. */
    fsmgr_pending_serve(&table, &pm);
    fsmgr_pending_t* module_read = fsmgr_pending_claim(&table, FSMGR_STEP_FORWARD, 40, 2, 0);
    assert(module_read && module_read->pm && module_read->from_reserve);
    const uint32_t reserve_free = table.reserve_free;

    /* The STAT completes; the UNMOUNT continues with its quiesce's record. */
    fsmgr_pending_t* unmount =
        fsmgr_pending_follow(&table, resolve, FSMGR_STEP_UNMOUNT, 41, FSMGR_COUNT_NONE);
    assert(unmount);
    assert(!unmount->pm);
    assert(!unmount->from_reserve);
    assert(table.reserve_free == reserve_free);
    assert(unmount->deadline_ms == 0u);
    assert(unmount->chan_kind == 1 /* FSMGR_LINK_DATA */);
    assert(unmount->count == FSMGR_COUNT_NONE);
    assert(unmount->context == 7);
    assert(unmount->step == FSMGR_STEP_UNMOUNT && unmount->backend == 41);
    assert(unmount->sink.kind == FSMGR_SINK_IPC && unmount->sink.endpoint == 300 &&
           unmount->sink.request_id == 21);
    assert(resolve->sink.kind == FSMGR_SINK_NONE);
    /* Only the process manager's own record ever comes due. */
    assert(fsmgr_pending_next_overdue(&table, 60000u) == module_read);
    fsmgr_pending_answered(&table, module_read);
    assert(fsmgr_pending_next_overdue(&table, 60000u) == 0);
    assert(!fsmgr_pending_next_deadline(&table, 60000u, &next));
    /* The context's next MOUNT or UNMOUNT is taken once the lookup ended. */
    fsmgr_pending_free(&table, resolve);
    assert(fsmgr_pending_admit(&table, 7, FSMGR_COUNT_RESOLVE) == 0);
    table_teardown(&table);
}

/* The process manager's own UNMOUNT continues as the process manager's: from
 * its reserve, with the deadline counted from the turn its request was taken,
 * not from the completion, on the channel its request rode. */
static void test_a_continued_record_of_the_process_manager_keeps_its_deadline(void) {
    fsmgr_pending_table_t table;
    const fsmgr_req_ident_t pm = {1, FSMGR_COUNT_NONE, 0 /* FSMGR_LINK_CONTROL */, 16000u};
    const fsmgr_req_ident_t app = {0, FSMGR_COUNT_NONE, 1 /* FSMGR_LINK_DATA */, 0u};
    table_setup(&table);
    fsmgr_pending_serve(&table, &pm);
    fsmgr_pending_t* resolve = fsmgr_pending_claim(&table, FSMGR_STEP_UNMOUNT_RESOLVE, -1, 2, 0);
    assert(resolve && resolve->pm && resolve->deadline_ms == 16000u);
    resolve->sink = fsmgr_sink_ipc(12, 3, 2);
    fsmgr_pending_serve(&table, &app);
    fsmgr_pending_t* unmount =
        fsmgr_pending_follow(&table, resolve, FSMGR_STEP_UNMOUNT, 41, FSMGR_COUNT_NONE);
    assert(unmount && unmount->pm && unmount->from_reserve);
    assert(unmount->deadline_ms == 16000u);
    assert(unmount->chan_kind == 0 /* FSMGR_LINK_CONTROL */);
    assert(unmount->context == 2);
    table_teardown(&table);
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_new_record_is_in_flight_with_nothing_attached),
        WASMOS_TEST_CASE(test_the_table_grows_past_64),
        WASMOS_TEST_CASE(test_a_plain_ipc_request_of_another_context_is_not_authorized),
        WASMOS_TEST_CASE(test_the_process_managers_requests_are_never_capped),
        WASMOS_TEST_CASE(test_stream_reads_have_their_own_cap),
        WASMOS_TEST_CASE(test_one_resolving_lookup_per_context),
        WASMOS_TEST_CASE(test_the_process_manager_draws_on_its_reserve_first),
        WASMOS_TEST_CASE(test_a_reused_record_carries_nothing_over),
        WASMOS_TEST_CASE(test_an_ended_client_leaves_its_records_in_flight_unanswered),
        WASMOS_TEST_CASE(test_an_ended_context_orphans_its_channel_and_ipc_records),
        WASMOS_TEST_CASE(test_only_a_backends_records_between_steps_are_found),
        WASMOS_TEST_CASE(test_the_process_managers_requests_time_out_at_15_s),
        WASMOS_TEST_CASE(test_a_deadline_across_the_clock_wrap),
        WASMOS_TEST_CASE(test_answered_records_leave_the_reserve),
        WASMOS_TEST_CASE(test_a_continued_record_keeps_its_own_requests_identity),
        WASMOS_TEST_CASE(test_a_continued_record_of_the_process_manager_keeps_its_deadline),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_fs_manager_pending: ok\n");
    return 0;
}

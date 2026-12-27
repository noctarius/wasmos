/* test_fs_manager_clients.c — the FS manager's per-client state table
 * (fs_manager_clients.h): claiming a client's state, releasing it when the
 * client's process ends, and what a later client finds in a reused slot.
 *
 * src/services/fs_manager/fs_manager_clients.c is the only source linked in.
 * fsmgr_clients_alloc_chunk is supplied here over malloc and counts its calls,
 * which is how a case observes whether the table grew.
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

#include "fs_manager_clients.h"

static uint32_t g_chunks_allocated;

void* fsmgr_clients_alloc_chunk(uint32_t size) {
    g_chunks_allocated++;
    return malloc(size);
}

static void table_free(fs_client_table_t* table) {
    fs_client_chunk_t* chunk = table->chunks;
    while (chunk) {
        fs_client_chunk_t* next = chunk->next;
        free(chunk);
        chunk = next;
    }
    table->chunks = 0;
}

/* The files a release handed out to close, as (backend endpoint, backend fd). */
typedef struct {
    uint32_t n;
    int32_t endpoint[FSMGR_CLIENT_FD_CAP];
    int32_t fd[FSMGR_CLIENT_FD_CAP];
} closes_t;

static void record_close(void* user, int32_t backend_endpoint, int32_t backend_fd) {
    closes_t* c = (closes_t*)user;
    assert(c->n < FSMGR_CLIENT_FD_CAP);
    c->endpoint[c->n] = backend_endpoint;
    c->fd[c->n] = backend_fd;
    c->n++;
}

static void release(fs_client_table_t* table, int32_t context_id, closes_t* closes) {
    fsmgr_client_release(table, context_id, record_close, closes);
}

/* fsmgr_clients_list_open, returning the bytes written; asserts it succeeded. */
static uint32_t list_open(fs_client_table_t* table, int32_t context_id, int any, uint32_t cursor,
                          uint8_t* out, uint32_t cap, uint32_t* records, uint32_t* next) {
    uint32_t written = 0;
    assert(fsmgr_clients_list_open(
               table, context_id, any, cursor, out, cap, &written, records, next) == 0);
    return written;
}

/* Parse a listing into (context, fd, path) triples; returns how many. */
typedef struct {
    uint32_t context_id;
    int32_t fd;
    char path[FSMGR_PATH_MAX];
} listed_t;

static uint32_t parse_listing(const uint8_t* buf, uint32_t len, listed_t* out, uint32_t max) {
    uint32_t off = 0;
    uint32_t n = 0;
    while (off < len && n < max) {
        fsmgr_open_file_t rec;
        memcpy(&rec, buf + off, sizeof(rec));
        out[n].context_id = rec.context_id;
        out[n].fd = rec.fd;
        memcpy(out[n].path, buf + off + sizeof(rec), rec.path_len);
        out[n].path[rec.path_len] = '\0';
        off += ((uint32_t)sizeof(rec) + rec.path_len + 3u) & ~3u;
        n++;
    }
    return n;
}

/* lsof lists a file by the path it was opened as, and by the fd its client
 * knows it by. */
static void test_an_open_file_is_listed_with_its_path(void) {
    fs_client_table_t table = {0};
    fs_client_state_t* a = fsmgr_client_get(&table, 7);
    fs_client_state_t* b = fsmgr_client_get(&table, 9);
    int32_t fd_a = -1, fd_b = -1;
    uint8_t buf[512];
    uint32_t records = 0, next = 1;
    listed_t got[4];

    assert(fsmgr_client_fd_open(a, 40, 2, "/wfs/notes.txt", &fd_a) == 0);
    assert(fsmgr_client_fd_open(b, 41, 5, "/boot/config", &fd_b) == 0);
    uint32_t len = list_open(&table, 0, 1, 0, buf, sizeof(buf), &records, &next);
    assert(records == 2);
    assert(next == 0);
    assert(parse_listing(buf, len, got, 4) == 2);
    assert(got[0].context_id == 7 && got[0].fd == fd_a &&
           strcmp(got[0].path, "/wfs/notes.txt") == 0);
    assert(got[1].context_id == 9 && got[1].fd == fd_b && strcmp(got[1].path, "/boot/config") == 0);

    len = list_open(&table, 9, 0, 0, buf, sizeof(buf), &records, &next);
    assert(records == 1 && parse_listing(buf, len, got, 4) == 1);
    assert(got[0].context_id == 9 && strcmp(got[0].path, "/boot/config") == 0);
    table_free(&table);
}

/* A slot's path buffer is reused: a closed file leaves no name behind, and the
 * next file in that slot gets its own. */
static void test_a_reopened_slot_lists_the_new_path_only(void) {
    fs_client_table_t table = {0};
    fs_client_state_t* a = fsmgr_client_get(&table, 7);
    int32_t fd = -1, again = -1;
    uint8_t buf[256];
    uint32_t records = 0, next = 0;
    listed_t got[2];

    assert(fsmgr_client_fd_open(a, 40, 2, "/a/long/first/name", &fd) == 0);
    fsmgr_client_fd_close(a, fd);
    assert(list_open(&table, 7, 0, 0, buf, sizeof(buf), &records, &next) == 0);
    assert(records == 0);
    uint32_t allocated = g_chunks_allocated;
    assert(fsmgr_client_fd_open(a, 40, 3, "/b", &again) == 0);
    assert(again == fd);
    assert(g_chunks_allocated == allocated);
    uint32_t len = list_open(&table, 7, 0, 0, buf, sizeof(buf), &records, &next);
    assert(records == 1 && parse_listing(buf, len, got, 2) == 1);
    assert(strcmp(got[0].path, "/b") == 0);
    table_free(&table);
}

/* A listing larger than the reply buffer continues from its cursor without
 * repeating or skipping a file. */
static void test_a_listing_continues_from_its_cursor(void) {
    fs_client_table_t table = {0};
    fs_client_state_t* a = fsmgr_client_get(&table, 7);
    int32_t fd = -1;
    uint8_t buf[64];
    uint32_t cursor = 0, records = 0, total = 0, rounds = 0;
    int seen[FSMGR_CLIENT_FD_CAP + 3] = {0};

    for (int i = 0; i < 10; ++i) {
        assert(fsmgr_client_fd_open(a, 40, i, "/tmp/some-file", &fd) == 0);
    }
    do {
        listed_t got[8];
        uint32_t next = 0;
        uint32_t len = list_open(&table, 7, 0, cursor, buf, sizeof(buf), &records, &next);
        assert(records > 0);
        assert(parse_listing(buf, len, got, 8) == records);
        for (uint32_t r = 0; r < records; ++r) {
            seen[got[r].fd]++;
        }
        total += records;
        cursor = next;
        rounds++;
    } while (cursor != 0 && rounds < 20);
    assert(total == 10);
    assert(rounds > 1);
    for (int f = 3; f < 13; ++f) {
        assert(seen[f] == 1);
    }
    table_free(&table);
}

/* Regression: 2026-12-01-list-open-span-too-small
 * A reply span big enough for the request descriptor but not for one record
 * produced an answer with no records and cursor 0 -- the protocol's "complete"
 * -- so lsof reported no open files where there were some; past the start, the
 * cursor never advanced. Such a span is refused. */
static void test_a_span_too_small_for_one_record_is_refused(void) {
    fs_client_table_t table = {0};
    fs_client_state_t* a = fsmgr_client_get(&table, 7);
    int32_t fd = -1;
    uint8_t buf[64];
    uint32_t written = 0, records = 0, next = 0;

    assert(fsmgr_client_fd_open(a, 40, 2, "/a/path/longer/than/the/span", &fd) == 0);
    assert(fsmgr_clients_list_open(&table, 7, 0, 0, buf, 16, &written, &records, &next) == -1);
    assert(fsmgr_client_fd_open(a, 40, 3, "/a/second/path/longer/than/the/span", &fd) == 0);
    assert(fsmgr_clients_list_open(&table, 7, 0, 1, buf, 16, &written, &records, &next) == -1);
    assert(fsmgr_clients_list_open(&table, 7, 0, 0, buf, sizeof(buf), &written, &records, &next) ==
           0);
    assert(records == 1 && next != 0);
    table_free(&table);
}

/* A released client's files are being closed for a process that is gone; they
 * are not its, nor anyone's, to list: the slot is free at once. */
static void test_a_released_clients_files_are_not_listed(void) {
    fs_client_table_t table = {0};
    fs_client_state_t* a = fsmgr_client_get(&table, 7);
    int32_t fd = -1;
    uint8_t buf[128];
    uint32_t records = 0, next = 0;

    assert(fsmgr_client_fd_open(a, 40, 2, "/x", &fd) == 0);
    closes_t closes = {0};
    release(&table, 7, &closes);
    assert(list_open(&table, 0, 1, 0, buf, sizeof(buf), &records, &next) == 0);
    assert(records == 0);
    table_free(&table);
}

static void test_a_new_client_starts_at_the_root_with_no_open_files(void) {
    fs_client_table_t table = {0};
    fs_client_state_t* state = fsmgr_client_get(&table, 7);
    assert(state);
    assert(state->in_use);
    assert(state->context_id == 7);
    assert(strcmp(state->cwd, "/") == 0);
    assert(state->backend_endpoint == -1);
    for (uint32_t f = 0; f < FSMGR_CLIENT_FD_CAP; ++f) {
        assert(!state->fds[f].in_use);
    }
    table_free(&table);
}

static void test_a_context_keeps_one_state(void) {
    fs_client_table_t table = {0};
    fs_client_state_t* first = fsmgr_client_get(&table, 7);
    assert(fsmgr_client_get(&table, 7) == first);
    assert(fsmgr_client_lookup(&table, 7) == first);
    assert(fsmgr_client_get(&table, 8) != first);
    table_free(&table);
}

static void test_a_released_client_has_no_state(void) {
    fs_client_table_t table = {0};
    closes_t closes = {0};
    (void)fsmgr_client_get(&table, 7);
    (void)fsmgr_client_get(&table, 8);
    release(&table, 7, &closes);
    assert(fsmgr_client_lookup(&table, 7) == 0);
    assert(fsmgr_client_lookup(&table, 8) != 0);
    /* Releasing what is not held changes nothing. */
    release(&table, 7, &closes);
    release(&table, 99, &closes);
    assert(fsmgr_client_lookup(&table, 8) != 0);
    assert(closes.n == 0u);
    table_free(&table);
}

/* Regression: 2026-10-28-released-client-slot-not-reused
 * Releasing a client cleared its slot but the table only ever claimed slots
 * past the high-water mark, so a released slot was never used again. Every
 * process that ever touched the filesystem still cost fs-manager one slot of its
 * bump heap, which is the leak the hangup was meant to end. */
static void test_a_released_slot_is_reused(void) {
    fs_client_table_t table = {0};
    g_chunks_allocated = 0;

    closes_t closes = {0};
    fs_client_state_t* gone = fsmgr_client_get(&table, 7);
    release(&table, 7, &closes);
    assert(fsmgr_client_get(&table, 8) == gone);

    /* Process churn: many more short-lived clients than one chunk holds, never
     * more than two alive at once, must not grow the table past one chunk. */
    for (int32_t ctx = 100; ctx < 100 + 4 * FS_CLIENT_CHUNK_CAP; ++ctx) {
        assert(fsmgr_client_get(&table, ctx));
        release(&table, ctx, &closes);
    }
    assert(g_chunks_allocated == 1u);
    table_free(&table);
}

/* A reused slot is a NEW client's state: nothing of the released one may show
 * through, or a process would start inside another's directory holding its fds. */
static void test_a_reused_slot_carries_nothing_over(void) {
    fs_client_table_t table = {0};
    fs_client_state_t* gone = fsmgr_client_get(&table, 7);
    snprintf(gone->cwd, sizeof(gone->cwd), "%s", "/wfs/docs");
    gone->mount = FS_MOUNT_BACKEND;
    gone->backend_endpoint = 42;
    gone->fds[3].in_use = 1;
    gone->fds[3].backend_endpoint = 42;
    gone->fds[3].backend_fd = 5;
    closes_t closes = {0};
    release(&table, 7, &closes);
    assert(closes.n == 1u);

    fs_client_state_t* fresh = fsmgr_client_get(&table, 8);
    assert(fresh->context_id == 8);
    assert(strcmp(fresh->cwd, "/") == 0);
    assert(fresh->mount == FS_MOUNT_ROOT);
    assert(fresh->backend_endpoint == -1);
    assert(!fresh->fds[3].in_use);
    table_free(&table);
}

/* Regression: 2026-10-28-dead-client-fds-stay-open-on-backend
 * Releasing a client dropped its fd mappings and nothing else, so every file it
 * left open stayed open on the backend for that backend's whole life. A tmpfs
 * has 32 open-file slots; the 33rd process to exit with a file open made every
 * later open on that mount fail. A released client's files must be handed out
 * for closing, each exactly once. */
static void test_a_released_clients_open_files_are_handed_out_to_close(void) {
    fs_client_table_t table = {0};
    closes_t closes = {0};
    fs_client_state_t* gone = fsmgr_client_get(&table, 7);
    gone->fds[0] = (fsmgr_client_fd_t){.in_use = 1, .backend_endpoint = 40, .backend_fd = 3};
    gone->fds[9] = (fsmgr_client_fd_t){.in_use = 1, .backend_endpoint = 41, .backend_fd = 12};
    release(&table, 7, &closes);

    int seen_40 = 0, seen_41 = 0;
    assert(closes.n == 2u);
    for (uint32_t i = 0; i < closes.n; ++i) {
        seen_40 += (closes.endpoint[i] == 40 && closes.fd[i] == 3);
        seen_41 += (closes.endpoint[i] == 41 && closes.fd[i] == 12);
    }
    assert(seen_40 == 1 && seen_41 == 1);
    /* Released twice (a second hangup): nothing is handed out again. */
    release(&table, 7, &closes);
    assert(closes.n == 2u);
    table_free(&table);
}

/* The files' closes are the backends' business from the release on (induced
 * CLOSEs, fs_manager_link.h), so the slot is free at once: it answers no
 * lookup and is handed to the next client, which starts with no open files. */
static void test_a_released_slot_with_open_files_is_free_at_once(void) {
    fs_client_table_t table = {0};
    closes_t closes = {0};
    fs_client_state_t* gone = fsmgr_client_get(&table, 7);
    snprintf(gone->cwd, sizeof(gone->cwd), "%s", "/wfs/docs");
    gone->fds[2] = (fsmgr_client_fd_t){.in_use = 1, .backend_endpoint = 40, .backend_fd = 3};
    release(&table, 7, &closes);

    assert(fsmgr_client_lookup(&table, 7) == 0);
    assert(!gone->in_use);
    fs_client_state_t* fresh = fsmgr_client_get(&table, 8);
    assert(fresh == gone);
    assert(strcmp(fresh->cwd, "/") == 0);
    assert(!fresh->fds[2].in_use);
    table_free(&table);
}

/* A released client whose backend already took its files away (the backend died
 * or was unmounted, fsmgr_forget_backend_in_clients) has nothing to close. */
static void test_a_forgotten_file_is_not_closed(void) {
    fs_client_table_t table = {0};
    closes_t closes = {0};
    fs_client_state_t* gone = fsmgr_client_get(&table, 7);
    gone->fds[2] = (fsmgr_client_fd_t){.in_use = 1, .backend_endpoint = 40, .backend_fd = 3};
    gone->fds[2].in_use = 0;
    release(&table, 7, &closes);

    assert(closes.n == 0u);
    assert(!gone->in_use);
    table_free(&table);
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_new_client_starts_at_the_root_with_no_open_files),
        WASMOS_TEST_CASE(test_a_context_keeps_one_state),
        WASMOS_TEST_CASE(test_a_released_client_has_no_state),
        WASMOS_TEST_CASE(test_a_released_slot_is_reused),
        WASMOS_TEST_CASE(test_a_reused_slot_carries_nothing_over),
        WASMOS_TEST_CASE(test_a_released_clients_open_files_are_handed_out_to_close),
        WASMOS_TEST_CASE(test_a_released_slot_with_open_files_is_free_at_once),
        WASMOS_TEST_CASE(test_a_forgotten_file_is_not_closed),
        WASMOS_TEST_CASE(test_an_open_file_is_listed_with_its_path),
        WASMOS_TEST_CASE(test_a_reopened_slot_lists_the_new_path_only),
        WASMOS_TEST_CASE(test_a_listing_continues_from_its_cursor),
        WASMOS_TEST_CASE(test_a_released_clients_files_are_not_listed),
        WASMOS_TEST_CASE(test_a_span_too_small_for_one_record_is_refused),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_fs_manager_clients: ok\n");
    return 0;
}

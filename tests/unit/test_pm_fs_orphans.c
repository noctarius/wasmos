/* test_pm_fs_orphans.c -- the process manager's table of fs-manager descriptors
 * it no longer wants (pm_fs_orphans.h): every descriptor handed to it has its
 * CLOSE sent once, when the PM's send gate has a place for it, and an abandoned
 * OPEN that succeeds late is closed too.
 *
 * Regression: 2026-12-02-pm-path-read-fd-leak -- a path read closed its
 * descriptor fire-and-forget and forgot it, so a CLOSE the endpoint refused
 * (queue full) or fs-manager answered with FS_BUSY left it open; and a read that
 * timed out on its OPEN discarded the late answer carrying the new descriptor.
 * Each leak held one of the PM's descriptor slots in fs-manager for good, and
 * once they were spent every spawn by path failed. The timeouts and the full
 * queue cannot be produced on the host; these cases drive the table that owns
 * the descriptors through the same answers.
 *
 * The cases report through assert(); main() prints "ok" only if all ran.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "list.h"
#include "pm_fs_orphans.h"
#include "wasmos_opcodes.h"
#include "wasmos_status.h"

#define FS_EP 7u
#define OTHER_FS_EP 9u

static void table_init(list_t* orphans) {
    assert(list_init(orphans, sizeof(pm_fs_orphan_t), LIST_IMPL_LINKED, 0) == 0);
}

/* A CLOSE waiting for a place at the send gate has not been sent, and is
 * offered on every pass until it is sent once and answered. */
static void test_an_unsent_close_waits_for_a_place(void) {
    list_t orphans;
    table_init(&orphans);

    assert(pm_fs_orphan_close(&orphans, FS_EP, 3) == 0);
    pm_fs_orphan_t* o = pm_fs_orphan_next_unsent(&orphans, FS_EP);
    assert(o && o->fd == 3);
    /* The gate had no free place: nothing was sent, nothing is marked. */
    o = pm_fs_orphan_next_unsent(&orphans, FS_EP);
    assert(o && o->fd == 3);
    pm_fs_orphan_sent(o, 100u);
    assert(pm_fs_orphan_next_unsent(&orphans, FS_EP) == 0);
    assert(pm_fs_orphans_live(&orphans) == 1u);
    assert(pm_fs_orphan_reply(&orphans, 100u, FS_IPC_RESP, 0) == 1);
    assert(pm_fs_orphans_live(&orphans) == 0u);
    list_destroy(&orphans);
}

/* An orphan's CLOSE is sent once: it is an owed message, which a full queue
 * never refuses, so a send that is refused (fs-manager gone, no memory for the
 * record) ends the orphan instead of offering the CLOSE again. */
static void test_a_refused_close_is_not_sent_again(void) {
    list_t orphans;
    table_init(&orphans);

    assert(pm_fs_orphan_close(&orphans, FS_EP, 8) == 0);
    pm_fs_orphan_t* o = pm_fs_orphan_next_unsent(&orphans, FS_EP);
    assert(o && o->fd == 8);
    pm_fs_orphan_send_refused(o);
    assert(pm_fs_orphan_next_unsent(&orphans, FS_EP) == 0);
    assert(pm_fs_orphans_live(&orphans) == 0u);
    list_destroy(&orphans);
}

/* FS_BUSY is final, and fs-manager never paces the process manager, so no
 * answer to its CLOSE is retryable (docs/architecture/33-completion-ports.md,
 * "Plain IPC"): a BUSY answer ends the orphan, and the CLOSE is sent once. */
static void test_a_busy_close_ends_the_orphan(void) {
    list_t orphans;
    table_init(&orphans);

    assert(pm_fs_orphan_close(&orphans, FS_EP, 4) == 0);
    pm_fs_orphan_t* o = pm_fs_orphan_next_unsent(&orphans, FS_EP);
    assert(o && o->fd == 4);
    pm_fs_orphan_sent(o, 200u);
    assert(pm_fs_orphan_reply(&orphans, 200u, FS_IPC_ERROR, WASMOS_ERR_FS_BUSY) == 1);
    assert(pm_fs_orphan_next_unsent(&orphans, FS_EP) == 0);
    assert(pm_fs_orphans_live(&orphans) == 0u);
    /* A second answer under the same id names nothing. */
    assert(pm_fs_orphan_reply(&orphans, 200u, FS_IPC_RESP, 0) == 0);
    list_destroy(&orphans);
}

/* Any refusal ends the orphan: fs-manager will not close that descriptor, and
 * asking again would never stop. */
static void test_a_hard_refusal_ends_the_close(void) {
    list_t orphans;
    table_init(&orphans);

    assert(pm_fs_orphan_close(&orphans, FS_EP, 5) == 0);
    pm_fs_orphan_sent(pm_fs_orphan_next_unsent(&orphans, FS_EP), 300u);
    assert(pm_fs_orphan_reply(&orphans, 300u, FS_IPC_ERROR, WASMOS_ERR_FS_NOT_FOUND) == 1);
    assert(pm_fs_orphans_live(&orphans) == 0u);
    assert(pm_fs_orphan_next_unsent(&orphans, FS_EP) == 0);
    list_destroy(&orphans);
}

/* An OPEN that succeeds after its read gave up produces a descriptor, which is
 * then closed. */
static void test_a_late_successful_open_is_closed(void) {
    list_t orphans;
    table_init(&orphans);

    assert(pm_fs_orphan_open_abandoned(&orphans, FS_EP, 400u) == 0);
    assert(pm_fs_orphan_next_unsent(&orphans, FS_EP) == 0);
    assert(pm_fs_orphan_reply(&orphans, 400u, FS_IPC_RESP, 6) == 1);
    pm_fs_orphan_t* o = pm_fs_orphan_next_unsent(&orphans, FS_EP);
    assert(o && o->fd == 6);
    pm_fs_orphan_sent(o, 401u);
    assert(pm_fs_orphan_reply(&orphans, 401u, FS_IPC_RESP, 0) == 1);
    assert(pm_fs_orphans_live(&orphans) == 0u);
    list_destroy(&orphans);
}

/* An abandoned OPEN that fails leaves nothing to close. */
static void test_a_late_failed_open_ends_the_orphan(void) {
    list_t orphans;
    table_init(&orphans);

    assert(pm_fs_orphan_open_abandoned(&orphans, FS_EP, 500u) == 0);
    assert(pm_fs_orphan_reply(&orphans, 500u, FS_IPC_ERROR, WASMOS_ERR_FS_NOT_FOUND) == 1);
    assert(pm_fs_orphans_live(&orphans) == 0u);
    assert(pm_fs_orphan_next_unsent(&orphans, FS_EP) == 0);
    list_destroy(&orphans);
}

/* A descriptor lives in one fs-manager instance; once the PM's endpoint names
 * another, there is nothing left to close. */
static void test_a_replaced_filesystem_drops_its_orphans(void) {
    list_t orphans;
    table_init(&orphans);

    assert(pm_fs_orphan_close(&orphans, FS_EP, 7) == 0);
    assert(pm_fs_orphan_open_abandoned(&orphans, FS_EP, 600u) == 0);
    assert(pm_fs_orphan_next_unsent(&orphans, OTHER_FS_EP) == 0);
    assert(pm_fs_orphans_live(&orphans) == 0u);
    list_destroy(&orphans);
}

/* Ended records are reused rather than the table growing. */
static void test_records_are_reused(void) {
    list_t orphans;
    list_iter_t it;
    uint32_t records = 0;
    table_init(&orphans);

    for (int32_t fd = 0; fd < 16; ++fd) {
        assert(pm_fs_orphan_close(&orphans, FS_EP, fd) == 0);
        pm_fs_orphan_sent(pm_fs_orphan_next_unsent(&orphans, FS_EP), 700u + (uint32_t)fd);
        assert(pm_fs_orphan_reply(&orphans, 700u + (uint32_t)fd, FS_IPC_RESP, 0) == 1);
    }
    for (void* e = list_first(&orphans, &it); e; e = list_next(&it)) {
        records++;
    }
    assert(records == 1u);
    list_destroy(&orphans);
}

static void test_a_negative_fd_is_refused(void) {
    list_t orphans;
    table_init(&orphans);
    assert(pm_fs_orphan_close(&orphans, FS_EP, -1) == -1);
    assert(pm_fs_orphans_live(&orphans) == 0u);
    list_destroy(&orphans);
}

int main(void) {
    test_an_unsent_close_waits_for_a_place();
    test_a_refused_close_is_not_sent_again();
    test_a_busy_close_ends_the_orphan();
    test_a_hard_refusal_ends_the_close();
    test_a_late_successful_open_is_closed();
    test_a_late_failed_open_ends_the_orphan();
    test_a_replaced_filesystem_drops_its_orphans();
    test_records_are_reused();
    test_a_negative_fd_is_refused();
    printf("test_pm_fs_orphans: ok\n");
    return 0;
}

/* test_klog_backlog.c - kernel log on its way into the vt's console ring
 * (src/kernel/klog_backlog.c).
 *
 * Once the vt owns COM1, kernel log reaches it only as console-ring records.
 * Text from before the ring was registered is not published again. While the
 * ring takes records, everything appended is published, in order and exactly
 * once; when it is full the rest waits, nothing is transmitted around it, and
 * the next drain resumes where the last one stopped. A record ends at the last
 * line end it holds, so a line no longer than a record is never split across
 * two. Kernel log the kmsg ring overwrote before it could be published is
 * replaced by one line saying how many bytes are missing. Kernel log an unlocked
 * writer already transmitted directly is skipped when it is what would be
 * published next, so it is not shown twice; when earlier kernel log is still
 * queued it is published in its place later rather than lost.
 *
 * Regression: #407 -- kernel log that met a full console ring was transmitted
 * on COM1 by the kernel directly, in the middle of the line the vt was writing
 * there.
 *
 * Linked with src/kernel/kmsg.c; the console ring is a fake that takes records
 * until its budget runs out.
 */
#include <stdio.h>
#include <string.h>

#include "klog_backlog.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

/* ---- the fake console ring -------------------------------------------------- */

#define OUT_CAP (3u * KMSG_SIZE)
static char g_out[OUT_CAP];
static uint32_t g_out_len;
static uint32_t g_records;
static int32_t g_budget; /* records still taken; < 0: unlimited */
static int g_split_line; /* a record that ended mid-line had a line end in it */

static int fake_publish(void* user, const char* text, uint32_t len) {
    (void)user;
    if (g_budget == 0 || g_out_len + len > OUT_CAP) {
        return -1;
    }
    if (g_budget > 0) {
        g_budget--;
    }
    if (len > 0u && text[len - 1u] != '\n' && memchr(text, '\n', len) != NULL) {
        g_split_line = 1;
    }
    memcpy(g_out + g_out_len, text, len);
    g_out_len += len;
    g_records++;
    return 0;
}

static kmsg_t g_k;
static klog_backlog_t g_b;

static void reset(int32_t budget) {
    memset(&g_k, 0, sizeof(g_k));
    memset(g_out, 0, sizeof(g_out));
    g_out_len = 0;
    g_records = 0;
    g_budget = budget;
    g_split_line = 0;
}

static int drain(uint32_t record_max) {
    return klog_backlog_drain(&g_b, &g_k, record_max, fake_publish, NULL);
}

/* ---- cases -------------------------------------------------------------------- */

static void test_text_from_before_the_ring_is_not_published_again(void) {
    reset(-1);
    kmsg_append(&g_k, "[boot] before the vt\n");
    klog_backlog_start(&g_b, &g_k);
    kmsg_append(&g_k, "[fs] after\n");
    CHECK(drain(255u) == 1, "caught up");
    CHECK(g_out_len == 11u && memcmp(g_out, "[fs] after\n", 11) == 0, "only what came after");
}

static void test_a_full_ring_holds_the_rest_until_the_next_drain(void) {
    char want[4096];
    uint32_t want_len = 0;
    reset(3);
    klog_backlog_start(&g_b, &g_k);
    for (int i = 0; i < 40; ++i) {
        char line[64];
        int n = snprintf(line, sizeof(line), "[svc] line %02d of the kernel log\n", i);
        kmsg_append(&g_k, line);
        memcpy(want + want_len, line, (size_t)n);
        want_len += (uint32_t)n;
    }
    CHECK(drain(64u) == 0, "a full ring stops the drain");
    CHECK(g_records == 3u, "after the records it took");
    for (int rounds = 0; rounds < 100 && g_out_len < want_len; ++rounds) {
        g_budget = 2;
        (void)drain(64u);
    }
    g_budget = -1;
    CHECK(drain(64u) == 1, "then it catches up");
    CHECK(g_out_len == want_len && memcmp(g_out, want, want_len) == 0,
          "everything, in order and exactly once");
}

static void test_a_line_that_fits_a_record_is_never_split(void) {
    reset(-1);
    klog_backlog_start(&g_b, &g_k);
    kmsg_append(&g_k, "short\n");
    kmsg_append(&g_k, "a line of exactly thirty-two by\n"); /* 32 bytes */
    kmsg_append(&g_k, "x\n");
    kmsg_append(&g_k, "twenty bytes of text\n");
    CHECK(drain(32u) == 1, "caught up");
    CHECK(!g_split_line, "no record ends inside a line it could have held whole");
    CHECK(g_out_len == 6u + 32u + 2u + 21u, "every byte published");
}

static void test_a_line_longer_than_a_record_is_cut_only_where_it_must_be(void) {
    char longline[101];
    memset(longline, 'L', 99);
    longline[99] = '\n';
    longline[100] = '\0';
    reset(-1);
    klog_backlog_start(&g_b, &g_k);
    kmsg_append(&g_k, longline);
    kmsg_append(&g_k, "next\n");
    CHECK(drain(32u) == 1, "caught up");
    CHECK(g_out_len == 105u && memcmp(g_out + 100, "next\n", 5) == 0, "all of it, in order");
}

static void test_a_partial_line_at_the_end_goes_out_and_continues(void) {
    reset(-1);
    klog_backlog_start(&g_b, &g_k);
    kmsg_append(&g_k, "[pm] spawning ");
    CHECK(drain(255u) == 1, "a partial line is published");
    kmsg_append(&g_k, "cli\n");
    CHECK(drain(255u) == 1, "and its rest");
    CHECK(g_out_len == 18u && memcmp(g_out, "[pm] spawning cli\n", 18) == 0, "joined in order");
}

static void test_overwritten_kernel_log_is_reported_not_lost_silently(void) {
    char line[65];
    memset(line, 'k', 63);
    line[63] = '\n';
    line[64] = '\0';
    reset(0); /* the vt drains nothing */
    klog_backlog_start(&g_b, &g_k);
    for (uint32_t i = 0; i < (KMSG_SIZE / 64u) + 10u; ++i) {
        kmsg_append(&g_k, line);
    }
    CHECK(drain(255u) == 0, "nothing goes out while the ring is full");
    g_budget = -1;
    CHECK(drain(255u) == 1, "caught up once the vt drains");
    const char* want = "[kernel log: 640 bytes not shown]\n";
    CHECK(g_out_len > strlen(want) && memcmp(g_out, want, strlen(want)) == 0,
          "the loss is reported first, with its size");
    CHECK(g_out_len == strlen(want) + KMSG_SIZE, "then every retained byte");
}

static void test_text_already_on_com1_is_not_shown_twice(void) {
    reset(-1);
    klog_backlog_start(&g_b, &g_k);
    kmsg_append(&g_k, "[a] queued first\n");
    CHECK(drain(255u) == 1, "caught up");
    const uint64_t start = g_k.next;
    kmsg_append(&g_k, "[panic] direct\n");
    klog_backlog_skip(&g_b, start, g_k.next, 15u);
    kmsg_append(&g_k, "[b] after\n");
    CHECK(drain(255u) == 1, "caught up again");
    CHECK(g_out_len == 17u + 10u && memcmp(g_out + 17, "[b] after\n", 10) == 0,
          "the directly transmitted line is not published again");
}

static void test_text_behind_a_backlog_is_published_not_lost(void) {
    reset(0); /* the ring is full: "[a]" waits */
    klog_backlog_start(&g_b, &g_k);
    kmsg_append(&g_k, "[a] waiting\n");
    CHECK(drain(255u) == 0, "nothing goes out yet");
    const uint64_t start = g_k.next;
    kmsg_append(&g_k, "[panic] direct\n");
    klog_backlog_skip(&g_b, start, g_k.next, 15u);
    g_budget = -1;
    CHECK(drain(255u) == 1, "caught up");
    CHECK(g_out_len == 12u + 15u && memcmp(g_out, "[a] waiting\n[panic] direct\n", 27) == 0,
          "it is published in its place after what was queued before it");
}

static void test_a_skip_never_drops_anothers_line(void) {
    /* Review of #412: an unlocked writer measures its range around its own
     * append without the lock, so a locked append on another CPU can land
     * inside it. Skipping the whole range then dropped that line from the vt
     * although only the unlocked text reached COM1. */
    reset(-1);
    klog_backlog_start(&g_b, &g_k);
    const uint64_t start = g_k.next;
    kmsg_append(&g_k, "[other] a locked line\n"); /* lands inside the range */
    kmsg_append(&g_k, "[panic] direct\n");
    klog_backlog_skip(&g_b, start, g_k.next, 15u);
    CHECK(drain(255u) == 1, "caught up");
    CHECK(g_out_len >= 22u && memcmp(g_out, "[other] a locked line\n", 22) == 0,
          "the other writer's line still reaches the vt");
}

int main(void) {
    test_text_from_before_the_ring_is_not_published_again();
    test_a_full_ring_holds_the_rest_until_the_next_drain();
    test_a_line_that_fits_a_record_is_never_split();
    test_a_line_longer_than_a_record_is_cut_only_where_it_must_be();
    test_a_partial_line_at_the_end_goes_out_and_continues();
    test_overwritten_kernel_log_is_reported_not_lost_silently();
    test_text_already_on_com1_is_not_shown_twice();
    test_text_behind_a_backlog_is_published_not_lost();
    test_a_skip_never_drops_anothers_line();
    if (g_failures != 0) {
        printf("test_klog_backlog: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_klog_backlog: ok\n");
    return 0;
}

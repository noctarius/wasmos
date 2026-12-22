/* test_vt_ttydev.c - the vt's open /dev/tty descriptors
 * (src/services/vt/vt_ttydev.c).
 *
 * A committed byte reaches every descriptor bound to its slot, each with its
 * own queue, and no descriptor of another slot; taking from one leaves the
 * others' bytes. A peek leaves the bytes queued until they are dropped, so an
 * answer that is not sent loses none. A full queue drops the byte. A descriptor is found by its
 * sysfs and stream id together. A slot's hangup makes its descriptors ready
 * (end of file) and stops their input. A new sysfs forgets the descriptors of
 * the old one and keeps its own. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vt_ttydev.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static void commit(vt_ttydevs_t* devs, uint32_t slot, const char* s) {
    for (; *s; ++s) {
        vt_ttydev_commit(devs, slot, (uint8_t)*s);
    }
}

/* Take everything queued on `dev` as a string. */
static const char* take(vt_ttydev_t* dev) {
    static char out[VT_TTYDEV_QUEUE + 1u];
    uint32_t n = vt_ttydev_take(dev, (uint8_t*)out, VT_TTYDEV_QUEUE);
    out[n] = '\0';
    return out;
}

static void test_each_reader_of_a_slot_gets_its_own_copy(void) {
    vt_ttydevs_t devs = {0};
    vt_ttydev_t* a = vt_ttydev_open(&devs, 7, 1u, 1u);
    vt_ttydev_t* b = vt_ttydev_open(&devs, 7, 2u, 1u);
    vt_ttydev_t* other = vt_ttydev_open(&devs, 7, 3u, 2u);
    CHECK(a && b && other, "three descriptors");
    CHECK(!vt_ttydev_ready(a), "nothing to read before input");
    commit(&devs, 1u, "ls\n");
    CHECK(vt_ttydev_ready(a) && vt_ttydev_ready(b), "both readers of slot 1 are ready");
    CHECK(!vt_ttydev_ready(other), "a reader of another slot is not");
    CHECK(strcmp(take(a), "ls\n") == 0, "the first reader has the line");
    CHECK(strcmp(take(b), "ls\n") == 0, "the second has it too");
    CHECK(strcmp(take(a), "") == 0, "taking empties only the taker's queue");
    (void)vt_ttydev_forget_others(&devs, -1);
}

static void test_a_read_takes_at_most_its_length(void) {
    vt_ttydevs_t devs = {0};
    vt_ttydev_t* a = vt_ttydev_open(&devs, 7, 1u, 1u);
    uint8_t out[2];
    commit(&devs, 1u, "abc");
    CHECK(vt_ttydev_take(a, out, 2u) == 2u && out[0] == 'a' && out[1] == 'b', "two bytes");
    CHECK(strcmp(take(a), "c") == 0, "the rest stays queued");
    (void)vt_ttydev_forget_others(&devs, -1);
}

static void test_a_peek_keeps_the_bytes_until_they_are_dropped(void) {
    vt_ttydevs_t devs = {0};
    vt_ttydev_t* a = vt_ttydev_open(&devs, 7, 1u, 1u);
    uint8_t out[8];
    commit(&devs, 1u, "line\n");
    CHECK(vt_ttydev_peek(a, out, sizeof(out)) == 5u && memcmp(out, "line\n", 5) == 0,
          "a peek sees the queued bytes");
    CHECK(vt_ttydev_ready(a) && strcmp(take(a), "line\n") == 0, "and leaves them queued");
    commit(&devs, 1u, "abc");
    vt_ttydev_drop(a, 2u);
    CHECK(strcmp(take(a), "c") == 0, "a drop removes the oldest");
    commit(&devs, 1u, "x");
    vt_ttydev_drop(a, 9u);
    CHECK(!vt_ttydev_ready(a), "a drop past the queue empties it");
    commit(&devs, 1u, "y");
    CHECK(strcmp(take(a), "y") == 0, "and the queue works on");
    (void)vt_ttydev_forget_others(&devs, -1);
}

static void test_a_full_queue_drops_the_byte(void) {
    vt_ttydevs_t devs = {0};
    vt_ttydev_t* a = vt_ttydev_open(&devs, 7, 1u, 1u);
    for (uint32_t i = 0; i < VT_TTYDEV_QUEUE + 10u; ++i) {
        vt_ttydev_commit(&devs, 1u, (uint8_t)('a' + (i % 26u)));
    }
    CHECK(strlen(take(a)) == VT_TTYDEV_QUEUE, "the queue holds its size and no more");
    commit(&devs, 1u, "z");
    CHECK(strcmp(take(a), "z") == 0, "a drained queue takes input again");
    (void)vt_ttydev_forget_others(&devs, -1);
}

static void test_a_descriptor_is_named_by_its_sysfs_and_stream(void) {
    vt_ttydevs_t devs = {0};
    vt_ttydev_t* a = vt_ttydev_open(&devs, 7, 1u, 1u);
    vt_ttydev_t* b = vt_ttydev_open(&devs, 9, 1u, 1u);
    CHECK(vt_ttydev_find(&devs, 7, 1u) == a, "sysfs 7's stream 1");
    CHECK(vt_ttydev_find(&devs, 9, 1u) == b, "sysfs 9's stream 1 is another");
    CHECK(vt_ttydev_find(&devs, 7, 2u) == 0, "no such stream");
    vt_ttydev_close(&devs, a);
    CHECK(vt_ttydev_find(&devs, 7, 1u) == 0, "closed");
    CHECK(vt_ttydev_find(&devs, 9, 1u) == b, "the other stays");
    (void)vt_ttydev_forget_others(&devs, -1);
}

static void test_a_slot_hangup_is_end_of_file(void) {
    vt_ttydevs_t devs = {0};
    vt_ttydev_t* a = vt_ttydev_open(&devs, 7, 1u, 5u);
    vt_ttydev_t* b = vt_ttydev_open(&devs, 7, 2u, 1u);
    commit(&devs, 5u, "x");
    vt_ttydev_hangup_slot(&devs, 5u);
    commit(&devs, 5u, "y");
    CHECK(a->hung_up && !b->hung_up, "only the slot's descriptors hang up");
    CHECK(strcmp(take(a), "x") == 0, "input before the hangup is still read");
    CHECK(vt_ttydev_ready(a), "then the descriptor is ready: end of file");
    CHECK(!vt_ttydev_ready(b), "the other slot's is not");
    (void)vt_ttydev_forget_others(&devs, -1);
}

static void test_a_new_sysfs_forgets_the_old_ones_descriptors(void) {
    vt_ttydevs_t devs = {0};
    (void)vt_ttydev_open(&devs, 7, 1u, 1u);
    (void)vt_ttydev_open(&devs, 7, 2u, 1u);
    vt_ttydev_t* kept = vt_ttydev_open(&devs, 9, 1u, 1u);
    CHECK(vt_ttydev_forget_others(&devs, 9) == 2u, "sysfs 7's two are forgotten");
    CHECK(devs.head == kept && kept->next == 0, "sysfs 9's stays");
    CHECK(vt_ttydev_forget_others(&devs, -1) == 1u, "-1 forgets all");
    CHECK(devs.head == 0, "none left");
}

int main(void) {
    test_each_reader_of_a_slot_gets_its_own_copy();
    test_a_read_takes_at_most_its_length();
    test_a_peek_keeps_the_bytes_until_they_are_dropped();
    test_a_full_queue_drops_the_byte();
    test_a_descriptor_is_named_by_its_sysfs_and_stream();
    test_a_slot_hangup_is_end_of_file();
    test_a_new_sysfs_forgets_the_old_ones_descriptors();
    if (g_failures != 0) {
        printf("test_vt_ttydev: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_ttydev: ok\n");
    return 0;
}

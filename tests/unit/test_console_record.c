/* test_console_record.c - the console-ring record (wasmos_driver_abi.h).
 *
 * The kernel tags every console write with the writer's controlling slot and
 * the vt routes it by that tag. process_t.ctty is 32 bits wide, so a record
 * must carry any 32-bit slot through the ring and back unchanged: a slot above
 * 255 that came back truncated would put one session's output on another
 * slot's screen. Text is taken up to VT_CONSOLE_RECORD_TEXT_MAX bytes per
 * record, and a record of maximal length fits the buffer the vt reads into.
 *
 * Records go through the real ring (wasmos/ringbuf.h), written with
 * vt_console_record_encode as the kernel's console_ring_publish does and read
 * with vt_console_record_slot as the vt's drain does.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/ringbuf.h"
#include "wasmos_driver_abi.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define RING_CAP 4096u
static uint8_t g_region[WASMOS_RINGBUF_HDR_BYTES + RING_CAP] __attribute__((aligned(64)));

static void ring_init(wasmos_ringbuf_t* rb) {
    memset(g_region, 0, sizeof(g_region));
    CHECK(wasmos_ringbuf_init(rb, g_region, (uint32_t)sizeof(g_region), RING_CAP) == 0,
          "ring init");
}

/* Publish one record for `slot` and read it back as the vt does. */
static void round_trip(uint32_t slot, const char* text) {
    wasmos_ringbuf_t rb;
    ring_init(&rb);
    uint8_t record[VT_CONSOLE_RECORD_MAX];
    uint32_t text_len = (uint32_t)strlen(text);
    uint32_t len = vt_console_record_encode(record, slot, text, text_len);
    CHECK(len == VT_CONSOLE_RECORD_SLOT_BYTES + text_len, "record length");
    CHECK(wasmos_ringbuf_write_record(&rb, record, len) >= 0, "write");

    uint8_t got[VT_CONSOLE_RECORD_MAX] = {0};
    uint32_t got_len = 0;
    int32_t n = wasmos_ringbuf_read_record(&rb, got, (uint32_t)sizeof(got), &got_len);
    CHECK(n == (int32_t)len, "read the whole record");
    if (n != (int32_t)len) {
        return;
    }
    CHECK(vt_console_record_slot(got) == slot, "slot survives the ring");
    CHECK(memcmp(&got[VT_CONSOLE_RECORD_SLOT_BYTES], text, text_len) == 0, "text survives");
}

static void test_every_slot_width_round_trips(void) {
    round_trip(VT_CONSOLE_SLOT_KLOG, "kernel log line\n");
    round_trip(1u, "console\n");
    round_trip(255u, "last 8-bit slot\n");
    round_trip(256u, "first slot past one byte\n");
    round_trip(0x12345u, "a pseudo slot\n");
    round_trip(0xFFFFFFFEu, "highest slot an idtable hands out\n");
}

static void test_text_is_capped_per_record(void) {
    char text[VT_CONSOLE_RECORD_TEXT_MAX + 40];
    memset(text, 'a', sizeof(text));
    uint8_t record[VT_CONSOLE_RECORD_MAX];
    uint32_t len = vt_console_record_encode(record, 300u, text, (uint32_t)sizeof(text));
    CHECK(len == VT_CONSOLE_RECORD_MAX, "a long write fills exactly one maximal record");
    CHECK(vt_console_record_slot(record) == 300u, "slot intact beside maximal text");

    wasmos_ringbuf_t rb;
    ring_init(&rb);
    CHECK(wasmos_ringbuf_write_record(&rb, record, len) >= 0, "maximal record fits the ring");
    uint8_t got[VT_CONSOLE_RECORD_MAX] = {0};
    uint32_t got_len = 0;
    CHECK(wasmos_ringbuf_read_record(&rb, got, (uint32_t)sizeof(got), &got_len) == (int32_t)len,
          "maximal record fits the vt's buffer");
}

int main(void) {
    test_every_slot_width_round_trips();
    test_text_is_capped_per_record();
    if (g_failures != 0) {
        printf("test_console_record: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_console_record: ok\n");
    return 0;
}

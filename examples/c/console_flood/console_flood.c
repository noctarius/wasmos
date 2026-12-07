/* console_flood.c - print a numbered burst of console output.
 *
 *   console_flood [count [length [tag [batch]]]]
 *
 * Writes `count` lines (default 2000), each "flood<tag> NNNNN <payload>", then
 * "flood<tag> done", as fast as stdio emits them. The payload is `length`
 * characters (default 36, at most 200) of a repeating alphabet, and `tag` one
 * letter (default none), so two floods running at once can be told apart, and
 * `batch` lines (default 1, at most 4) go out in one write -- with 200-byte
 * payloads, a write of several complete lines larger than one console record. The burst is several
 * times the vt's console ring, so a reader can check that a process's output reaches its terminal
 * whole and in the order it was written however far the writer gets ahead of the vt, and that a
 * line longer than the kernel's 127-byte copy chunk is not cut by another writer's output
 * (tests/test_console_flood.py).
 */
#include <stdint.h>
#include "stdio.h"
#include "wasmos/startup.h"

#define FLOOD_PAYLOAD "abcdefghijklmnopqrstuvwxyz0123456789"

/* The decimal number at *s, advancing *s past it and the spaces before it. */
static uint32_t parse_number(const char** s) {
    uint32_t value = 0;
    while (**s == ' ') {
        (*s)++;
    }
    while (**s >= '0' && **s <= '9') {
        value = value * 10u + (uint32_t)(**s - '0');
        (*s)++;
    }
    return value;
}

#define FLOOD_LENGTH_MAX 200u
#define FLOOD_BATCH_MAX 4u
/* One line: "flood" + tag + " NNNNN " + payload + "\n". */
#define FLOOD_LINE_MAX (5u + 1u + 7u + FLOOD_LENGTH_MAX + 1u)

static char g_batch[FLOOD_BATCH_MAX * FLOOD_LINE_MAX + 1u];

int main(void) {
    char args[48];
    char payload[FLOOD_LENGTH_MAX + 1u];
    char tag[2] = {0, 0};
    args[0] = '\0';
    (void)wasmos_startup_args(args, sizeof(args));
    const char* p = args;
    uint32_t count = parse_number(&p);
    uint32_t length = parse_number(&p);
    while (*p == ' ') {
        p++;
    }
    if (*p >= 'A' && *p <= 'Z') {
        tag[0] = *p;
        p++;
    }
    uint32_t batch = parse_number(&p);
    if (batch == 0 || batch > FLOOD_BATCH_MAX) {
        batch = 1u;
    }
    if (count == 0) {
        count = 2000u;
    }
    if (length == 0 || length > FLOOD_LENGTH_MAX) {
        length = sizeof(FLOOD_PAYLOAD) - 1u;
    }
    for (uint32_t i = 0; i < length; ++i) {
        payload[i] = FLOOD_PAYLOAD[i % (sizeof(FLOOD_PAYLOAD) - 1u)];
    }
    payload[length] = '\0';
    for (uint32_t i = 0; i < count;) {
        uint32_t used = 0;
        for (uint32_t b = 0; b < batch && i < count; ++b, ++i) {
            int n = snprintf(g_batch + used,
                             sizeof(g_batch) - used,
                             "flood%s %05u %s\n",
                             tag,
                             (unsigned)i,
                             payload);
            used += (uint32_t)n;
        }
        (void)putsn(g_batch, used);
    }
    printf("flood%s done\n", tag);
    return 0;
}

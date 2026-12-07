/* console_flood.c - print a numbered burst of console output.
 *
 *   console_flood [count [length [tag]]]
 *
 * Writes `count` lines (default 2000), each "flood<tag> NNNNN <payload>", then
 * "flood<tag> done", as fast as stdio emits them. The payload is `length`
 * characters (default 36, at most 200) of a repeating alphabet, and `tag` one
 * letter (default none), so two floods running at once can be told apart. Each
 * line is one write. The burst is several times the vt's console ring, so a
 * reader can check that a process's output reaches its terminal whole and in
 * the order it was written however far the writer gets ahead of the vt, and
 * that a line longer than the kernel's 127-byte copy chunk is not cut by
 * another writer's output (tests/test_console_flood.py).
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
    for (uint32_t i = 0; i < count; ++i) {
        printf("flood%s %05u %s\n", tag, (unsigned)i, payload);
    }
    printf("flood%s done\n", tag);
    return 0;
}

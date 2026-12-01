/* console_flood.c - print a numbered burst of console output.
 *
 *   console_flood [count]
 *
 * Writes `count` lines (default 2000), each "flood NNNNN <payload>", then
 * "flood done", as fast as stdio emits them. The burst is several times the
 * vt's console ring, so a reader can check that a process's output reaches its
 * terminal whole and in the order it was written however far the writer gets
 * ahead of the vt (tests/test_console_flood.py).
 */
#include <stdint.h>
#include "stdio.h"
#include "wasmos/startup.h"

#define FLOOD_PAYLOAD "abcdefghijklmnopqrstuvwxyz0123456789"

static uint32_t parse_count(const char* s) {
    uint32_t value = 0;
    while (*s == ' ') {
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        value = value * 10u + (uint32_t)(*s - '0');
        s++;
    }
    return value;
}

int main(void) {
    char args[32];
    args[0] = '\0';
    (void)wasmos_startup_args(args, sizeof(args));
    uint32_t count = parse_count(args);
    if (count == 0) {
        count = 2000u;
    }
    for (uint32_t i = 0; i < count; ++i) {
        printf("flood %05u " FLOOD_PAYLOAD "\n", (unsigned)i);
    }
    printf("flood done\n");
    return 0;
}

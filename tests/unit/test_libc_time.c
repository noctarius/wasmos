/* test_libc_time.c - unit tests for the wasmos libc calendar conversions
 * (src/libc/src/time.c: timegm, mktime, gmtime_r, localtime_r), which
 * libcompress's zip dates go through.
 *
 * time.c is compiled on its own with its functions renamed libc_* (tests/unit/
 * BUILD.py), so this file links it beside the host's libc and checks it
 * against the host's own timegm/gmtime_r over dates on both sides of the
 * epoch, across leap days, centuries and 400-year eras. wasmos's struct tm is
 * the first nine members of every host's struct tm, in the same order, and
 * its time_t is 64-bit like an LP64 host's, so the host's struct is passed to
 * the renamed functions as is. */
#define _GNU_SOURCE 1
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "test_shuffle.h"

time_t libc_timegm(struct tm* tm);
time_t libc_mktime(struct tm* tm);
struct tm* libc_gmtime_r(const time_t* t, struct tm* out);
struct tm* libc_localtime_r(const time_t* t, struct tm* out);

/* The nine members C names, compared one by one. */
static int same_tm(const struct tm* a, const struct tm* b) {
    return a->tm_sec == b->tm_sec && a->tm_min == b->tm_min && a->tm_hour == b->tm_hour &&
           a->tm_mday == b->tm_mday && a->tm_mon == b->tm_mon && a->tm_year == b->tm_year &&
           a->tm_wday == b->tm_wday && a->tm_yday == b->tm_yday && a->tm_isdst == b->tm_isdst;
}

/* Known instants: the epoch, the last second before it, a leap day, the first
 * DOS date (1980-01-01), the end of the 32-bit time_t range and after it. */
static int test_known_instants(void) {
    static const struct {
        int64_t t;
        int year, mon, mday, hour, min, sec, wday, yday;
    } k[] = {
        {0, 70, 0, 1, 0, 0, 0, 4, 0},
        {-1, 69, 11, 31, 23, 59, 59, 3, 364},
        {951782400, 100, 1, 29, 0, 0, 0, 2, 59},
        {315532800, 80, 0, 1, 0, 0, 0, 2, 0},
        {2147483647, 138, 0, 19, 3, 14, 7, 2, 18},
        {4102444800, 200, 0, 1, 0, 0, 0, 5, 0},
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        time_t t = (time_t)k[i].t;
        struct tm out;
        memset(&out, 0x55, sizeof(out));
        if (libc_gmtime_r(&t, &out) != &out)
            return __LINE__;
        if (out.tm_year != k[i].year || out.tm_mon != k[i].mon || out.tm_mday != k[i].mday ||
            out.tm_hour != k[i].hour || out.tm_min != k[i].min || out.tm_sec != k[i].sec ||
            out.tm_wday != k[i].wday || out.tm_yday != k[i].yday || out.tm_isdst != 0)
            return __LINE__;
        if (libc_timegm(&out) != t)
            return __LINE__;
    }
    return 0;
}

/* Every day from 1600 to 2400 at a varying second agrees with the host's
 * gmtime_r, and timegm inverts gmtime_r. (macOS's timegm refuses years before
 * 1900, so the host's is not asked.) */
static int test_agrees_with_host(void) {
    const int64_t first = -11676096000LL; /* 1600-01-01 */
    const int64_t last = 13569465600LL;   /* 2400-01-01 */
    for (int64_t t = first; t < last; t += 86400 + 7) {
        time_t tt = (time_t)t;
        struct tm mine, host;
        memset(&mine, 0, sizeof(mine));
        memset(&host, 0, sizeof(host));
        if (!libc_gmtime_r(&tt, &mine) || !gmtime_r(&tt, &host))
            return __LINE__;
        host.tm_isdst = 0;
        if (!same_tm(&mine, &host))
            return __LINE__;
        if (libc_timegm(&mine) != tt)
            return __LINE__;
    }
    return 0;
}

/* Members outside their ranges carry into the next unit and are written back
 * normalized, as the host's timegm does (from 1900 on, which macOS's takes). */
static int test_normalizes(void) {
    static const int k[][6] = {
        /* year, mon, mday, hour, min, sec */
        {124, 12, 1, 0, 0, 0},     /* month 12: January of the next year */
        {124, 2, 0, 0, 0, 0},      /* day 0: the last of February 2024 */
        {124, -1, 31, 0, 0, 0},    /* month -1: December of the year before */
        {123, 0, 1, 0, 0, -1},     /* second -1: the last of the year before */
        {100, 1, 29, 47, 120, 61}, /* hours, minutes and seconds past their ranges */
        {70, 0, 1, -24, 0, 0},     /* a day before the epoch */
        {0, 0, 60, 0, 0, 0},       /* January 60th 1900: March 1st, 1900 has no leap day */
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        struct tm mine, host;
        memset(&mine, 0, sizeof(mine));
        mine.tm_year = k[i][0];
        mine.tm_mon = k[i][1];
        mine.tm_mday = k[i][2];
        mine.tm_hour = k[i][3];
        mine.tm_min = k[i][4];
        mine.tm_sec = k[i][5];
        host = mine;
        time_t a = libc_timegm(&mine);
        time_t b = timegm(&host);
        host.tm_isdst = 0;
        if (a != b || !same_tm(&mine, &host))
            return __LINE__;
    }
    return 0;
}

/* Local time is UTC: mktime is timegm and localtime_r is gmtime_r, whatever
 * tm_isdst says on input. */
static int test_local_is_utc(void) {
    struct tm a, b;
    memset(&a, 0, sizeof(a));
    a.tm_year = 125;
    a.tm_mon = 6;
    a.tm_mday = 14;
    a.tm_hour = 12;
    a.tm_isdst = 1;
    b = a;
    b.tm_isdst = 0;
    if (libc_mktime(&a) != libc_timegm(&b) || !same_tm(&a, &b) || a.tm_isdst != 0)
        return __LINE__;
    time_t t = 1700000000;
    struct tm l, g;
    if (!libc_localtime_r(&t, &l) || !libc_gmtime_r(&t, &g) || !same_tm(&l, &g))
        return __LINE__;
    return 0;
}

/* NULL arguments and a year past an int are refused, leaving the output as it
 * was. */
static int test_refusals(void) {
    struct tm out;
    time_t t = 0;
    if (libc_gmtime_r(NULL, &out) != NULL || libc_gmtime_r(&t, NULL) != NULL)
        return __LINE__;
    if (libc_timegm(NULL) != (time_t)-1)
        return __LINE__;
    time_t huge = (time_t)INT64_MAX;
    memset(&out, 0x55, sizeof(out));
    struct tm before = out;
    if (libc_gmtime_r(&huge, &out) != NULL || memcmp(&out, &before, sizeof(out)) != 0)
        return __LINE__;
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_known_instants),
        WASMOS_TEST_CASE(test_agrees_with_host),
        WASMOS_TEST_CASE(test_normalizes),
        WASMOS_TEST_CASE(test_local_is_utc),
        WASMOS_TEST_CASE(test_refusals),
    };
    return wasmos_test_run_all(cases, sizeof(cases) / sizeof(cases[0]));
}

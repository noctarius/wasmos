/* time.c - Calendar time conversions (time.h): the proleptic Gregorian
 * calendar in UTC, with no time zone and no clock.
 *
 * Days and civil dates convert with Howard Hinnant's days_from_civil /
 * civil_from_days algorithms ("chrono-Compatible Low-Level Date Algorithms"),
 * which count in 400-year eras of 146097 days with March as the first month,
 * so leap days fall at the end of a year and need no table. */
#include "time.h"

#include <stdint.h>

#define LIBC_SECS_PER_DAY 86400
/* Days from 0000-03-01 to 1970-01-01. */
#define LIBC_EPOCH_DAYS 719468
#define LIBC_DAYS_PER_ERA 146097

/* Floor division and its non-negative remainder, for counts that may be
 * negative (dates before 1970, members below their ranges). */
static int64_t libc_floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

static int64_t libc_floor_mod(int64_t a, int64_t b) {
    return a - libc_floor_div(a, b) * b;
}

/* Days since 1970-01-01 of year `y`, month `m` (1..12), day `d` (1..31). */
static int64_t libc_days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    int64_t era = libc_floor_div(y, 400);
    int64_t yoe = y - era * 400;                                   /* 0..399 */
    int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1; /* 0..365 */
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;           /* 0..146096 */
    return era * LIBC_DAYS_PER_ERA + doe - LIBC_EPOCH_DAYS;
}

/* The civil date of `days` since 1970-01-01. */
static void libc_civil_from_days(int64_t days, int64_t* y, int* m, int* d) {
    days += LIBC_EPOCH_DAYS;
    int64_t era = libc_floor_div(days, LIBC_DAYS_PER_ERA);
    int64_t doe = days - era * LIBC_DAYS_PER_ERA;                        /* 0..146096 */
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; /* 0..399 */
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);               /* 0..365 */
    int64_t mp = (5 * doy + 2) / 153;                                    /* 0..11 */
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = yoe + era * 400 + (*m <= 2);
}

/* Fills *out from `t`; 0, or -1 when the year does not fit in an int. */
static int libc_break_down(time_t t, struct tm* out) {
    int64_t days = libc_floor_div(t, LIBC_SECS_PER_DAY);
    int64_t secs = libc_floor_mod(t, LIBC_SECS_PER_DAY);
    int64_t year;
    int mon, mday;
    libc_civil_from_days(days, &year, &mon, &mday);
    if (year - 1900 > INT32_MAX || year - 1900 < INT32_MIN) {
        return -1;
    }
    out->tm_sec = (int)(secs % 60);
    out->tm_min = (int)(secs / 60 % 60);
    out->tm_hour = (int)(secs / 3600);
    out->tm_mday = mday;
    out->tm_mon = mon - 1;
    out->tm_year = (int)(year - 1900);
    /* 1970-01-01 was a Thursday. */
    out->tm_wday = (int)libc_floor_mod(days + 4, 7);
    out->tm_yday = (int)(days - libc_days_from_civil(year, 1, 1));
    out->tm_isdst = 0;
    return 0;
}

time_t timegm(struct tm* tm) {
    if (!tm) {
        return (time_t)-1;
    }
    /* Every member is an int, so these sums stay far inside int64_t. */
    int64_t mon = tm->tm_mon;
    int64_t year = (int64_t)tm->tm_year + 1900 + libc_floor_div(mon, 12);
    mon = libc_floor_mod(mon, 12);
    int64_t days = libc_days_from_civil(year, mon + 1, 1) + (int64_t)tm->tm_mday - 1;
    int64_t t = days * LIBC_SECS_PER_DAY + (int64_t)tm->tm_hour * 3600 + (int64_t)tm->tm_min * 60 +
                (int64_t)tm->tm_sec;
    struct tm norm;
    if (libc_break_down(t, &norm) != 0) {
        return (time_t)-1;
    }
    *tm = norm;
    return t;
}

time_t mktime(struct tm* tm) {
    return timegm(tm);
}

struct tm* gmtime_r(const time_t* t, struct tm* out) {
    if (!t || !out) {
        return NULL;
    }
    struct tm res;
    if (libc_break_down(*t, &res) != 0) {
        return NULL;
    }
    *out = res;
    return out;
}

struct tm* localtime_r(const time_t* t, struct tm* out) {
    return gmtime_r(t, out);
}

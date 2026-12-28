/* time.h - Calendar time conversions for WASM libc (C11 7.27, POSIX
 * gmtime_r/localtime_r, and timegm).
 *
 * WASMOS keeps no time zone: local time is UTC, so mktime and timegm agree,
 * localtime_r and gmtime_r agree, and tm_isdst is always 0 on output and
 * ignored on input. The library reads no clock: time(), clock() and
 * clock_gettime() are not declared. */
#ifndef WASMOS_LIBC_TIME_H
#define WASMOS_LIBC_TIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Seconds since 1970-01-01 00:00:00 UTC, leap seconds not counted (POSIX
 * "Seconds Since the Epoch"). 64-bit, as on every other wasm32 C library. */
typedef int64_t time_t;

/* A broken-down calendar time, in the members and units C11 7.27.1 names:
 * tm_year counts from 1900, tm_mon from 0 (January), tm_wday from 0 (Sunday),
 * tm_yday from 0 (January 1st). */
struct tm {
    int tm_sec;   /* 0..60 */
    int tm_min;   /* 0..59 */
    int tm_hour;  /* 0..23 */
    int tm_mday;  /* 1..31 */
    int tm_mon;   /* 0..11 */
    int tm_year;  /* years since 1900 */
    int tm_wday;  /* 0..6, Sunday first */
    int tm_yday;  /* 0..365 */
    int tm_isdst; /* always 0: there is no daylight saving time */
};

/* The time `tm` names as UTC. Members outside their ranges are carried into
 * the next larger unit (C11 7.27.2.3: tm_mon 12 is January of the next year,
 * tm_mday 0 the last day of the previous month), and *tm is rewritten
 * normalized, tm_wday and tm_yday filled in and tm_isdst 0. Returns
 * (time_t)-1, leaving *tm unchanged, when the result does not fit in an int
 * year. */
time_t timegm(struct tm* tm);

/* timegm: local time is UTC. */
time_t mktime(struct tm* tm);

/* Breaks *t down into *out as UTC and returns `out`, or NULL when the year
 * does not fit in an int (or `t` or `out` is NULL). */
struct tm* gmtime_r(const time_t* t, struct tm* out);

/* gmtime_r: local time is UTC. */
struct tm* localtime_r(const time_t* t, struct tm* out);

#ifdef __cplusplus
}
#endif

#endif

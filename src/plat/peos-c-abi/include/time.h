/* libc (docs/libs/LIBC.md 6): <time.h>. Time is the kernel's wall clock (UTC) and
 * its monotonic clock; local time is TZ's POSIX rule (docs/services/TIME.md Z7; UTC
 * without one). While the wall clock is unset (os_wall_now 0) time() is 0,
 * the epoch. gmtime and localtime keep their result per thread; their _r
 * forms and timegm are C23's. clock_gettime, nanosleep and tzset are
 * libcompat's (POSIX). */
#ifndef _TIME_H
#define _TIME_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>

#define CLOCKS_PER_SEC   1000000L
#define TIME_UTC         1

#ifndef __libc_time_t_defined
#define __libc_time_t_defined
typedef long time_t;
typedef long clock_t;
#endif

struct tm {
    int tm_sec, tm_min, tm_hour;            /* 0-60, 0-59, 0-23 */
    int tm_mday, tm_mon, tm_year;           /* 1-31, 0-11, years since 1900 */
    int tm_wday, tm_yday, tm_isdst;         /* 0-6 (Sunday 0), 0-365, daylight time (gmtime: 0) */
    long tm_gmtoff;                         /* ours: seconds east of UTC (gmtime: 0) */
    const char *tm_zone;                    /* ours: the abbreviation, EEST (gmtime: "UTC") */
};

struct timespec {
    time_t tv_sec;
    long tv_nsec;
};

time_t time(time_t *out);
clock_t clock(void);
double difftime(time_t a, time_t b);
time_t mktime(struct tm *tm);
time_t timegm(struct tm *tm);
struct tm *gmtime(const time_t *t);
struct tm *gmtime_r(const time_t *t, struct tm *out);
struct tm *localtime(const time_t *t);
struct tm *localtime_r(const time_t *t, struct tm *out);
int timespec_get(struct timespec *ts, int base);
size_t strftime(char *__restrict s, size_t max, const char *__restrict format, const struct tm *__restrict tm);

#ifdef __cplusplus
}
#endif

#endif

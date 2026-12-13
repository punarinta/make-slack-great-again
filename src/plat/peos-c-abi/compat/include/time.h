/* libcompat (docs/libs/LIBCOMPAT.md): <time.h> is libc's and POSIX's clocks,
 * nanosleep and tzset (localtime reads TZ by itself: tzset does nothing). */
#include_next <time.h>

#ifndef _LIBCOMPAT_TIME_H
#define _LIBCOMPAT_TIME_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

#define CLOCK_REALTIME   0
#define CLOCK_MONOTONIC  1

int clock_gettime(clockid_t clock, struct timespec *ts);
int nanosleep(const struct timespec *req, struct timespec *rem);
void tzset(void);

#ifdef __cplusplus
}
#endif

#endif

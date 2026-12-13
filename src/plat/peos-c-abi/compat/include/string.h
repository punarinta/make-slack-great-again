/* libcompat (docs/libs/LIBCOMPAT.md): <string.h> is libc's and POSIX's and GNU's
 * memrchr, strnlen, stpcpy and <strings.h>'s case-blind comparisons. */
#include_next <string.h>

#ifndef _LIBCOMPAT_STRING_H
#define _LIBCOMPAT_STRING_H

#ifdef __cplusplus
extern "C" {
#endif

void *memrchr(const void *s, int c, size_t n);
size_t strnlen(const char *s, size_t max);
char *stpcpy(char *__restrict d, const char *__restrict s);
int strcasecmp(const char *a, const char *b);
int strncasecmp(const char *a, const char *b, size_t n);
int strerror_r(int err, char *buf, size_t n);

#ifdef __cplusplus
}
#endif

#endif

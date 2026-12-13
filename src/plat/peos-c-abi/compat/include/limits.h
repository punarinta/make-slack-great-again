/* libcompat (docs/libs/LIBCOMPAT.md): <limits.h> is libc's and POSIX's sizes. */
#include_next <limits.h>

#ifndef _LIBCOMPAT_LIMITS_H
#define _LIBCOMPAT_LIMITS_H

#define SSIZE_MAX  LONG_MAX
/* Paths libc reaches (file.h FILE_PATH_MAX, the NUL included). */
#define PATH_MAX   1040
#define NAME_MAX   255

#endif

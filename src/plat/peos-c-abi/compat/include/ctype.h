/* libcompat (docs/libs/LIBCOMPAT.md): <ctype.h> is libc's and POSIX's isascii. */
#include_next <ctype.h>

#ifndef _LIBCOMPAT_CTYPE_H
#define _LIBCOMPAT_CTYPE_H

#ifdef __cplusplus
extern "C" {
#endif

int isascii(int c);

#ifdef __cplusplus
}
#endif

#endif

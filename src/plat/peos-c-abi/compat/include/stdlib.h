/* libcompat (docs/libs/LIBCOMPAT.md): <stdlib.h> is libc's and POSIX's setenv,
 * unsetenv, realpath (over libc's env_set, env_unset, file_path) and posix_memalign
 * (libc's aligned_alloc). */
#include_next <stdlib.h>

#ifndef _LIBCOMPAT_STDLIB_H
#define _LIBCOMPAT_STDLIB_H

#ifdef __cplusplus
extern "C" {
#endif

int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
char *realpath(const char *path, char *resolved);
int posix_memalign(void **out, size_t align, size_t size);

#ifdef __cplusplus
}
#endif

#endif

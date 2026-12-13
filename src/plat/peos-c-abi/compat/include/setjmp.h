/* libcompat (docs/libs/LIBCOMPAT.md): <setjmp.h> is libc's and POSIX's names for
 * it: there are no signals, so sigsetjmp is setjmp. */
#include_next <setjmp.h>

#ifndef _LIBCOMPAT_SETJMP_H
#define _LIBCOMPAT_SETJMP_H

#ifdef __cplusplus
extern "C" {
#endif

typedef jmp_buf sigjmp_buf;
#define _setjmp(env)          setjmp(env)
#define _longjmp(env, v)      longjmp(env, v)
#define sigsetjmp(env, save)  setjmp(env)
#define siglongjmp(env, v)    longjmp(env, v)

#ifdef __cplusplus
}
#endif

#endif

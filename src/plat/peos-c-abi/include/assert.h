/* libc (docs/libs/LIBC.md): <assert.h>. A failed assertion writes the expression,
 * file, line and function to stderr and aborts. Included again, it follows
 * the NDEBUG of that moment, as C says. */
#undef assert

#ifdef NDEBUG
#define assert(x) ((void)0)
#else
#ifdef __cplusplus
extern "C"
#endif
__attribute__((__noreturn__)) void __libc_assert_fail(const char *expr, const char *file, int line,
                                                    const char *func);
#define assert(x) ((x) ? (void)0 : __libc_assert_fail(#x, __FILE__, __LINE__, __func__))
#endif

#ifndef _ASSERT_H
#define _ASSERT_H
#ifndef __cplusplus
#define static_assert _Static_assert
#endif
#endif

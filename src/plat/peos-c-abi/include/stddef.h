/* libc (docs/libs/LIBC.md): <stddef.h>, for gcc and pecc alike (both define the
 * __*_TYPE__ macros). x86-64, LP64. In C++ wchar_t is a keyword and NULL
 * is __null (clang's and gcc's null pointer constant). */
#ifndef _STDDEF_H
#define _STDDEF_H

#ifdef __cplusplus
extern "C" {
#endif

typedef __SIZE_TYPE__ size_t;
typedef __PTRDIFF_TYPE__ ptrdiff_t;
#ifndef __cplusplus
typedef __WCHAR_TYPE__ wchar_t;
#endif
typedef struct { long long __ll; long double __ld; } max_align_t;

#ifndef NULL
#ifdef __cplusplus
#define NULL __null
#else
#define NULL ((void *)0)
#endif
#endif

#undef offsetof
#define offsetof(type, field) __builtin_offsetof(type, field)

#ifdef __cplusplus
}
#endif

#endif

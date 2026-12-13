/* libc (docs/libs/LIBC.md): <stdarg.h>. gcc and pecc both have these builtins. */
#ifndef _STDARG_H
#define _STDARG_H

typedef __builtin_va_list va_list;
typedef __builtin_va_list __gnuc_va_list;
#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_arg(ap, type)   __builtin_va_arg(ap, type)
#define va_copy(d, s)      __builtin_va_copy(d, s)
#define va_end(ap)         __builtin_va_end(ap)
#define __va_copy(d, s)    __builtin_va_copy(d, s)

#endif

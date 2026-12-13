/* libc (docs/libs/LIBC.md 6): <uchar.h>, its types only: mbstate_t (C++'s
 * library names it in std::char_traits and std::fpos, and finds it here),
 * char8_t, char16_t, char32_t (keywords in C++). No conversion functions
 * (mbrtoc8, mbrtoc16, mbrtoc32 and their inverses): there is one locale,
 * "C", single-byte (MB_CUR_MAX 1), and no wide characters (section 8). */
#ifndef _UCHAR_H
#define _UCHAR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the state of a conversion between multibyte and wide characters; all
 * zeros is the initial state */
typedef struct { unsigned __opaque[2]; } mbstate_t;

#ifndef __cplusplus
typedef unsigned char char8_t;
typedef uint_least16_t char16_t;
typedef uint_least32_t char32_t;
#endif

#ifdef __cplusplus
}
#endif

#endif

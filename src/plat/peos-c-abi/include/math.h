/* libc (docs/libs/LIBC.md 5): <math.h>: exact operations on the
 * representation (ldexp, frexp, modf, fabs, floor, ceil, trunc, round and
 * their float forms), the classification macros, and analysis:
 * exponentials, logarithms, powers, trigonometry (libm.c); C99's rest of the
 * rounding, the representation and the remainders, exact (math.c, math_x87.S).
 * No fma, erf, gamma or long double analysis. */
#ifndef _MATH_H
#define _MATH_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __PECC__
/* pecc has these builtins only for some targets; its constants overflow to
 * infinity, and it folds 0/0 to x86's default NaN, which has the sign bit
 * set: negated, the NaN gcc's builtin gives */
#define HUGE_VAL   1e500
#define HUGE_VALF  1e50f
#define HUGE_VALL  1e5000L
#define INFINITY   1e50f
#define NAN        (-(0.0f / 0.0f))
#else
#define HUGE_VAL   __builtin_huge_val()
#define HUGE_VALF  __builtin_huge_valf()
#define HUGE_VALL  __builtin_huge_vall()
#define INFINITY   __builtin_huge_valf()
#define NAN        __builtin_nanf("")
#endif

/* POSIX's constants */
#define M_E        2.7182818284590452354
#define M_LOG2E    1.4426950408889634074
#define M_LOG10E   0.43429448190325182765
#define M_LN2      0.69314718055994530942
#define M_LN10     2.30258509299404568402
#define M_PI       3.14159265358979323846
#define M_PI_2     1.57079632679489661923
#define M_PI_4     0.78539816339744830962
#define M_1_PI     0.31830988618379067154
#define M_2_PI     0.63661977236758134308
#define M_2_SQRTPI 1.12837916709551257390
#define M_SQRT2    1.41421356237309504880
#define M_SQRT1_2  0.70710678118654752440

#define FP_NAN       0
#define FP_INFINITE  1
#define FP_ZERO      2
#define FP_SUBNORMAL 3
#define FP_NORMAL    4

int __libc_fpclassify(long double x);
#define fpclassify(x) __libc_fpclassify((long double)(x))
#if defined __PECC__ || defined __GNUC__ || defined __clang__
/* comparisons of the value with itself, no call (PECC.md 13) */
#define isnan(x)      __builtin_isnan(x)
#define isinf(x)      __builtin_isinf(x)
#define isfinite(x)   __builtin_isfinite(x)
#else
#define isnan(x)      (fpclassify(x) == FP_NAN)
#define isinf(x)      (fpclassify(x) == FP_INFINITE)
#define isfinite(x)   (fpclassify(x) > FP_INFINITE)
#endif
#define isnormal(x)   (fpclassify(x) == FP_NORMAL)
int __libc_signbit(long double x);
#define signbit(x)    __libc_signbit((long double)(x))

double ldexp(double x, int e);
float ldexpf(float x, int e);
long double ldexpl(long double x, int e);
double scalbn(double x, int e);
long double scalbnl(long double x, int e);
double frexp(double x, int *e);
long double frexpl(long double x, int *e);
double modf(double x, double *ip);
double fabs(double x);
float fabsf(float x);
long double fabsl(long double x);
double floor(double x);
double ceil(double x);
double trunc(double x);
double round(double x);
float floorf(float x);
float ceilf(float x);
float truncf(float x);
float roundf(float x);
/* analysis (libm.c): within 1 ulp (sin, cos, tan exact in their reduction
 * for |x| < 2^30) */
double sqrt(double x);
double exp(double x);
double exp2(double x);
double log(double x);
double log2(double x);
double log10(double x);
double pow(double x, double y);
double sin(double x);
double cos(double x);
double tan(double x);
double asin(double x);
double acos(double x);
double atan(double x);
double atan2(double y, double x);
double hypot(double x, double y);
double fmod(double x, double y);
/* near 0 without cancelling, the hyperbolic functions and their inverses,
 * the cube root (fdlibm's methods: libm.c) */
double expm1(double x);
double log1p(double x);
double sinh(double x);
double cosh(double x);
double tanh(double x);
double asinh(double x);
double acosh(double x);
double atanh(double x);
double cbrt(double x);
double fmin(double x, double y);
double fmax(double x, double y);
double rint(double x);
long lrint(double x);
/* rint's (no floating-point exceptions here: the same) */
double nearbyint(double x);
long long llrint(double x);
long lround(double x);
float sqrtf(float x);
float expf(float x);
float exp2f(float x);
float logf(float x);
float log2f(float x);
float log10f(float x);
float powf(float x, float y);
float sinf(float x);
float cosf(float x);
float tanf(float x);
float asinf(float x);
float acosf(float x);
float atanf(float x);
float atan2f(float y, float x);
float hypotf(float x, float y);
float fmodf(float x, float y);
float fminf(float x, float y);
float fmaxf(float x, float y);
float rintf(float x);
long lrintf(float x);
float nearbyintf(float x);
long long llrintf(float x);
long lroundf(float x);
double copysign(double x, double y);
float copysignf(float x, float y);

/* C99's rest of the rounding, the representation and the remainders,
 * exact (math.c; math_x87.S: the x87's fprem, fprem1, frndint, fsqrt) */
typedef float float_t;                 /* FLT_EVAL_METHOD 0: SSE */
typedef double double_t;
#define FP_ILOGB0   (-2147483647 - 1)
#define FP_ILOGBNAN (-2147483647 - 1)
long long llround(double x);
long long llroundf(float x);
long lroundl(long double x);
long long llroundl(long double x);
long double truncl(long double x);
long double floorl(long double x);
long double ceill(long double x);
long double roundl(long double x);
long double rintl(long double x);
long double nearbyintl(long double x);
long lrintl(long double x);
long long llrintl(long double x);
float modff(float x, float *ip);
long double modfl(long double x, long double *ip);
long double copysignl(long double x, long double y);
float frexpf(float x, int *e);
float scalbnf(float x, int e);
double scalbln(double x, long e);
float scalblnf(float x, long e);
long double scalblnl(long double x, long e);
int ilogb(double x);
int ilogbf(float x);
int ilogbl(long double x);
double logb(double x);
float logbf(float x);
long double logbl(long double x);
double nextafter(double x, double y);
float nextafterf(float x, float y);
long double nextafterl(long double x, long double y);
double nexttoward(double x, long double y);
float nexttowardf(float x, long double y);
long double nexttowardl(long double x, long double y);
double nan(const char *tag);
float nanf(const char *tag);
long double nanl(const char *tag);
double fdim(double x, double y);
float fdimf(float x, float y);
long double fdiml(long double x, long double y);
long double fminl(long double x, long double y);
long double fmaxl(long double x, long double y);
long double fmodl(long double x, long double y);
double remainder(double x, double y);
float remainderf(float x, float y);
long double remainderl(long double x, long double y);
double remquo(double x, double y, int *quo);
float remquof(float x, float y, int *quo);
long double remquol(long double x, long double y, int *quo);
long double sqrtl(long double x);
/* the x87's fpatan (math_x87.S): within 1 ulp */
long double atan2l(long double y, long double x);
long double atanl(long double x);
/* the float forms of expm1 ... cbrt (libm.c: the double one, rounded once) */
float expm1f(float x);
float log1pf(float x);
float sinhf(float x);
float coshf(float x);
float tanhf(float x);
float asinhf(float x);
float acoshf(float x);
float atanhf(float x);
float cbrtf(float x);

/* the quiet comparisons: false, and no invalid operation, when either is
 * NaN; each argument evaluated once */
#if defined __GNUC__ && !defined __PECC__
#define isgreater(x, y)      __builtin_isgreater(x, y)
#define isgreaterequal(x, y) __builtin_isgreaterequal(x, y)
#define isless(x, y)         __builtin_isless(x, y)
#define islessequal(x, y)    __builtin_islessequal(x, y)
#define islessgreater(x, y)  __builtin_islessgreater(x, y)
#define isunordered(x, y)    __builtin_isunordered(x, y)
#else
static inline int __libc_unord(long double x, long double y) { return x != x || y != y; }
static inline int __libc_gt(long double x, long double y) { return !__libc_unord(x, y) && x > y; }
static inline int __libc_ge(long double x, long double y) { return !__libc_unord(x, y) && x >= y; }
static inline int __libc_lt(long double x, long double y) { return !__libc_unord(x, y) && x < y; }
static inline int __libc_le(long double x, long double y) { return !__libc_unord(x, y) && x <= y; }
static inline int __libc_lg(long double x, long double y) { return !__libc_unord(x, y) && x != y; }
#define isgreater(x, y)      __libc_gt((long double)(x), (long double)(y))
#define isgreaterequal(x, y) __libc_ge((long double)(x), (long double)(y))
#define isless(x, y)         __libc_lt((long double)(x), (long double)(y))
#define islessequal(x, y)    __libc_le((long double)(x), (long double)(y))
#define islessgreater(x, y)  __libc_lg((long double)(x), (long double)(y))
#define isunordered(x, y)    __libc_unord((long double)(x), (long double)(y))
#endif

#ifdef __cplusplus
}
#endif

#endif

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Doubles are worked out in software; floats, by the processor, are many times faster.
#ifndef SOS_MATH_H
#define SOS_MATH_H

#define HUGE_VAL __builtin_inf()
#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")

typedef float float_t;
typedef double double_t;

double sin(double x), cos(double x), tan(double x), asin(double x), acos(double x), atan(double x);
double sinh(double x), cosh(double x), tanh(double x), asinh(double x), acosh(double x), atanh(double x);
double exp(double x), exp2(double x), expm1(double x), log(double x), log2(double x), log10(double x);
double log1p(double x), sqrt(double x), cbrt(double x), rint(double x), nearbyint(double x), fabs(double x);
double floor(double x), trunc(double x), ceil(double x), round(double x);
double atan2(double x, double y), pow(double x, double y), hypot(double x, double y), fmod(double x, double y);
double remainder(double x, double y), fmin(double x, double y), fmax(double x, double y);
double fdim(double x, double y), copysign(double x, double y);
double ldexp(double x, int n), scalbn(double x, int n), frexp(double x, int *n), modf(double x, double *whole);
double remquo(double x, double y, int *quotient);
int ilogb(double x), ilogbf(float x), ilogbl(long double x);
// A long double is a double here.
long double fabsl(long double x), fmaxl(long double x, long double y), fminl(long double x, long double y);
long double copysignl(long double x, long double y), fmodl(long double x, long double y);
long double ldexpl(long double x, int n), scalbnl(long double x, int n), frexpl(long double x, int *n);
long lround(double x), lrint(double x);

float sinf(float x), cosf(float x), tanf(float x), asinf(float x), acosf(float x), atanf(float x);
float sinhf(float x), coshf(float x), tanhf(float x), asinhf(float x), acoshf(float x), atanhf(float x);
float expf(float x), exp2f(float x), expm1f(float x), logf(float x), log2f(float x), log10f(float x);
float log1pf(float x), sqrtf(float x), cbrtf(float x), rintf(float x), nearbyintf(float x), fabsf(float x);
float floorf(float x), truncf(float x), ceilf(float x), roundf(float x);
float atan2f(float x, float y), powf(float x, float y), hypotf(float x, float y), fmodf(float x, float y);
float remainderf(float x, float y), fminf(float x, float y), fmaxf(float x, float y), fdimf(float x, float y);
float copysignf(float x, float y);
float ldexpf(float x, int n), scalbnf(float x, int n), frexpf(float x, int *n), modff(float x, float *whole);
float remquof(float x, float y, int *quotient);
long lroundf(float x), lrintf(float x);

int __sos_isnan(double x), __sos_isinf(double x), __sos_isfinite(double x), __sos_signbit(double x);
#define isnan(x) __sos_isnan(x)
#define isinf(x) __sos_isinf(x)
#define isfinite(x) __sos_isfinite(x)
#define signbit(x) __sos_signbit(x)

#define FP_NAN 0
#define FP_INFINITE 1
#define FP_ZERO 2
#define FP_SUBNORMAL 3
#define FP_NORMAL 4
#define FP_ILOGB0 (-2147483647 - 1)
#define FP_ILOGBNAN FP_ILOGB0
#define fpclassify(x) __sos_fpclassify(x, sizeof(x) == sizeof(float))
int __sos_fpclassify(double x, int is_float);

#define M_E 2.7182818284590452354
#define M_LOG2E 1.4426950408889634074
#define M_LOG10E 0.43429448190325182765
#define M_LN2 0.69314718055994530942
#define M_LN10 2.30258509299404568402
#define M_PI 3.14159265358979323846
#define M_PI_2 1.57079632679489661923
#define M_PI_4 0.78539816339744830962
#define M_1_PI 0.31830988618379067154
#define M_2_PI 0.63661977236758134308
#define M_2_SQRTPI 1.12837916709551257390
#define M_SQRT2 1.41421356237309504880
#define M_SQRT1_2 0.70710678118654752440

#endif

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The part of <math.h> that needs no approximation (math.h): the bits of a number, and rounding to a whole one.
// Exact, for every input. The compiler's own runtime has fabs, copysign and floor.

#include <math.h>
#include <stdint.h>

typedef union { double d; uint64_t u; } bits_t;

#define SIGN (1ull << 63)
#define FRACTION ((1ull << 52) - 1)

static uint64_t to(double d) { bits_t b = { .d = d }; return b.u; }
static double from(uint64_t u) { bits_t b = { .u = u }; return b.d; }
static int exponent(uint64_t u) { return (int)(u >> 52 & 0x7ff); }

int __sos_isnan(double x) { return (to(x) & ~SIGN) > 0x7ffull << 52; }
int __sos_isinf(double x) { return (to(x) & ~SIGN) == 0x7ffull << 52; }
int __sos_isfinite(double x) { return exponent(to(x)) != 0x7ff; }
int __sos_signbit(double x) { return (int)(to(x) >> 63); }

// Toward zero. What is under 1 leaves its sign; NaN and infinity come back as they are.
double trunc(double x) {
    uint64_t u = to(x);
    int e = exponent(u) - 1023;
    if (e < 0)
        return from(u & SIGN);
    return e >= 52 ? x : from(u & ~(FRACTION >> e));
}

double modf(double x, double *whole) {
    *whole = trunc(x);
    return copysign(__sos_isinf(x) ? 0 : x - *whole, x);
}

float modff(float x, float *whole) {
    double w;
    float f = (float)modf(x, &w);
    *whole = (float)w;
    return f;
}

// The compiler's runtime has these two as well, with floor(-0.0) as -1; this library is searched first.
double floor(double x) {
    double t = trunc(x);
    return t > x ? t - 1 : t;
}

float floorf(float x) { return (float)floor(x); }

double ceil(double x) {
    double t = trunc(x);
    return t < x ? t + 1 : t;
}

// Halves away from zero: by the fraction's size, as adding 0.5 rounds 0.49999999999999994 up.
double round(double x) {
    double t = trunc(x);
    if (__sos_isfinite(x) && fabs(x - t) >= 0.5)
        t += copysign(1, x);
    return copysign(t, x);
}

float truncf(float x) { return (float)trunc(x); }       // a float's whole part is a float
float ceilf(float x) { return (float)ceil(x); }
float roundf(float x) { return (float)round(x); }

static double power(int n) { return from((uint64_t)(n + 1023) << 52); }    // 2^n, -1022 <= n <= 1023

// x * 2^n, rounded once: a result below the normal numbers is reached in one step from a normal one.
double ldexp(double x, int n) {
    uint64_t u = to(x);
    if (!(u & ~SIGN) || exponent(u) == 0x7ff)
        return x;
    if (!exponent(u)) {                 // a small one: normal first, exactly
        x *= power(54);
        u = to(x);
        n = n < -100000 ? -100000 : n - 54;
    }
    if (n > 100000)
        n = 100000;
    int e = exponent(u) - 1023 + n;
    if (e > 1023)
        return copysign(power(1023), x) * 2;            // infinity, with its flag
    if (e >= -1022)
        return from((u & ~(0x7ffull << 52)) | (uint64_t)(e + 1023) << 52);
    double m = from((u & ~(0x7ffull << 52)) | 1023ull << 52);
    if (e < -1080)
        return m * power(-1022) * power(-1022);         // zero, with its sign
    return m * power(-1022) * power(e + 1022 + 60 < 0 ? -60 : e + 1022);
}

float ldexpf(float x, int n) { return scalbnf(x, n); }

int __sos_fpclassify(double x, int is_float) {
    if (__sos_isnan(x))
        return FP_NAN;
    if (__sos_isinf(x))
        return FP_INFINITE;
    if (x == 0)
        return FP_ZERO;
    // A float below its normal numbers is a normal double.
    return fabs(x) < (is_float ? 0x1p-126 : 0x1p-1022) ? FP_SUBNORMAL : FP_NORMAL;
}

long double ldexpl(long double x, int n) { return ldexp((double)x, n); }

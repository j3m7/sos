// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The part of <math.h> that is only about the sign's bit. The fork's own runtime has these; our compiler's hasn't.

#include <math.h>
#include <stdint.h>

typedef union { double d; uint32_t u[2]; } double_t_;       // the sign is in the second word
typedef union { float f; uint32_t u; } float_t_;

#define SIGN 0x80000000u

double fabs(double x) {
    double_t_ v = { .d = x };
    v.u[1] &= ~SIGN;
    return v.d;
}

float fabsf(float x) {
    float_t_ v = { .f = x };
    v.u &= ~SIGN;
    return v.f;
}

double copysign(double x, double sign) {
    double_t_ v = { .d = x }, s = { .d = sign };
    v.u[1] = (v.u[1] & ~SIGN) | (s.u[1] & SIGN);
    return v.d;
}

float copysignf(float x, float sign) {
    float_t_ v = { .f = x }, s = { .f = sign };
    v.u = (v.u & ~SIGN) | (s.u & SIGN);
    return v.f;
}

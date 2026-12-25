// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// maths [name]: the math functions over many arguments, one line each: the number of results and a sum over their
// bits. tools/test-libc.sh compares it with the same functions' sources built by the PC's compiler: bit for bit.
// With a name, every result of that function.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *only;
static uint64_t sum;
static unsigned count;

static void add(uint64_t bits, double x, double y) {
    if (bits << 1 > 0xffe0000000000000ull)      // which NaN it is doesn't matter
        bits = 0x7ff8000000000000ull;
    sum = (sum ^ bits) * 0x100000001b3ull;
    count++;
    if (only)
        printf("%.17g %.17g: %016llx\n", x, y, (unsigned long long)bits);
}
static void result(double r, double x, double y) {
    uint64_t u;
    memcpy(&u, &r, 8);
    add(u, x, y);
}

static const double SPECIAL[] = {
    0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.0, -2.0, 3.0, 10.0, 100.0, 1000.0, 0.1, 1e-5, 1e-10, 1e-40, 1e-310, 5e-324, 1e5, 1e10,
    1e22, 1e300, 1.7976931348623157e308, -1e10, -1e300, 0.7853981633974483, 1.5707963267948966, 3.141592653589793,
    6.283185307179586, 710.0, -745.0, -746.0, 88.7, 88.8, -103.9, -104.0, 0.49999999999999994, 4503599627370497.5, 1024.0,
    0.9999999999999999, 1.0000000000000002, 2147483647.5, 16777217.0,
};
#define N (sizeof SPECIAL / sizeof SPECIAL[0])

static uint32_t seed;
static uint32_t next(void) { return seed = seed * 1664525u + 1013904223u; }
// The special ones, infinities and a NaN, then mostly ordinary sizes, then any bits at all.
static double argument(unsigned i) {
    if (i < N)
        return SPECIAL[i];
    if (i < N + 3)
        return i == N ? HUGE_VAL : i == N + 1 ? -HUGE_VAL : HUGE_VAL - HUGE_VAL;
    uint64_t u = (uint64_t)next() << 32;
    u |= next();
    if (i % 4)
        u = (u & 0x800fffffffffffffull) | (uint64_t)(1023 - 12 + (next() >> 8) % 20) << 52;
    double d;
    memcpy(&d, &u, 8);
    return d;
}

static void line(const char *name) {
    printf("%s %u %016llx\n", name, count, (unsigned long long)sum);
    sum = 0xcbf29ce484222325ull;
    count = 0;
}
static int wanted(const char *name) {
    seed = 1;
    return !only || !strcmp(only, name);
}

typedef double one_t(double);
typedef double two_t(double, double);
typedef float onef_t(float);
typedef float twof_t(float, float);
#define F(f) { #f, f }
static const struct { const char *name; one_t *f; } ONE[] = {
    F(sin), F(cos), F(tan), F(asin), F(acos), F(atan), F(sinh), F(cosh), F(tanh), F(asinh), F(acosh), F(atanh), F(exp), F(exp2),
    F(expm1), F(log), F(log2), F(log10), F(log1p), F(sqrt), F(cbrt), F(rint), F(nearbyint),
};
static const struct { const char *name; onef_t *f; } ONEF[] = {
    F(sinf), F(cosf), F(tanf), F(asinf), F(acosf), F(atanf), F(sinhf), F(coshf), F(tanhf), F(asinhf), F(acoshf), F(atanhf), F(expf),
    F(exp2f), F(expm1f), F(logf), F(log2f), F(log10f), F(log1pf), F(sqrtf), F(cbrtf), F(rintf), F(nearbyintf),
};
static const struct { const char *name; two_t *f; } TWO[] = {
    F(atan2), F(pow), F(hypot), F(fmod), F(remainder), F(fmin), F(fmax), F(fdim),
};
static const struct { const char *name; twof_t *f; } TWOF[] = {
    F(atan2f), F(powf), F(hypotf), F(fmodf), F(remainderf), F(fminf), F(fmaxf), F(fdimf),
};
#define EACH(t) for (unsigned k = 0; k < sizeof t / sizeof t[0]; k++) if (wanted(t[k].name))

int main(int argc, char **argv) {
    only = argc > 1 ? argv[1] : NULL;
    sum = 0xcbf29ce484222325ull;
    EACH(ONE) {
        for (unsigned i = 0; i < 400; i++) { double x = argument(i); result(ONE[k].f(x), x, 0); }
        line(ONE[k].name);
    }
    EACH(ONEF) {
        for (unsigned i = 0; i < 400; i++) { float x = (float)argument(i); result(ONEF[k].f(x), x, 0); }
        line(ONEF[k].name);
    }
    EACH(TWO) {
        for (unsigned i = 0; i < 400; i++) { double x = argument(i), y = argument((i * 7 + 3) % 97); result(TWO[k].f(x, y), x, y); }
        line(TWO[k].name);
    }
    EACH(TWOF) {
        for (unsigned i = 0; i < 400; i++) {
            float x = (float)argument(i), y = (float)argument((i * 7 + 3) % 97);
            result(TWOF[k].f(x, y), x, y);
        }
        line(TWOF[k].name);
    }
    if (wanted("rest")) {
        for (unsigned i = 0; i < 400; i++) {
            double x = argument(i), y = argument((i * 5 + 1) % 97);
            int n = 0, q = 0;
            result(frexp(x, &n), x, 0), add((uint64_t)n, x, 0);
            if (!isfinite(x))
                n = 0;
            result(scalbn(x, (int)(i * 13) - 2000), x, i), result(remquo(x, y, &q), x, y);
            add(isfinite(x) && isfinite(y) && y != 0 ? (uint64_t)(q & 7) : 0, x, y);
            result(frexpf((float)x, &n), x, 0), result(ldexpf((float)x, (int)i - 200), x, i);
            if (fabs(x) < 2e9)
                add((uint64_t)lround(x), x, 0), add((uint64_t)lrint(x), x, 0);
            if (fabs(x) < 2e9)
                add((uint64_t)lroundf((float)x), x, 0), add((uint64_t)lrintf((float)x), x, 0);
            add((uint64_t)(fpclassify(x) * 8 + fpclassify((float)x)), x, 0);
        }
        line("rest");
    }
    return 0;
}

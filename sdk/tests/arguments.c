/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * What an argument does besides its value, an assignment or a call, although the compiler knows the call's result: names.sh
 * compares with what the PC's compiler makes of it. And two comparisons of the same values in a row, and a condition in a
 * place that is never reached.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g[8], n;
static double d[4];
static float f[4];
static const char *s;
static volatile int v;

static int id(int b) { return b; }
static int add(int a, int b) { return a + b; }
static int nested(int a) { return id(a) + 1; }
static const char *same(const char *p) { return p; }
static double half(double x) { return x / 2; }
static int next(void) { return ++n; }
static inline int times(int a, int b) { return a * b; }

__attribute__((noinline)) static void through(int *p) {
    g[0] = id(*p = 3);
    g[1] = add(1, p[1] = 2);
    g[2] = add(p[2] = 5, p[3] = 6);
}

struct pair { int a, b; };
__attribute__((noinline)) static int seen(int a) { return a; }
__attribute__((noinline)) static int twice_not(int a) {
    int x = a + 1;
    struct pair m = {0};
    m.a = 1;
    seen(m.a);
    m.b = 2;
    if (!x && !x)
        return 1;
    return m.b;
}

__attribute__((noinline)) static int unreached(int a, int b, long long w) {
    return ((a || b) && 0LL) && (((a <= b) || (0ULL >= w)) ? ((a <= a) && (-1.0 != 0)) : ((a < b) ? (b != b) : (w < w)));
}

int main(void) {
    int l[4] = {0}, *p = l, k;
    double r;
    through(l);
    printf("%d %d %d %d, %d %d %d\n", l[0], l[1], l[2], l[3], g[0], g[1], g[2]);
    g[3] = nested(id(p[1] = 8) + (l[2] = 9));
    printf("%d %d %d\n", g[3], l[1], l[2]);
    k = id((next(), 4));
    printf("%d %d\n", k, n);
    k = add((next(), 4), 1) + id((n += 5, 1));
    printf("%d %d\n", k, n);
    r = sqrt(d[1] = 4.0);
    printf("%g %g\n", r, d[1]);
    r = fabs(d[2] = -3.0);
    printf("%g %g\n", r, d[2]);
    r = half(d[3] = 5.0);
    printf("%g %g\n", r, d[3]);
    r = sqrtf(f[1] = 9.0f);
    printf("%g %g\n", r, f[1]);
    r = pow(d[0] = 2, d[1] = 3);
    printf("%g %g %g\n", r, d[0], d[1]);
    k = abs(l[0] = -7);
    printf("%d %d\n", k, l[0]);
    k = (int)strlen(s = "four");
    printf("%d %s\n", k, s);
    k = same(s = "kept")[1];
    printf("%d %s\n", k, s);
    k = strcmp(s = "a", "a");
    printf("%d %s\n", k, s);
    k = times(v = 3, g[5] = 4);
    printf("%d %d %d\n", k, v, g[5]);
    k = id(id(g[6] = 1) + id(g[7] = 2));
    printf("%d %d %d\n", k, g[6], g[7]);
    for (int i = 0; i < 3; i++)
        n += id(l[i] = 1);
    printf("%d %d %d %d\n", n, l[0], l[1], l[2]);
    k = id(l[3] ? (l[0] = 4) : (l[1] = 4));
    printf("%d %d %d\n", k, l[0], l[1]);
    printf("%d %d %d\n", twice_not(0), twice_not(-1), twice_not(7));
    printf("%d %d\n", unreached(1, 2, 3), unreached(0, 0, 0));
    return 0;
}

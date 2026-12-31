// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// arms.c: a conditional expression whose arms assign to variables, and assignments to neighbouring static variables of
// which some are never used (patches/conditional-arms.patch, shared-base.patch). names.sh compares what it prints with
// the PC's.
#include <stdio.h>

static int a[4];

// The compiler leaves out the ones that nothing uses, after it has compiled main().
static int unused[4];
static int two[2];
static int count;
static int unused_too;
static long long wide;
static double real_one;

__attribute__((noinline)) static void show(double v) {
    printf("%g ", v);
}

__attribute__((noinline)) static int other(int c, int p) {
    int v = c ? (a[0] |= 9) : (c = 7);
    v += 100 * c;
    v += p > 2 ? (a[1] = p) : (p = 5);
    return v * 10 + p;
}

__attribute__((noinline)) static long long both(long long c) {
    long long d = 3;
    long long v = c > 1 ? (d = c + 1) : (c = 40);
    return v * 10000 + c * 100 + d;
}

__attribute__((noinline)) static float real(float c) {
    float v = c > 1 ? 2.5f : (c = 40);
    return v * 100 + c;
}

__attribute__((noinline)) static double twice(double c) {
    double v = c > 1 ? (a[2] = 2) : (c = 40);
    return v * 100 + c;
}

__attribute__((noinline)) static char *text(char *p, int c) {
    char *start = p, *q = c ? p + 1 : (p = start + 2);
    return p == (c ? start : start + 2) ? q : "wrong";
}

__attribute__((noinline)) static int chain(int c, int d) {
    int v = c ? d ? c : (d = 4) : (c = 6);
    int w = c ?: (d = 8);
    return v * 1000 + c * 100 + d * 10 + w;
}

__attribute__((noinline)) static int turns(int n) {
    int last = 1, sum = 0;
    for (int i = 0; i < n; i++) {
        sum += i & 1 ? i * 3 : (last = i);
        sum += last * 100;
    }
    return sum;
}

int main(void) {
    real_one = 9.0;
    count += 1;
    show(two[1]);
    show(count);
    show((double)wide);
    show(real_one);
    for (int c = 0; c < 4; c++) {
        printf("%d %lld %g", other(c, 3 - c), both(c), real(c));
        printf(" %g %s", twice(c), text("four", c));
        printf(" %d %d %d\n", chain(c, 0), chain(c, 2), turns(c * 3));
    }
    return 0;
}

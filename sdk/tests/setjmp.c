// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// setjmp: locals set before setjmp() and not changed after it have their values after longjmp(), however many there are
// and whatever the other way, which made the jump, kept in the same places (patches/returns-twice.patch).

#include <setjmp.h>
#include <stdio.h>

static jmp_buf env;
volatile int seed = 101;
volatile long long sum;

__attribute__((noinline)) static void add(long long v) { sum += v; }
__attribute__((noinline)) static void jump(void) { if (seed) longjmp(env, 7); }

#define USES(x) (((x) ^ 1) + ((x) ^ 2) + ((x) ^ 3))

__attribute__((noinline)) static void plain(int arg) {
    int a = seed * 146, b = seed * 641, c = seed * 339, d = seed * 794, e = seed * 69, f = seed * 165;
    long long l = seed * 580000000000LL, m = seed * 7LL;
    double x = seed * 0.5;
    int came = setjmp(env);
    if (came) {
        printf("%d: %d", came, arg);
        printf(" %x %x", USES(a), USES(b));
        printf(" %x %x", USES(c), USES(d));
        printf(" %x %x", USES(e), USES(f));
        printf(" %llx %llx", USES(l), USES(m));
        printf(" %g\n", x);
        return;
    }
    int o = seed * 9777, p = seed * 7986, q = seed * 3531, r = seed * 5725, s = seed * 6468;
    long long t = seed * 22120000000LL;
    double y = seed * 0.25;
    add(o ^ 1);
    add((o ^ 1) + (p ^ 1) + (q ^ 1) + (r ^ 1) + (s ^ 1) + (t ^ 1) + (long long)y);
    jump();
    add(o + p + q + r + s + t);
}

// The example the fault was found with: the values that are left over are many.
__attribute__((noinline)) static int kept(void) {
    int v0 = seed * 146, v1 = seed * 641, v2 = seed * 339, v3 = seed * 794, v5 = seed * 69, v6 = seed * 165, v7 = seed * 580;
    if (setjmp(env)) {
        printf("%x\n", USES(v7));
        printf("%x\n", (v1 ^ 1) + (v1 ^ 2));
        printf("%x\n", (v3 ^ 1) + (v3 ^ 2));
        printf("%x\n", (v6 ^ 1) + (v6 ^ 2));
        printf("%x\n", (v2 ^ 1) + (v2 ^ 2));
        printf("%x\n", (v5 ^ 1) + (v5 ^ 2));
        printf("%x\n", (v0 ^ 1) + (v0 ^ 2));
        return 0;
    }
    int w2 = seed * 9777, w3 = seed * 7986, w4 = seed * 3531, w5 = seed * 5725, w6 = seed * 6468, w7 = seed * 2212;
    add(1);
    add(w7 ^ 1);
    add((w2 ^ 1) + (w3 ^ 1) + (w4 ^ 1) + (w5 ^ 1) + (w6 ^ 1) + (w7 ^ 1));
    jump();
    return 1;
}

int main(void) {
    plain(11);
    return kept();
}

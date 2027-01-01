/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * libc/sqrt.S is rounded right for all numbers that it lets near the coprocessor. X is the mantissa from 1 to 4, with 1 at 2^62.
 *
 * The better 1/sqrt(X) and the root's upper half come from the chip's table and the upper 32 bits of X alone, so all those words are gone
 * through, as whole numbers. The rest is bounded, for all lower bits at once: what the upper half leaves must fit into a signed word,
 * and with the lower half the root must be less than half a unit of the result off, 8 of 2^-56. Then the last step is right: it compares
 * the square of the unit's middle with X exactly, and a root in the unit beside is still nearest to the end that they share. The root of
 * a double is never such a middle itself. Of the difference it reads bits 88 to 95 as the sign, and that is about 2^71 at the most.
 *
 * The table is the one of an RP2350 A2, read out, and an A4 has the same (dcp-tables.c, 2026-12-31): 1/sqrt of the middle of each 1/64 from 1 to 2 and each 1/64 from 2 to 4, rounded to 9 bits.
 * Long doubles must have 64 bits. By hand, some seconds: gcc -O2 -fopenmp sdk/tests/sqrt-proof.c -lm && ./a.out */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef unsigned u32;
typedef int s32;
typedef unsigned long long u64;
typedef long long s64;
typedef long double R;

#define TWO(n) ((R)(1ull << (n)))

static u32 smmlsr(u32 a, u32 b, u32 c) { return (((u64)a << 32) - (u64)((s64)(s32)b * (s32)c) + 0x80000000u) >> 32; }
static u32 smmulr(u32 b, u32 c) { return ((u64)((s64)(s32)b * (s32)c) + 0x80000000u) >> 32; }
static R larger(R a, R b) { return a > b ? a : b; }

int main(int argc, char **argv) {
    u32 table[2][128];
    R low = 0, high = 0, off = 0, inverse = 0;
    long bad = 0;
    for (int i = 0; i < 128; i++) {
        table[0][i] = (u32)floor(512 / sqrt(1 + (i / 2 + 0.5) / 64) + 0.5) << 22;
        table[1][i] = (u32)floor(512 / sqrt(2 + (i + 0.5) / 64) + 0.5) << 22;
    }
    if (argc > 1) /* one entry wrong: it must be noticed */
        table[atoi(argv[1]) >> 7 & 1][atoi(argv[1]) & 127] -= 1 << 24;
#pragma omp parallel for reduction(min : low) reduction(max : high, off, inverse) reduction(+ : bad)
    for (s64 i = 1ll << 30; i < 1ll << 32; i++) { /* X / 2^32 is from h to h + 1 */
        u32 h = i, two = h >> 31, r = table[two][h >> (23 + two) & 127], c, root;
        c = (u64)r * r >> 32;
        c = ((u32)((u64)c * h >> 32) << 3) - 0x80000000u;
        r = smmlsr(r, c, r);
        c = (u64)r * r >> 32;
        c = ((u64)c * h + (1u << 27)) >> 28;
        r -= (s32)smmulr(c, r) >> 1;
        bad += r > 0x7fffffffu;
        root = ((u64)r * h >> 32) >> 1;
        /* the true root less that, for both ends of X; and X / 64 - root^2 */
        R s0 = sqrtl(h) * 8192, s1 = sqrtl((R)h + 1) * 8192, d0 = s0 - root, d1 = s1 - root, r0 = d0 * (s0 + root), r1 = d1 * (s1 + root);
        bad += r0 < -TWO(31) || r1 >= TWO(31);
        low = r0 < low ? r0 : low;
        high = larger(high, r1);
        inverse = larger(inverse, larger(fabsl(r * s0 / 8192 / TWO(46) - 1), fabsl(r * s1 / 8192 / TWO(46) - 1)));
        /* the lower half: that times r. Both factors rise with X, so each is taken at its larger end */
        R d = larger(fabsl(d0), fabsl(d1)), f = larger(fabsl((s0 + root) * r / TWO(32) - TWO(28)), fabsl((s1 + root) * r / TWO(32) - TWO(28)));
        off = larger(off, 0.5L + d * f);
    }
    bad += off >= 8;
    printf("1/sqrt(X): less than 2^%.2f off; what is left: %.3f to %.3f of 2^31; the root: less than %.2f of 8 off; %s\n", (double)log2l(inverse), (double)(low / TWO(31)), (double)(high / TWO(31)), (double)off, bad ? "NOT right" : "right");
    return bad != 0;
}

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sqrt [<numbers of each kind> [<seed>]]: sqrt() bit for bit, against musl's own in software and, by the sums of the results, against the
// PC's. On a board it asks the coprocessor itself; in the emulator a model of it (tools/dcp.py) or none. sqrtf() is compared by its sum.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __arm__
double __sqrt_soft(double);
#else
#define __sqrt_soft sqrt        // the PC's own
#endif

#define FRACTION 0xfffffffffffffull
#define SIGN (1ull << 63)
#define INF (0x7ffull << 52)
static uint64_t seed, sum;
static unsigned done, wrong;

static uint64_t rnd(void) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

static void add(uint64_t r) { sum = ((sum << 7 | sum >> 57) ^ r) + 0x9e3779b97f4a7c15ull; }

static void one(uint64_t x) {
    double d, r;
    uint64_t have, soft;
    memcpy(&d, &x, 8);
    r = sqrt(d);
    memcpy(&have, &r, 8);
    r = __sqrt_soft(d);
    memcpy(&soft, &r, 8);
    done++;
    if (have != soft && wrong++ < 10)
        printf("wrong: %016llx: %016llx, in software %016llx\n", (unsigned long long)x, (unsigned long long)have, (unsigned long long)soft);
    add((have & ~SIGN) > INF ? 1 : have);   // any NaN
}

static void around(uint64_t x) {
    one(x - 1);
    one(x);
    one(x + 1);
}

// Numbers whose root is as near as can be to the middle between two doubles: m * 2^n = q * q - d, where m has 53 bits, q, the root in
// half units, has 54 and is odd, n is 54, or 55 for an odd exponent, and d is small. So q is a root of d modulo 2^n, which there is if d is
// 1 modulo 8: r, -r, and both with the highest bit changed.
static void hard(unsigned which) {
    uint64_t d = (which & 1 ? -(uint64_t)(which >> 1) - 1 : which >> 1) * 8 + 1, r = 1;
    for (int k = 3; k < 63; k++)
        if ((r * r - d) >> k & 1)
            r += 1ull << (k - 1);
    for (unsigned way = 0; way < 8; way++) {
        int n = 54 + (way >> 2);
        uint64_t q = ((way & 1 ? -r : r) + (way & 2 ? 1ull << (n - 1) : 0)) & ((1ull << n) - 1);
        if (q >> 53 != 1)
            continue;
        uint64_t a = q >> 32, b = q & 0xffffffff, low = b * b, mid = (low >> 32) + (a * b << 1 & 0xffffffff), high = a * a + (a * b >> 31) + (mid >> 32);
        low = (low & 0xffffffff) | mid << 32;
        high -= (d >> 63 ? -1ull : 0) + (low < d);                  // minus d, which has a sign
        low -= d;
        uint64_t m = high << (64 - n) | low >> n;
        if (m >> 52 == 1)
            around(((uint64_t)(1023 + 2 * (int)(rnd() % 1000) - 1000 + (n & 1)) << 52) | (m & FRACTION));
    }
}

static void line(const char *kind) {
    printf("%-52s %8u, %u wrong, sum %016llx\n", kind, done, wrong, (unsigned long long)sum);
    done = 0;
    sum = 1;
}

static const uint64_t SPECIAL[] = { 0, 1, 2, FRACTION, FRACTION + 1, FRACTION + 2, 0x3ff0000000000000ull, 0x3fefffffffffffffull, 0x3ff0000000000001ull,
                                    0x4000000000000000ull, 0x4010000000000000ull, 0x7efull << 52, (0x7f0ull << 52) - 1, 0x7f0ull << 52, 0x7f1ull << 52,
                                    0x7f2ull << 52, INF - 1, INF, INF + 1, INF | 1ull << 51, ~SIGN };

int main(int argc, char **argv) {
    unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 300;
    seed = argc > 2 ? strtoull(argv[2], NULL, 0) | 1 : 88172645463325252ull;
    sum = 1;
    for (unsigned i = 0; i < sizeof SPECIAL / sizeof *SPECIAL; i++) {
        one(SPECIAL[i]);
        one(SPECIAL[i] | SIGN);
    }
    line("zero, subnormal, infinity, NaN, and the check's edges");
    for (unsigned e = 0; e < 2048; e++)
        around((uint64_t)e << 52 | (rnd() & 1 ? 0 : rnd() & FRACTION));
    line("each exponent");
    for (unsigned i = 0; i < n; i++)
        one(rnd());
    line("any bits");
    for (unsigned i = 0; i < n; i++)
        one(((uint64_t)(1 + rnd() % 2046) << 52) | (rnd() & FRACTION));
    line("normal numbers");
    for (unsigned i = 0; i < n; i++)
        one(rnd() >> (12 + rnd() % 52));
    line("subnormal numbers");
    // A mantissa m of 53 or 54 bits is a square q * q of 27 bits' q, without a remainder, and its neighbours aren't.
    for (unsigned i = 0; i < n; i++) {
        uint64_t q = rnd() >> 37 | 1ull << 26, m = q * q, e = 1022 + 2 * (rnd() % 800) - 800;
        if (m >> 53)                                                // 2 to 4: the exponent is odd
            around((e + 1) << 52 | (m >> 1 & FRACTION));
        else
            around(e << 52 | (m & FRACTION));
    }
    line("squares and their neighbours");
    for (unsigned i = 0; i < n; i++)
        hard(i < 200 ? i : (unsigned)(rnd() >> 44));
    line("roots beside the middle of two doubles");
    // The first digits by which the coprocessor's table is looked at, at their edges.
    for (unsigned i = 0; i < 4096; i++)
        around((uint64_t)(1023 + (i & 1)) << 52 | (uint64_t)(i >> 1) << 41);
    line("where a table's step can be");
    for (unsigned i = 0; i < n; i++) {
        uint32_t x = (uint32_t)rnd(), r;
        float f;
        memcpy(&f, &x, 4);
        f = sqrtf(f);
        memcpy(&r, &f, 4);
        done++;
        add((r & 0x7fffffff) > 0x7f800000 ? 1 : r);
    }
    line("floats");
    return wrong != 0;
}

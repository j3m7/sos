// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// high-half: the high word of a 64-bit parameter on the stack was read as its low word, at -O1 and without anything
// done to provoke it (tests/registers.sh). Which registers are taken where decides it: leave this as it is.

#include <stdio.h>

static unsigned long long h = 1;

static void mix(long long v) { h = (h ^ (unsigned long long)v) * 1099511628211ULL; }
struct B10 { unsigned char b[10]; };
struct B17 { unsigned char b[17]; };
struct M1 { unsigned short m0; };
struct M8 { unsigned short m0; long long m1; double m2; long long m3; };
struct M11 { short m0; int m1; float m2; short m3; double m4; };
__attribute__((noinline)) static struct B17 other(struct M8 a0, struct M11 a1, char a2) {
    struct B17 q;
    q.b[0] = (unsigned char)(h >> 0) & 127;
    return q;
}
__attribute__((noinline)) static struct B10 doubled(struct B10 a0, long long a1, long long a2, unsigned short a3, struct M1 a4) {
    mix(a0.b[9] * 2);
    mix(a1 * 2);
    mix(a2 * 2);
    struct B10 q;
    q.b[0] = (unsigned char)(h >> 0) & 127;
    q.b[1] = (unsigned char)(h >> 5) & 127;
    q.b[2] = (unsigned char)(h >> 10) & 127;
    q.b[3] = (unsigned char)(h >> 15) & 127;
    q.b[4] = (unsigned char)(h >> 20) & 127;
    q.b[5] = (unsigned char)(h >> 25) & 127;
    q.b[6] = (unsigned char)(h >> 30) & 127;
    q.b[7] = (unsigned char)(h >> 35) & 127;
    q.b[8] = (unsigned char)(h >> 0) & 127;
    q.b[9] = (unsigned char)(h >> 5) & 127;
    return q;
}
int main(void) {
    {
        struct M8 x0;
        struct M11 x1;
        struct B17 q = other(x0, x1, (char)30);
    }
    {
        struct B10 x0;
        x0.b[9] = 40;
        struct M1 x4;
        struct B10 q = doubled(x0, (long long)77, (long long)114, (unsigned short)31, x4);
        printf("high half %08x\n", (unsigned)(h ^ (h >> 32)));
    }
}

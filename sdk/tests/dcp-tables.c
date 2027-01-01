// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Are the coprocessor's tables for 1/Y and 1/sqrt(X) the ones that the proofs go by (sqrt-proof.c, and thumb-ddiv-proof.c in the
// compiler's tests)? They are an RP2350 A2's, and an A4 has the same (run on both, 2026-12-31): run this once on the first board with a
// newer chip. Status 0: they are; 1: they aren't, and the proofs have to be done again with what this prints; 2: this program may not use the coprocessor.
// On a board, with this file copied to it:
//   cc dcp-tables.c -o dcp-tables && ./dcp-tables
// On a PC: sdk/tools/cc.sh <compiler's directory> --libc sdk/tests/dcp-tables.c -o dcp-tables

#include <math.h>
#include <stdio.h>

typedef unsigned long long u64;

extern unsigned __thumb_dcp_open __attribute__((weak)); // in our compiler's library; an older one has no such word

// The word for a number, and then a sequence to its end, so that the coprocessor isn't left in the middle of one.
static unsigned word(u64 number, int root) {
    unsigned w, h, low = number, high = number >> 32;
    if (root)
        __asm__ volatile("mcrr p4, #1, %2, %3, c0\n cdp p4, #2, c0, c0, c1, #0\n mrrc p4, #4, %0, %1, c1" : "=&r"(w), "=&r"(h) : "r"(low), "r"(high));
    else
        __asm__ volatile("mcrr p4, #1, %2, %3, c0\n mcrr p4, #1, %2, %3, c1\n mrrc p4, #2, %0, %1, c1" : "=&r"(w), "=&r"(h) : "r"(low), "r"(high));
    __asm__ volatile("mcrr p4, #1, %0, %1, c0\n mcrr p4, #1, %0, %1, c1\n cdp p4, #0, c0, c0, c1, #0\n cdp p4, #1, c0, c0, c1, #0\n"
                     "cdp p4, #8, c0, c0, c0, #1\n mrrc p4, #1, %0, %1, c0" : "+r"(low), "+r"(high));
    return w;
}

int main(void) {
    int wrong = 0;
    if (&__thumb_dcp_open && !__thumb_dcp_open) {
        puts("this program may not use the coprocessor");
        return 2;
    }
    for (int t = 0; t < 3; t++) // 1/Y; 1/sqrt(X) from 1 to 2, and from 2 to 4
        for (int i = 0; i < 1 << 14; i++) {
            int e = i >> 7;
            double want = t == 0 ? 256 / (1 + (e + 0.5) / 128) : 512 / sqrt(t == 1 ? 1 + (e / 2 + 0.5) / 64 : 2 + (e + 0.5) / 64);
            unsigned w = (unsigned)(want + 0.5) << (t ? 22 : 23);
            u64 x = (t == 2 ? 0x4000000000000000ull : 0x3ff0000000000000ull) + ((u64)i << 38);
            unsigned a = word(x, t > 0), b = word(x | ((1ull << 38) - 1), t > 0); // the bits below, all 0 and all 1
            if ((a != w || b != w) && ++wrong <= 20)
                printf("%s, %05x: %08x and %08x, not %08x\n", t ? "1/sqrt(X)" : "1/Y", i + (t == 2 ? 1 << 14 : 0), a, b, w);
        }
    printf(wrong ? "%d of 49152 differ\n" : "the tables are the ones of the proofs\n", wrong);
    return wrong != 0;
}

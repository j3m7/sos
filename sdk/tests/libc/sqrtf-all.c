// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sqrtf-all [<first block> <blocks> [<bits>]]: sqrtf() of every float, a sum for each block of 2^24 of them, or of 2^bits: a difference to
// the PC's is found again with smaller ones. Any NaN counts as the same. All 256 blocks take a board some minutes, the emulator far too long:
// tests/libc.sh takes parts of them. Without a number, the settings that the instruction goes by, which must be 0.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define MIX 0x9e3779b1u

// For n floats from x on: sum ^= the result, times an odd number, turned. Each step can be undone, so one wrong result always changes the
// sum; the turn is there as an equal error in all of them would vanish from plainer sums. A NaN is 0x7f000000, which is no result.
static uint32_t block(uint32_t x, uint32_t n) {
    uint32_t sum = 1;
#ifdef __arm__
    float (*volatile root)(float) = sqrtf;
    // d0 to d7 are kept by hand, as our compiler doesn't take their names below.
    register uint32_t a __asm__("r4") = x, b __asm__("r5") = n, s __asm__("r6") = 1, m __asm__("r10") = MIX;
    void *code = (void *)root;
#ifdef __FDPIC__
    code = *(void **)code;              // a pointer leads to the function's address and its r9, which is ours here
#endif
    register void *f __asm__("r8") = code;
    __asm__ volatile("vpush {d0-d7}\n 1:\n mov r0, r4\n blx r8\n lsls r1, r0, #1\n cmp r1, #0xff000000\n it hi\n movhi r0, #0x7f000000\n"
                     "eor r6, r6, r0\n mul r6, r6, r10\n ror r6, r6, #13\n adds r4, r4, #1\n subs r5, r5, #1\n bne 1b\n vpop {d0-d7}\n"
                     : "+r"(a), "+r"(b), "+r"(s), "+r"(f), "+r"(m) : : "r0", "r1", "r2", "r3", "r12", "lr", "cc", "memory");
    sum = s;
#else
    do {
        union { uint32_t u; float f; } v = { x++ };
        v.f = sqrtf(v.f);
        sum = (sum ^ (v.u << 1 > 0xff000000u ? 0x7f000000u : v.u)) * MIX;
        sum = sum >> 13 | sum << 19;
    } while (--n);
#endif
    return sum;
}

static unsigned settings(void) {
    unsigned s = 0;
#ifdef __arm__
    __asm__ volatile("vmrs %0, fpscr" : "=r"(s));
#endif
    return s & 0x07c00000; // AHP, DN, FZ and the rounding mode; the rest are flags
}

int main(int argc, char **argv) {
    unsigned before = settings();
    if (argc < 3) {
        printf("settings %08x\n", before);
        return before != 0;
    }
    unsigned first = strtoul(argv[1], 0, 0), blocks = strtoul(argv[2], 0, 0), bits = argc > 3 ? strtoul(argv[3], 0, 0) : 24;
    for (unsigned i = first; i < first + blocks; i++) {
        printf("%08x %08x\n", (unsigned)i << bits, (unsigned)block(i << bits, 1u << bits));
        fflush(stdout);
    }
    if (before | settings()) {
        printf("settings %08x, %08x\n", before, settings());
        return 1;
    }
    return 0;
}

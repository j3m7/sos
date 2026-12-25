// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SDK's random numbers, for host tests: another one at each call, the same ones in each run.
// Each source file has its own sequence. A test that needs the same numbers twice defines
// rand_stub_restart and sets it (not 0): the next call, in whichever file, starts its sequence
// over from that value and clears it.
#ifndef SOS_TESTS_PICO_RAND_H
#define SOS_TESTS_PICO_RAND_H

#include <stdint.h>

extern uint64_t rand_stub_restart __attribute__((weak));

static inline uint64_t get_rand_64(void) {
    static uint64_t state = 0x534f53ull;
    if (&rand_stub_restart && rand_stub_restart) {
        state = rand_stub_restart;
        rand_stub_restart = 0;
    }
    uint64_t z = (state += 0x9e3779b97f4a7c15ull);      // splitmix64
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

#endif

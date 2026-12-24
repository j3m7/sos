// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SDK's random numbers, for host tests: another one at each call, the same ones in each run.
#ifndef SOS_TESTS_PICO_RAND_H
#define SOS_TESTS_PICO_RAND_H

#include <stdint.h>

static inline uint64_t get_rand_64(void) {
    static uint64_t state = 0x534f53ull;
    uint64_t z = (state += 0x9e3779b97f4a7c15ull);      // splitmix64
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

#endif

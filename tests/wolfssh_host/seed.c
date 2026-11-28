// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The seed of wolfssh_host's RNG (tests/wolfssh_host/user_settings.h): a fixed sequence, so
// that the same input gives the same key-exchange values and nonces and a fuzz run can be
// reproduced. For the host tests only: nothing here is random.

#include <stdint.h>

#include "seed.h"

static uint64_t state = 0x9e3779b97f4a7c15u;

void wolfssh_host_seed_reset(uint64_t start) {
    state = start ? start : 0x9e3779b97f4a7c15u;
}

int wolfssh_host_seed(unsigned char *output, unsigned int sz) {
    for (unsigned int i = 0; i < sz; i++) {
        // splitmix64
        uint64_t z = (state += 0x9e3779b97f4a7c15u);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
        output[i] = (unsigned char)(z ^ (z >> 31));
    }
    return 0;
}

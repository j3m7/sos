// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/siphash.h against the reference implementation's answers (the key 00 01 ... 0f, the
// input 00 01 02 ... of each length), and that the key matters.

#include <stdio.h>

#include "core/siphash.h"
#include "test.h"

static const uint64_t key[2] = {0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull};

TEST(known_answers) {
    uint8_t in[16];
    for (unsigned i = 0; i < sizeof(in); i++)
        in[i] = (uint8_t)i;
    CHECK(siphash24(key, in, 0) == 0x726fdb47dd0e0e31ull);
    CHECK(siphash24(key, in, 1) == 0x74f839c593dc67fdull);
    CHECK(siphash24(key, in, 8) == 0x93f5f5799a932462ull);
    CHECK(siphash24(key, in, 15) == 0xa129ca6149be45e5ull);
}

TEST(another_key_gives_another_hash) {
    const uint64_t other[2] = {key[0], key[1] ^ 1};
    CHECK(siphash24(key, "a", 1) != siphash24(other, "a", 1));
}

int main(void) {
    RUN(known_answers);
    RUN(another_key_gives_another_hash);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}

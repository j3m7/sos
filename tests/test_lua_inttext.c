// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_inttext.c: the text of an integer is the one snprintf writes, for the
// edges of every length and for random values, and it stays within LUA_INTTEXT_MAX bytes.

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lua/lua_inttext.h"
#include "test.h"

static bool same(long long n) {
    char want[32], got[LUA_INTTEXT_MAX + 1];
    int len = snprintf(want, sizeof(want), "%lld", n);
    memset(got, '#', sizeof(got));
    if (sos_lua_inttext(got, n) == len && !strcmp(got, want) && got[LUA_INTTEXT_MAX] == '#')
        return true;
    printf("%s came out as %.*s\n", want, LUA_INTTEXT_MAX, got);
    return false;
}

TEST(the_ends_of_the_range) {
    CHECK(same(0));
    CHECK(same(LLONG_MAX));
    CHECK(same(LLONG_MIN));
    CHECK(same(LLONG_MIN + 1));
    char buf[LUA_INTTEXT_MAX];
    CHECK_EQ(sos_lua_inttext(buf, LLONG_MIN), LUA_INTTEXT_MAX - 1);
    CHECK(!strcmp(buf, "-9223372036854775808"));
}

TEST(around_every_power_of_ten_and_of_two) {
    long long p = 1;
    for (int i = 0; i < 19; i++) {              // 10^18 is the last that fits
        for (long long d = -1; d <= 1; d++) {
            CHECK(same(p + d));
            CHECK(same(-p + d));
        }
        if (i < 18)
            p *= 10;
    }
    for (int i = 0; i < 63; i++)
        for (long long d = -1; d <= 1; d++) {
            CHECK(same((1ll << i) + d));
            CHECK(same(-(1ll << i) + d));
        }
}

TEST(random_values_of_every_length) {
    uint64_t x = 88172645463325252u;            // xorshift: the same values in every run
    unsigned bad = 0;
    for (int i = 0; i < 1000000; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        long long n = (long long)(x >> (1 + i % 63));
        bad += !same(i & 64 ? -n : n);
    }
    CHECK_EQ(bad, 0u);
}

TEST_MAIN(
    RUN(the_ends_of_the_range);
    RUN(around_every_power_of_ten_and_of_two);
    RUN(random_values_of_every_length);
)

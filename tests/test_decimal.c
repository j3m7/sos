// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/decimal.c: command-line decimals as thousandths, without floats (#512).

#include <stdbool.h>
#include <stdint.h>

#include "core/decimal.h"
#include "test.h"

static uint32_t ok(const char *s, uint32_t max) {
    uint32_t v = 0xdeadbeef;
    CHECK(decimal_milli(s, max, &v));
    return v;
}

static bool refused(const char *s, uint32_t max) {
    uint32_t v = 12345;
    bool r = decimal_milli(s, max, &v);
    CHECK_EQ(v, 12345u);                        // untouched when refused
    return !r;
}

TEST(accepted) {
    CHECK_EQ(ok("25", 75000), 25000u);
    CHECK_EQ(ok("37.5", 75000), 37500u);
    CHECK_EQ(ok("12.5", 75000), 12500u);
    CHECK_EQ(ok("1", 75000), 1000u);
    CHECK_EQ(ok("75", 75000), 75000u);
    CHECK_EQ(ok("0.125", 1024000), 125u);
    CHECK_EQ(ok("0", 1024000), 0u);
    CHECK_EQ(ok("1024", 1024000), 1024000u);
    CHECK_EQ(ok("007.50", 75000), 7500u);
    CHECK_EQ(ok("4000000", 4000000000u), 4000000000u);
}

TEST(refused_forms) {
    const char *bad[] = {"", "-1", "+1", " 1", "1 ", "1.", ".5", "1.2345", "1e3", "1,5",
                         "0x10", "nan", "inf", "1..2", "1.2.3", "abc", "12a"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(refused(bad[i], 75000));
    CHECK(refused(NULL, 75000));
}

TEST(over_the_limit) {
    CHECK(refused("75.001", 75000));
    CHECK(refused("76", 75000));
    CHECK(refused("1025", 1024000));
    CHECK(refused("99999999999999999999", 4000000000u));   // no overflow on the way
    CHECK(refused("4294967.296", 4294967295u));
}

TEST_MAIN(
    RUN(accepted);
    RUN(refused_forms);
    RUN(over_the_limit);
)

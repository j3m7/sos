// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/lua/lua_sleep.h: sos.sleep(ms)'s deadline honours any length (#897).

#include <stdint.h>

#include "lua/lua_sleep.h"
#include "test.h"

TEST(a_sleep_is_its_length_in_microseconds) {
    CHECK_EQ(lua_sleep_until(5000, 0), 5000);
    CHECK_EQ(lua_sleep_until(5000, -7), 5000);              // nothing to wait for
    CHECK_EQ(lua_sleep_until(5000, 1), 6000);
    CHECK_EQ(lua_sleep_until(5000, 500), 505000);
}

// #897: 2^32 ms was cut to 32 bits, so 0 ms; 2^32 + 500 slept half a second.
TEST(a_sleep_of_two_to_the_32_ms_is_not_cut) {
    uint64_t now = 123456789;
    CHECK_EQ(lua_sleep_until(now, (int64_t)1 << 32), now + ((uint64_t)1 << 32) * 1000);
    CHECK_EQ(lua_sleep_until(now, ((int64_t)1 << 32) + 500),
             now + (((uint64_t)1 << 32) + 500) * 1000);
}

// Past the end of the 64-bit clock: its end, never a wrap to a short sleep.
TEST(a_sleep_past_the_clock_s_end_waits_for_its_end) {
    CHECK_EQ(lua_sleep_until(1000, INT64_MAX), UINT64_MAX);
    uint64_t now = UINT64_MAX - 5000;                       // 5 ms of clock left
    CHECK_EQ(lua_sleep_until(now, 5), now + 5000);
    CHECK_EQ(lua_sleep_until(now, 6), UINT64_MAX);
}

TEST_MAIN(
    RUN(a_sleep_is_its_length_in_microseconds);
    RUN(a_sleep_of_two_to_the_32_ms_is_not_cut);
    RUN(a_sleep_past_the_clock_s_end_waits_for_its_end);
)

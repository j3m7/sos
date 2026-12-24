// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/core1_tick.h: when core 1's alarm fires next, for the tick and a sleep's end.

#include "core/core1_tick.h"
#include "test.h"

TEST(a_tick_sets_the_next_one) {
    core1_tick_t t = {.tick_at = 1000};
    uint32_t at = 0;
    CHECK(core1_tick_due(&t, 1000, &at));
    CHECK_EQ(at, 1000 + CORE1_TICK_US);
    CHECK(!core1_tick_due(&t, 1001, &at));
    CHECK_EQ(at, 1000 + CORE1_TICK_US);
    // Late (core 0 held core 1): one tick, not one for each missed.
    CHECK(core1_tick_due(&t, 900000, &at));
    CHECK_EQ(at, 900000 + CORE1_TICK_US);
}

TEST(a_sleep_ending_before_the_tick_comes_first) {
    core1_tick_t t = {.tick_at = 50000, .sleep_at = 7000, .sleeping = true};
    uint32_t at = 0;
    CHECK(!core1_tick_due(&t, 2000, &at));
    CHECK_EQ(at, 7000);
    CHECK(!core1_tick_due(&t, 7000, &at));              // over: the tick again
    CHECK_EQ(at, 50000);
    t.sleep_at = 60000;                                 // after the tick
    CHECK(!core1_tick_due(&t, 8000, &at));
    CHECK_EQ(at, 50000);
    CHECK(core1_tick_due(&t, 50000, &at));              // then the sleep's end is next
    CHECK_EQ(at, 60000);
    t.sleeping = false;
    CHECK(!core1_tick_due(&t, 50001, &at));
    CHECK_EQ(at, 100000);
}

TEST(the_timer_s_low_word_wraps) {
    core1_tick_t t = {.tick_at = UINT32_MAX - 9, .sleep_at = 90, .sleeping = true};
    uint32_t at = 0;
    CHECK(!core1_tick_due(&t, UINT32_MAX - 99, &at));
    CHECK_EQ(at, UINT32_MAX - 9);
    CHECK(core1_tick_due(&t, UINT32_MAX - 9, &at));
    CHECK_EQ(at, 90);
    CHECK(!core1_tick_due(&t, 90, &at));
    CHECK_EQ(at, CORE1_TICK_US - 10);
}

TEST_MAIN(
    RUN(a_tick_sets_the_next_one);
    RUN(a_sleep_ending_before_the_tick_comes_first);
    RUN(the_timer_s_low_word_wraps);
)

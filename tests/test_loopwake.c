// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/loopwake.c: the main loop's sleep (docs/design/wake-on-event.md §3.2).
// The clock and the wait are fakes: the wait moves the clock to the time it was given, unless a
// test makes it return early or deliver a wake while it waits.
#include "core/loopwake.h"
#include "test.h"

static uint64_t now_us;
static unsigned waits;
static uint64_t last_until;
static unsigned early_returns;          // the next waits return without moving the clock
static unsigned wake_on_wait;           // the wait numbered this (1 = the first) delivers a wake

static uint64_t fake_clock(void) {
    return now_us;
}

static void fake_wait(uint64_t until_us) {
    waits++;
    last_until = until_us;
    if (wake_on_wait && waits == wake_on_wait) {
        now_us += 100;                  // part of the way, then core 1's request
        loop_wake(WAKE_CORE1);
        return;
    }
    if (early_returns) {
        early_returns--;
        return;
    }
    if (until_us > now_us)
        now_us = until_us;
}

// A fresh pass at `t`: no bits left, no due time, counters zero.
static void start(uint64_t t) {
    now_us = t;
    waits = 0;
    last_until = 0;
    early_returns = wake_on_wait = 0;
    (void)loop_pass_begin();
    loop_stats_reset();
}

TEST(an_idle_pass_sleeps_to_the_cap) {
    start(1000);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 1);
    CHECK_EQ(last_until, 1000 + LOOP_SLEEP_MAX_US);
    CHECK_EQ(now_us, 1000 + LOOP_SLEEP_MAX_US);
    CHECK_EQ(loop_stats()->by_cap, 1);
    CHECK_EQ(loop_stats()->passes, 1);
}

TEST(work_ready_skips_the_sleep_and_the_next_pass_clears_it) {
    start(0);
    loop_due_now();
    CHECK_EQ(loop_due_at(), 0);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 0);
    CHECK_EQ(loop_stats()->by_due_now, 1);
    (void)loop_pass_begin();
    CHECK_EQ(loop_due_at(), UINT64_MAX);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 1);                                 // sleeps again
}

// A wake during the pass (core 1's request while the polls ran) leaves its bits: no sleep, and
// the next pass takes them.
TEST(a_wake_during_the_pass_skips_the_sleep) {
    start(0);
    loop_wake(WAKE_CORE1);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 0);
    CHECK_EQ(loop_stats()->by_wake, 1);
    CHECK_EQ(loop_pass_begin(), WAKE_CORE1);
    CHECK_EQ(loop_stats()->wakes[0], 1);
    CHECK_EQ(loop_pass_begin(), 0);                     // taken: gone
}

TEST(a_wake_while_waiting_ends_the_sleep) {
    start(0);
    wake_on_wait = 1;
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 1);
    CHECK_EQ(now_us, 100);                              // not the 5 ms
    CHECK_EQ(loop_stats()->by_wake, 1);
    CHECK_EQ(loop_stats()->by_cap, 0);
}

// The wait's first call can return early (the alarm it adds fires at once): nothing woke the
// loop, so it waits again, to the same time.
TEST(an_early_return_waits_again) {
    start(0);
    early_returns = 2;
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 3);
    CHECK_EQ(last_until, LOOP_SLEEP_MAX_US);
    CHECK_EQ(loop_stats()->waits, 3);
    CHECK_EQ(loop_stats()->by_cap, 1);
}

TEST(a_due_time_before_the_cap_ends_the_sleep_then) {
    start(10000);
    loop_due(12000);
    loop_due(11000);                                    // the earliest wins
    loop_due(13000);
    CHECK_EQ(loop_due_at(), 11000);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(last_until, 11000);
    CHECK_EQ(loop_stats()->by_due, 1);
}

TEST(a_due_time_past_the_cap_still_sleeps_only_to_the_cap) {
    start(10000);
    loop_due(10000 + 2 * LOOP_SLEEP_MAX_US);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(last_until, 10000 + LOOP_SLEEP_MAX_US);
    CHECK_EQ(loop_stats()->by_cap, 1);
}

TEST(a_due_time_already_past_doesnt_wait) {
    start(10000);
    loop_due(9000);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 0);
    CHECK_EQ(loop_stats()->by_due, 1);
}

TEST(wakes_merge_into_one_pass) {
    start(0);
    loop_wake(WAKE_CORE1);
    loop_wake(WAKE_CORE1);
    loop_wake(WAKE_CORE1);
    CHECK_EQ(loop_pass_begin(), WAKE_CORE1);
    CHECK_EQ(loop_stats()->wakes[0], 1);
}

// The longest run of passes without a sleep: the risk that a ready flag stays set (§9).
TEST(the_longest_awake_run_is_kept) {
    start(0);
    for (int i = 0; i < 3; i++) {
        loop_due_now();
        loop_sleep(fake_clock, fake_wait);
        (void)loop_pass_begin();
    }
    loop_wake(WAKE_CORE1);                              // no wait either: a fourth
    loop_sleep(fake_clock, fake_wait);
    (void)loop_pass_begin();
    CHECK_EQ(loop_stats()->awake_run, 4);
    loop_sleep(fake_clock, fake_wait);                  // a real sleep ends the run
    CHECK_EQ(loop_stats()->awake_run, 0);
    CHECK_EQ(loop_stats()->awake_run_max, 4);
    loop_due_now();
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(loop_stats()->awake_run_max, 4);
}

// A sleep a wake cuts short still waited: it ends the awake run as a full sleep does.
TEST(a_sleep_ended_by_a_wake_ends_the_awake_run) {
    start(0);
    loop_due_now();
    loop_sleep(fake_clock, fake_wait);
    (void)loop_pass_begin();
    CHECK_EQ(loop_stats()->awake_run, 1);
    wake_on_wait = 1;
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(loop_stats()->by_wake, 1);
    CHECK_EQ(loop_stats()->awake_run, 0);
    CHECK_EQ(loop_stats()->awake_run_max, 1);
}

TEST(a_reset_clears_the_counters_not_the_bits) {
    start(0);
    loop_wake(WAKE_CORE1);
    loop_sleep(fake_clock, fake_wait);
    loop_stats_reset();
    CHECK_EQ(loop_stats()->by_wake, 0);
    CHECK_EQ(loop_stats()->passes, 0);
    CHECK_EQ(loop_pass_begin(), WAKE_CORE1);
}

TEST_MAIN(
    RUN(an_idle_pass_sleeps_to_the_cap);
    RUN(work_ready_skips_the_sleep_and_the_next_pass_clears_it);
    RUN(a_wake_during_the_pass_skips_the_sleep);
    RUN(a_wake_while_waiting_ends_the_sleep);
    RUN(an_early_return_waits_again);
    RUN(a_due_time_before_the_cap_ends_the_sleep_then);
    RUN(a_due_time_past_the_cap_still_sleeps_only_to_the_cap);
    RUN(a_due_time_already_past_doesnt_wait);
    RUN(wakes_merge_into_one_pass);
    RUN(the_longest_awake_run_is_kept);
    RUN(a_sleep_ended_by_a_wake_ends_the_awake_run);
    RUN(a_reset_clears_the_counters_not_the_bits);
)

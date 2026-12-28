// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/pwrbtn.c: when a press of the shutdown button counts.
#include "core/pwrbtn.h"
#include "test.h"

// Readings every `every` ms for `ms`, all `down`; returns how many said "held", and the time of the
// last one in *at.
static unsigned run(pwrbtn_hold_t *h, uint32_t *now, bool down, uint32_t ms, uint32_t every,
                    uint32_t *at) {
    unsigned n = 0;
    for (uint32_t end = *now + ms; *now != end; *now += every)
        if (pwrbtn_hold(h, down, *now)) {
            n++;
            if (at)
                *at = *now;
        }
    return n;
}

TEST(a_hold_counts_once_at_three_seconds) {
    pwrbtn_hold_t h = {0};
    uint32_t now = 1000, at = 0;
    CHECK_EQ(run(&h, &now, false, 200, 100, NULL), 0);
    uint32_t start = now;
    CHECK_EQ(run(&h, &now, true, 20000, 100, &at), 1);
    CHECK_EQ(at - start, PWRBTN_HOLD_MS);
    CHECK_EQ(run(&h, &now, false, 100, 100, NULL), 0);     // up, and a second hold counts again
    CHECK_EQ(run(&h, &now, true, 4000, 100, NULL), 1);
}

TEST(shorter_presses_dont_count_or_add_up) {
    pwrbtn_hold_t h = {0};
    uint32_t now = 0;
    run(&h, &now, false, 100, 100, NULL);
    for (int i = 0; i < 5; i++) {
        CHECK_EQ(run(&h, &now, true, 2900, 100, NULL), 0);
        CHECK_EQ(run(&h, &now, false, 100, 100, NULL), 0);
    }
}

TEST(a_button_down_since_boot_counts_only_after_it_was_up) {
    pwrbtn_hold_t h = {0};
    uint32_t now = 5000;
    CHECK_EQ(run(&h, &now, true, 60000, 100, NULL), 0);
    CHECK_EQ(run(&h, &now, false, 100, 100, NULL), 0);
    CHECK_EQ(run(&h, &now, true, 4000, 100, NULL), 1);
}

// A long pass of the main loop: two presses with a gap nobody saw are not one hold.
TEST(readings_too_far_apart_start_the_hold_again) {
    pwrbtn_hold_t h = {0};
    CHECK(!pwrbtn_hold(&h, false, 0));
    CHECK(!pwrbtn_hold(&h, true, 100));
    CHECK(!pwrbtn_hold(&h, true, 4000));
    uint32_t now = 4100, at = 0;
    CHECK_EQ(run(&h, &now, true, 5000, 100, &at), 1);
    CHECK_EQ(at, 4000 + PWRBTN_HOLD_MS);
    // At the limit it is still one press.
    h = (pwrbtn_hold_t){0};
    now = 0;
    run(&h, &now, false, 500, 500, NULL);
    CHECK_EQ(run(&h, &now, true, 3500, PWRBTN_GAP_MS, NULL), 1);
}

TEST(the_clock_may_wrap) {
    pwrbtn_hold_t h = {0};
    uint32_t now = (uint32_t)-1500, at = 0;
    run(&h, &now, false, 100, 100, NULL);
    uint32_t start = now;
    CHECK_EQ(run(&h, &now, true, 5000, 100, &at), 1);
    CHECK_EQ((uint32_t)(at - start), PWRBTN_HOLD_MS);
}

TEST_MAIN(
    RUN(a_hold_counts_once_at_three_seconds);
    RUN(shorter_presses_dont_count_or_add_up);
    RUN(a_button_down_since_boot_counts_only_after_it_was_up);
    RUN(readings_too_far_apart_start_the_hold_again);
    RUN(the_clock_may_wrap);
)

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wifi_addrask.c: when the request for an address is sent again while
// joining.

#include "net/wifi_addrask.h"
#include "test.h"

#define MAX_ASKS 32

// Looks every `step` ms from *t for `ms` with the same view; the times of the askings go to
// at[] from *n on, counted from `base`.
static void run(wifi_addrask_t *a, uint32_t *t, unsigned ms, unsigned step, bool waiting,
                uint32_t base, uint32_t at[MAX_ASKS], unsigned *n) {
    for (unsigned i = 0; i < ms / step; i++) {
        *t += step;
        if (wifi_addrask_poll(a, *t, waiting) && *n < MAX_ASKS)
            at[(*n)++] = *t - base;
    }
}

// Without a wait for an address nothing is ever asked, and no look is wanted.
TEST(nothing_without_a_wait) {
    wifi_addrask_t a = {0};
    uint32_t t = 0, at[MAX_ASKS];
    unsigned n = 0;
    run(&a, &t, 60000, 10, false, 0, at, &n);
    CHECK_EQ(n, 0);
    CHECK_EQ(wifi_addrask_due(&a, t), UINT32_MAX);
}

// Looked at every millisecond, the askings come 50, 150, 350, 750, 1550 and 3150 ms after the
// wait was first seen, and then never again however long it lasts.
TEST(the_times_and_the_bound) {
    wifi_addrask_t a = {0};
    uint32_t t = 1000, at[MAX_ASKS];
    unsigned n = 0;
    CHECK(!wifi_addrask_poll(&a, t, true));     // first seen: lwIP has just asked itself
    CHECK_EQ(wifi_addrask_due(&a, t), 50);
    run(&a, &t, 120000, 1, true, 1000, at, &n);
    CHECK_EQ(n, WIFI_ADDRASK_COUNT);
    static const uint32_t want[WIFI_ADDRASK_COUNT] = {50, 150, 350, 750, 1550, 3150};
    for (unsigned i = 0; i < WIFI_ADDRASK_COUNT; i++)
        CHECK_EQ(at[i], want[i]);
    CHECK_EQ(wifi_addrask_due(&a, t), UINT32_MAX);
}

// The main loop's 100 ms looks, helped by wifi_addrask_due(): the same times.
TEST(the_loop_is_told_when_to_look) {
    wifi_addrask_t a = {0};
    uint32_t t = 500, at[MAX_ASKS];
    unsigned n = 0;
    wifi_addrask_poll(&a, t, true);
    for (unsigned i = 0; i < 1000 && n < MAX_ASKS; i++) {
        uint32_t due = wifi_addrask_due(&a, t);
        t += due < 100 ? due : 100;
        if (wifi_addrask_poll(&a, t, true))
            at[n++] = t - 500;
    }
    CHECK_EQ(n, WIFI_ADDRASK_COUNT);
    CHECK_EQ(at[0], 50);
    CHECK_EQ(at[1], 150);
    CHECK_EQ(at[5], 3150);
}

// Looks every 100 ms only: each asking at the first look after it is due, the next counted
// from there, so none comes sooner than its gap.
TEST(slow_looks_keep_the_gaps) {
    wifi_addrask_t a = {0};
    uint32_t t = 0, at[MAX_ASKS];
    unsigned n = 0;
    wifi_addrask_poll(&a, t, true);
    run(&a, &t, 60000, 100, true, 0, at, &n);
    CHECK_EQ(n, WIFI_ADDRASK_COUNT);
    CHECK_EQ(at[0], 100);
    CHECK_EQ(at[1], 200);
    CHECK_EQ(at[2], 400);
    CHECK_EQ(at[3], 800);
    CHECK_EQ(at[4], 1600);
    CHECK_EQ(at[5], 3200);
}

// A main loop that stood still for seconds asks once when it looks again, not once for each
// time missed.
TEST(a_late_look_asks_once) {
    wifi_addrask_t a = {0};
    uint32_t t = 0;
    wifi_addrask_poll(&a, t, true);
    CHECK(wifi_addrask_poll(&a, 5000, true));
    CHECK(!wifi_addrask_poll(&a, 5001, true));
    CHECK_EQ(wifi_addrask_due(&a, 5001), 99);   // the second gap, from the late asking
    CHECK(!wifi_addrask_poll(&a, 5099, true));
    CHECK(wifi_addrask_poll(&a, 5100, true));
}

// With the address there (or the link gone, or DHCP no longer asking) nothing more is asked,
// whatever was due.
TEST(nothing_once_the_wait_is_over) {
    wifi_addrask_t a = {0};
    uint32_t t = 0, at[MAX_ASKS];
    unsigned n = 0;
    wifi_addrask_poll(&a, t, true);
    run(&a, &t, 200, 10, true, 0, at, &n);
    CHECK_EQ(n, 2);                             // at 50 and 150 ms
    run(&a, &t, 60000, 10, false, 0, at, &n);
    CHECK_EQ(n, 2);
    CHECK_EQ(wifi_addrask_due(&a, t), UINT32_MAX);
}

// A wait that begins again (the link was lost and is back, a lease was refused) is asked for
// like the first: lwIP starts anew then as well.
TEST(a_new_wait_starts_over) {
    wifi_addrask_t a = {0};
    uint32_t t = 0, at[MAX_ASKS];
    unsigned n = 0;
    wifi_addrask_poll(&a, t, true);
    run(&a, &t, 60000, 10, true, 0, at, &n);
    CHECK_EQ(n, WIFI_ADDRASK_COUNT);
    CHECK(!wifi_addrask_poll(&a, t + 10, false));
    t += 20;
    uint32_t base = t;
    n = 0;
    CHECK(!wifi_addrask_poll(&a, t, true));
    run(&a, &t, 60000, 10, true, base, at, &n);
    CHECK_EQ(n, WIFI_ADDRASK_COUNT);
    CHECK_EQ(at[0], 50);
    CHECK_EQ(at[5], 3150);
}

// The millisecond clock going round (49.7 days up) neither loses an asking nor adds one.
TEST(the_clock_wraps) {
    wifi_addrask_t a = {0};
    uint32_t t = 0xffffffe0u, at[MAX_ASKS];
    unsigned n = 0;
    wifi_addrask_poll(&a, t, true);
    CHECK_EQ(wifi_addrask_due(&a, t), 50);
    run(&a, &t, 10000, 1, true, 0xffffffe0u, at, &n);
    CHECK_EQ(n, WIFI_ADDRASK_COUNT);
    CHECK_EQ(at[0], 50);
    CHECK_EQ(at[5], 3150);
}

TEST_MAIN(
    RUN(nothing_without_a_wait);
    RUN(the_times_and_the_bound);
    RUN(the_loop_is_told_when_to_look);
    RUN(slow_looks_keep_the_gaps);
    RUN(a_late_look_asks_once);
    RUN(nothing_once_the_wait_is_over);
    RUN(a_new_wait_starts_over);
    RUN(the_clock_wraps);
)

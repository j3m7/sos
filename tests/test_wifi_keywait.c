// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wifi_keywait.c: how long the chip waits for the first message of the
// key exchange, by round.

#include "net/wifi_keywait.h"
#include "test.h"

// Polls every 100 ms from *t for `ms` with the same view; returns the last wait asked for
// (0: none) and how many were asked for in *sets.
static unsigned run(wifi_keywait_t *k, uint32_t *t, unsigned ms, bool waiting, bool up,
                    unsigned *sets) {
    unsigned last = 0;
    for (unsigned i = 0; i < ms / 100; i++) {
        *t += 100;
        unsigned w = wifi_keywait_poll(k, *t, waiting, up);
        if (w) {
            last = w;
            (*sets)++;
        }
    }
    return last;
}

// Before any join request nothing is ever set.
TEST(idle_sets_nothing) {
    wifi_keywait_t k = {0};
    uint32_t t = 0;
    unsigned sets = 0;
    run(&k, &t, 1000, false, false, &sets);
    run(&k, &t, 1000, true, false, &sets);
    run(&k, &t, 1000, false, true, &sets);
    CHECK_EQ(sets, 0);
}

// A good join: short wait at the request, nothing while the chip scans and waits, the
// driver's wait back once the link is up, and nothing after that.
TEST(good_join) {
    wifi_keywait_t k = {0};
    uint32_t t = 5000;
    unsigned sets = 0;
    CHECK_EQ(wifi_keywait_join(&k), WIFI_KEYWAIT_FIRST_MS);
    CHECK_EQ(run(&k, &t, 2900, false, false, &sets), 0);    // the chip's search
    CHECK_EQ(sets, 0);
    CHECK_EQ(run(&k, &t, 100, true, false, &sets), 0);      // associated, a poll lands before the keys
    CHECK_EQ(run(&k, &t, 100, false, true, &sets), WIFI_KEYWAIT_LATER_MS);
    CHECK_EQ(sets, 1);
    run(&k, &t, 5000, false, true, &sets);
    run(&k, &t, 500, true, false, &sets);                   // the chip joins again by itself, later
    run(&k, &t, 500, false, false, &sets);
    CHECK_EQ(sets, 1);
}

// The keys usually come between two polls: the chip is never seen waiting.
TEST(good_join_never_seen_waiting) {
    wifi_keywait_t k = {0};
    uint32_t t = 0;
    unsigned sets = 0;
    wifi_keywait_join(&k);
    run(&k, &t, 2900, false, false, &sets);
    CHECK_EQ(run(&k, &t, 100, false, true, &sets), WIFI_KEYWAIT_LATER_MS);
    CHECK_EQ(sets, 1);
}

// A round given up: nothing is set while the chip waits; the driver's wait goes in at the first
// poll that sees the round over, once, so every later round of this join has it.
TEST(round_given_up) {
    wifi_keywait_t k = {0};
    uint32_t t = 0;
    unsigned sets = 0;
    wifi_keywait_join(&k);
    run(&k, &t, 2900, false, false, &sets);
    CHECK_EQ(run(&k, &t, 1000, true, false, &sets), 0);     // waiting: never touched
    CHECK_EQ(sets, 0);
    CHECK_EQ(wifi_keywait_poll(&k, t + 100, false, false), WIFI_KEYWAIT_LATER_MS);
    t += 100;
    // the second and third rounds, both given up too, and then the link: nothing more
    run(&k, &t, 1400, false, false, &sets);
    run(&k, &t, 5000, true, false, &sets);
    run(&k, &t, 1400, false, false, &sets);
    run(&k, &t, 5000, true, false, &sets);
    run(&k, &t, 1400, false, false, &sets);
    run(&k, &t, 300, false, true, &sets);
    CHECK_EQ(sets, 0);
}

// Each join request starts over: `wifi connect`, the attempt after a failed one, the join after
// a dropped link and the request repeated while the network isn't found all come through
// wifi_keywait_join().
TEST(each_join_request_starts_over) {
    wifi_keywait_t k = {0};
    uint32_t t = 0;
    unsigned sets = 0;
    for (int i = 0; i < 3; i++) {
        sets = 0;
        CHECK_EQ(wifi_keywait_join(&k), WIFI_KEYWAIT_FIRST_MS);
        run(&k, &t, 2900, false, false, &sets);
        run(&k, &t, 1000, true, false, &sets);
        CHECK_EQ(sets, 0);
        CHECK_EQ(run(&k, &t, 100, false, false, &sets), WIFI_KEYWAIT_LATER_MS);
        run(&k, &t, 1400, false, false, &sets);
        CHECK_EQ(run(&k, &t, 100, true, false, &sets), 0);
        run(&k, &t, 100, false, true, &sets);               // the second round worked
        CHECK_EQ(sets, 1);
    }
    // a request repeated before any association (the network wasn't found)
    sets = 0;
    wifi_keywait_join(&k);
    run(&k, &t, 3000, false, false, &sets);
    CHECK_EQ(wifi_keywait_join(&k), WIFI_KEYWAIT_FIRST_MS);
    run(&k, &t, 3000, false, false, &sets);
    CHECK_EQ(sets, 0);
}

// A join request while the chip waits (the attempt's deadline, `wifi connect`): it starts over,
// and the old round's end isn't taken for a round given up.
TEST(join_request_while_waiting) {
    wifi_keywait_t k = {0};
    wifi_keywait_join(&k);
    CHECK_EQ(wifi_keywait_poll(&k, 1000, true, false), 0);
    CHECK_EQ(wifi_keywait_join(&k), WIFI_KEYWAIT_FIRST_MS);
    CHECK_EQ(wifi_keywait_poll(&k, 1100, false, false), 0);
    CHECK_EQ(wifi_keywait_poll(&k, 4000, true, false), 0);
    CHECK_EQ(wifi_keywait_poll(&k, 4100, false, true), WIFI_KEYWAIT_LATER_MS);
}

// The main loop stood still across the end of a round: the next round's wait may be running, so
// nothing is set. The round after that, seen in time, gets the driver's wait.
TEST(late_look_sets_nothing) {
    wifi_keywait_t k = {0};
    uint32_t t = 0;
    unsigned sets = 0;
    wifi_keywait_join(&k);
    run(&k, &t, 2900, false, false, &sets);
    run(&k, &t, 500, true, false, &sets);
    t += WIFI_KEYWAIT_FRESH_MS + 1;                         // a stall
    CHECK_EQ(wifi_keywait_poll(&k, t, false, false), 0);
    CHECK_EQ(run(&k, &t, 1000, false, false, &sets), 0);
    CHECK_EQ(run(&k, &t, 1000, true, false, &sets), 0);     // the second round, short as well
    CHECK_EQ(run(&k, &t, 100, false, false, &sets), WIFI_KEYWAIT_LATER_MS);
    CHECK_EQ(sets, 1);
}

// Exactly at the limit still counts as seen in time.
TEST(fresh_limit) {
    wifi_keywait_t k = {0};
    wifi_keywait_join(&k);
    CHECK_EQ(wifi_keywait_poll(&k, 1000, true, false), 0);
    CHECK_EQ(wifi_keywait_poll(&k, 1000 + WIFI_KEYWAIT_FRESH_MS, false, false),
             WIFI_KEYWAIT_LATER_MS);
}

// A stall that ends with the link up: the keys are there, the driver's wait goes back.
TEST(stall_then_up) {
    wifi_keywait_t k = {0};
    wifi_keywait_join(&k);
    CHECK_EQ(wifi_keywait_poll(&k, 1000, true, false), 0);
    CHECK_EQ(wifi_keywait_poll(&k, 9000, false, true), WIFI_KEYWAIT_LATER_MS);
    CHECK_EQ(wifi_keywait_poll(&k, 9100, false, true), 0);
}

// The clock's wrap doesn't make a look late.
TEST(clock_wrap) {
    wifi_keywait_t k = {0};
    wifi_keywait_join(&k);
    CHECK_EQ(wifi_keywait_poll(&k, 0xffffffc0u, true, false), 0);
    CHECK_EQ(wifi_keywait_poll(&k, 0x00000024u, false, false), WIFI_KEYWAIT_LATER_MS);
    // and a late look across the wrap is still late
    wifi_keywait_join(&k);
    CHECK_EQ(wifi_keywait_poll(&k, 0xfffff000u, true, false), 0);
    CHECK_EQ(wifi_keywait_poll(&k, 0x00000100u, false, false), 0);
}

// Connected, and the chip associates again: keys that come in time are no loss.
TEST(lost_while_up) {
    uint32_t since = 0;
    CHECK(!wifi_keywait_lost(&since, 1000, false));
    CHECK(!wifi_keywait_lost(&since, 2000, true));
    CHECK(!wifi_keywait_lost(&since, 3000, false));         // the keys came
    CHECK(!wifi_keywait_lost(&since, 4000, true));
    CHECK(!wifi_keywait_lost(&since, 4000 + WIFI_KEYWAIT_LOST_MS - 1, true));
    CHECK(wifi_keywait_lost(&since, 4000 + WIFI_KEYWAIT_LOST_MS, true));
    since = 0;                                              // the clock at 0, and its wrap
    CHECK(!wifi_keywait_lost(&since, 0, true));
    CHECK(wifi_keywait_lost(&since, WIFI_KEYWAIT_LOST_MS + 1, true));
    since = 0;
    CHECK(!wifi_keywait_lost(&since, 0xffffff00u, true));
    CHECK(!wifi_keywait_lost(&since, 0x00000100u, true));
    CHECK(wifi_keywait_lost(&since, 0x00001000u, true));
}

TEST_MAIN(
    RUN(idle_sets_nothing);
    RUN(good_join);
    RUN(good_join_never_seen_waiting);
    RUN(round_given_up);
    RUN(each_join_request_starts_over);
    RUN(join_request_while_waiting);
    RUN(late_look_sets_nothing);
    RUN(fresh_limit);
    RUN(stall_then_up);
    RUN(clock_wrap);
    RUN(lost_while_up);
)

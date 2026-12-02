// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/ledpat.c: the board LED's status patterns (#709).
#include "core/ledpat.h"
#include "test.h"

#define FINE {.card_ok = true, .net_ok = true, .clock_ok = true, .lua_running = false}

// Every state, as 4 bits: the pattern is the highest-priority problem, else Lua, else the
// heartbeat.
TEST(the_pick_follows_the_priority_order) {
    for (unsigned bits = 0; bits < 16; bits++) {
        ledpat_state_t s = {
            .card_ok = !(bits & 1), .net_ok = !(bits & 2), .clock_ok = !(bits & 4),
            .lua_running = (bits & 8) != 0,
        };
        ledpat_t want = (bits & 1)   ? LEDPAT_CARD
                        : (bits & 2) ? LEDPAT_NET
                        : (bits & 4) ? LEDPAT_CLOCK
                        : (bits & 8) ? LEDPAT_LUA
                                     : LEDPAT_HEARTBEAT;
        CHECK_EQ(ledpat_pick(&s), want);
    }
}

// Each pattern: on first, steps alternating, a whole period, a few changes only, every step
// long enough to see.
TEST(every_pattern_fills_one_period_and_is_cheap) {
    for (int p = 0; p < LEDPAT_COUNT; p++) {
        const ledpat_def_t *d = ledpat_def((ledpat_t)p);
        CHECK(d->name != NULL);
        CHECK(d->steps >= 2 && d->steps <= LEDPAT_STEPS_MAX);
        CHECK(d->steps % 2 == 0);           // ends dark: the next period's first step is a change
        unsigned sum = 0;
        for (unsigned i = 0; i < d->steps; i++) {
            CHECK(d->ms[i] >= 50);
            sum += d->ms[i];
        }
        CHECK_EQ(sum, LEDPAT_PERIOD_MS);
    }
    CHECK_EQ(ledpat_def(LEDPAT_HEARTBEAT)->ms[0], 50);     // today's heartbeat, unchanged
    CHECK_EQ(ledpat_def(LEDPAT_HEARTBEAT)->ms[1], 1950);
}

// Told apart at a glance: different counts of blinks, or light or dark at least 3x as long.
TEST(the_patterns_differ_in_blinks_or_light) {
    unsigned blinks[LEDPAT_COUNT], lit[LEDPAT_COUNT];
    for (int p = 0; p < LEDPAT_COUNT; p++) {
        const ledpat_def_t *d = ledpat_def((ledpat_t)p);
        blinks[p] = d->steps / 2;
        lit[p] = 0;
        for (unsigned i = 0; i < d->steps; i += 2)
            lit[p] += d->ms[i];
    }
    CHECK_EQ(blinks[LEDPAT_CARD], 3);
    CHECK_EQ(blinks[LEDPAT_NET], 2);
    for (int a = 0; a < LEDPAT_COUNT; a++)
        for (int b = a + 1; b < LEDPAT_COUNT; b++)
            CHECK(blinks[a] != blinks[b] || lit[a] * 3 <= lit[b] || lit[b] * 3 <= lit[a] ||
                  (2000 - lit[a]) * 3 <= 2000 - lit[b] || (2000 - lit[b]) * 3 <= 2000 - lit[a]);
}

// Plays one period of whatever the player is on; returns the pattern and checks the steps.
static ledpat_t play_period(ledpat_player_t *pl, const ledpat_state_t *s) {
    bool on;
    unsigned total = 0, n = 0;
    uint32_t ms = ledpat_step(pl, s, &on);
    ledpat_t p = pl->pat;
    const ledpat_def_t *d = ledpat_def(p);
    for (;;) {
        CHECK_EQ(on, n % 2 == 0);
        CHECK_EQ(ms, d->ms[n]);
        total += ms;
        if (++n == d->steps)
            break;
        ms = ledpat_step(pl, s, &on);
        CHECK(pl->pat == p);
    }
    CHECK_EQ(total, LEDPAT_PERIOD_MS);
    return p;
}

TEST(the_player_plays_whole_periods_and_returns_to_the_heartbeat) {
    ledpat_player_t pl;
    ledpat_start(&pl);
    ledpat_state_t fine = FINE, no_card = FINE, no_net = FINE, no_clock = FINE, lua = FINE;
    no_card.card_ok = false;
    no_net.net_ok = false;
    no_clock.clock_ok = false;
    lua.lua_running = true;
    CHECK_EQ(play_period(&pl, &fine), LEDPAT_HEARTBEAT);
    CHECK_EQ(play_period(&pl, &no_card), LEDPAT_CARD);
    CHECK_EQ(play_period(&pl, &no_card), LEDPAT_CARD);
    CHECK_EQ(play_period(&pl, &fine), LEDPAT_HEARTBEAT);          // the card back
    CHECK_EQ(play_period(&pl, &no_net), LEDPAT_NET);
    CHECK_EQ(play_period(&pl, &fine), LEDPAT_HEARTBEAT);
    CHECK_EQ(play_period(&pl, &no_clock), LEDPAT_CLOCK);
    CHECK_EQ(play_period(&pl, &fine), LEDPAT_HEARTBEAT);
    CHECK_EQ(play_period(&pl, &lua), LEDPAT_LUA);
    CHECK_EQ(play_period(&pl, &fine), LEDPAT_HEARTBEAT);
}

// A state that changes mid-period waits for the next one: a pattern is never cut short.
TEST(a_change_mid_period_waits_for_the_next) {
    ledpat_player_t pl;
    ledpat_start(&pl);
    ledpat_state_t fine = FINE, no_card = FINE;
    no_card.card_ok = false;
    bool on;
    CHECK_EQ(ledpat_step(&pl, &no_card, &on), 120);       // the card pattern's first blink
    CHECK(on);
    CHECK_EQ(ledpat_step(&pl, &fine, &on), 250);          // the card is back: still the card's
    CHECK(!on);
    for (int i = 0; i < 4; i++)
        ledpat_step(&pl, &fine, &on);
    CHECK_EQ(pl.pat, LEDPAT_CARD);
    CHECK_EQ(ledpat_step(&pl, &fine, &on), 50);           // the next period: the heartbeat
    CHECK(on);
    CHECK_EQ(pl.pat, LEDPAT_HEARTBEAT);
}

// The LED changes at most 6 times in a period (each a bus transaction on a Pico 2 W).
TEST(changes_per_period_are_few) {
    for (int p = 0; p < LEDPAT_COUNT; p++)
        CHECK(ledpat_def((ledpat_t)p)->steps <= 6);
    CHECK_EQ(ledpat_def(LEDPAT_HEARTBEAT)->steps, 2);      // as today
}

TEST(an_unknown_pattern_is_the_heartbeat) {
    CHECK(ledpat_def(LEDPAT_COUNT) == ledpat_def(LEDPAT_HEARTBEAT));
    CHECK(ledpat_def((ledpat_t)-1) == ledpat_def(LEDPAT_HEARTBEAT));
}

TEST_MAIN(
    RUN(the_pick_follows_the_priority_order);
    RUN(every_pattern_fills_one_period_and_is_cheap);
    RUN(the_patterns_differ_in_blinks_or_light);
    RUN(the_player_plays_whole_periods_and_returns_to_the_heartbeat);
    RUN(a_change_mid_period_waits_for_the_next);
    RUN(changes_per_period_are_few);
    RUN(an_unknown_pattern_is_the_heartbeat);
)

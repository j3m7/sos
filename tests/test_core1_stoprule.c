// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/core1_stoprule.c: when a task that ignores a stop is cut off. Each test looks at a task
// every `step` ms, as core 0's loop does, until the verdict or `limit` seconds.

#include "core/core1.h"
#include "core/core1_stoprule.h"
#include "test.h"

#define PATIENCE 10

static core1_stop_t rule;
static core1_stop_look_t look;
static core1_stop_verdict_t verdict;

static void begin(void) {
    rule = (core1_stop_t){0};
    verdict = CORE1_STOP_GOES_ON;
    look = (core1_stop_look_t){.asked = true, .waiting = CORE1_WAIT_NONE, .waits = 7, .beats = 100,
                               .now_us = 5000000};
    CHECK_EQ(core1_stop_judge(&rule, &look, PATIENCE), CORE1_STOP_GOES_ON);
}

// The seconds until the verdict, or `limit`.
static unsigned run(void (*change)(unsigned i), unsigned step_ms, unsigned limit) {
    uint64_t from = look.now_us;
    for (unsigned i = 0; verdict == CORE1_STOP_GOES_ON && look.now_us - from < limit * 1000000ull; i++) {
        look.now_us += step_ms * 1000u;
        if (change)
            change(i);
        verdict = core1_stop_judge(&rule, &look, PATIENCE);
    }
    return (unsigned)((look.now_us - from) / 1000000);
}

static void beats(unsigned i) { (void)i; look.beats++; }

// A new request each time, and each look falls into one.
static void asks(unsigned i) {
    (void)i;
    look.waits++;
    look.waiting = CORE1_WAIT_CORE0;
}

// The same, seen in a wait only now and then.
static void asks_seen_rarely(unsigned i) {
    look.waits += 3;
    look.waiting = i % 40 ? CORE1_WAIT_NONE : CORE1_WAIT_CORE0;
}

TEST(silence_ends_at_the_patience) {
    begin();
    CHECK_EQ(run(NULL, 100, 100), PATIENCE);
    CHECK_EQ(verdict, CORE1_STOP_IGNORED);
}

TEST(new_waits_are_no_progress) {
    begin();
    CHECK_EQ(run(asks, 100, 100), PATIENCE);
    CHECK_EQ(verdict, CORE1_STOP_IGNORED);
    begin();
    CHECK_EQ(run(asks_seen_rarely, 100, 100), PATIENCE);
    CHECK_EQ(verdict, CORE1_STOP_IGNORED);
}

TEST(one_long_wait_is_let_go_on) {
    begin();
    look.waiting = CORE1_WAIT_CORE0;
    look.waits++;
    CHECK_EQ(run(NULL, 100, 40), 40);
    CHECK_EQ(verdict, CORE1_STOP_GOES_ON);
    look.waiting = CORE1_WAIT_NONE;         // answered, and then silence: the patience from here, less
    unsigned s = run(NULL, 100, 100);       // the one look before the wait was the same at two
    CHECK(s == PATIENCE || s == PATIENCE - 1);
    CHECK_EQ(verdict, CORE1_STOP_IGNORED);
}

TEST(a_beat_starts_the_patience_again_but_not_for_ever) {
    begin();
    CHECK_EQ(run(NULL, 100, 9), 9);
    look.beats++;
    CHECK_EQ(run(NULL, 100, 9), 9);
    CHECK_EQ(verdict, CORE1_STOP_GOES_ON);
    begin();
    CHECK_EQ(run(beats, 100, 200), CORE1_STOP_TOTAL_S);
    CHECK_EQ(verdict, CORE1_STOP_TOO_LONG);
}

TEST(a_beat_counts_as_the_counter_wraps) {
    begin();
    look.beats = UINT32_MAX;
    core1_stop_judge(&rule, &look, PATIENCE);
    CHECK_EQ(run(NULL, 100, 9), 9);
    look.beats++;                           // 0
    CHECK_EQ(run(NULL, 100, 9), 9);
    CHECK_EQ(verdict, CORE1_STOP_GOES_ON);
}

// 50 s of beats before and after: the total starts afresh too.
TEST(the_total_starts_afresh_after_a_prompt_or_a_stop_taken_back) {
    for (int prompt = 0; prompt < 2; prompt++) {
        begin();
        CHECK_EQ(run(beats, 100, 50), 50);
        if (prompt)
            look.waiting = CORE1_WAIT_LINE;
        else
            look.asked = false;
        CHECK_EQ(core1_stop_judge(&rule, &look, PATIENCE), CORE1_STOP_GOES_ON);
        look.waiting = CORE1_WAIT_NONE;
        look.asked = true;
        CHECK_EQ(run(beats, 100, 50), 50);
        CHECK_EQ(verdict, CORE1_STOP_GOES_ON);
    }
}

TEST(one_wait_without_end_is_cut_off_at_the_total) {
    begin();
    look.waiting = CORE1_WAIT_OUTPUT;
    CHECK_EQ(run(NULL, 100, 200), CORE1_STOP_TOTAL_S);
    CHECK_EQ(verdict, CORE1_STOP_TOO_LONG);
}

// Ctrl-C at Lua's prompt leaves the stop asked until the next line.
TEST(a_prompt_may_wait_for_its_line) {
    begin();
    look.waiting = CORE1_WAIT_LINE;
    CHECK_EQ(run(NULL, 100, 1000), 1000);
    CHECK_EQ(verdict, CORE1_STOP_GOES_ON);
}

// Core 0 was busy for 30 s: the task had no chance to be seen.
TEST(time_core_0_did_not_look_hardly_counts) {
    begin();
    look.now_us += 30000000;
    CHECK_EQ(core1_stop_judge(&rule, &look, PATIENCE), CORE1_STOP_GOES_ON);
    CHECK_EQ(run(NULL, 100, 9), 9);
    CHECK_EQ(verdict, CORE1_STOP_GOES_ON);
}

TEST(a_stop_taken_back_starts_afresh) {
    begin();
    run(NULL, 100, 9);
    look.asked = false;
    CHECK_EQ(run(NULL, 100, 100), 100);
    look.asked = true;
    CHECK_EQ(run(NULL, 100, 9), 9);
    CHECK_EQ(verdict, CORE1_STOP_GOES_ON);
}

TEST_MAIN(
    RUN(silence_ends_at_the_patience);
    RUN(new_waits_are_no_progress);
    RUN(one_long_wait_is_let_go_on);
    RUN(a_beat_starts_the_patience_again_but_not_for_ever);
    RUN(a_beat_counts_as_the_counter_wraps);
    RUN(the_total_starts_afresh_after_a_prompt_or_a_stop_taken_back);
    RUN(one_wait_without_end_is_cut_off_at_the_total);
    RUN(a_prompt_may_wait_for_its_line);
    RUN(time_core_0_did_not_look_hardly_counts);
    RUN(a_stop_taken_back_starts_afresh);
)

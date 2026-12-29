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
    look = (core1_stop_look_t){.asked = true, .waiting = CORE1_WAIT_NONE, .prompt = true, .waits = 7,
                               .beats = 100, .now_us = 5000000};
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

// --- a task that writes its heartbeat as it likes (docs/design/script-box.md §3) ----------------

// It says it waits for a line, and core 0 has no prompt open for it: a task that runs.
static void says_line(unsigned i) { (void)i; look.waiting = CORE1_WAIT_LINE; }
static void says_line_and_beats(unsigned i) { look.waiting = CORE1_WAIT_LINE; look.beats += i; }
static void says_line_now_and_then(unsigned i) {
    look.waiting = i % 3 ? CORE1_WAIT_LINE : CORE1_WAIT_NONE;
    look.beats++;
    look.waits += i;
}
static void says_no_wait_there_is(unsigned i) { look.waiting = (uint8_t)(5 + i % 250); look.beats++; }
static void says_anything(unsigned i) {
    look.waiting = (uint8_t)(i * 7u);
    look.waits = i * 2654435761u;
    look.beats = i * 40503u;
}

TEST(a_line_the_task_only_says_it_waits_for_is_no_prompt) {
    begin();
    look.prompt = false;
    CHECK_EQ(run(says_line, 100, 1000), PATIENCE);
    CHECK_EQ(verdict, CORE1_STOP_IGNORED);
}

TEST(nothing_a_task_writes_puts_off_the_total) {
    void (*const hostile[])(unsigned) = {says_line_and_beats, says_line_now_and_then, says_no_wait_there_is,
                                         says_anything, beats};
    for (unsigned h = 0; h < sizeof(hostile) / sizeof(hostile[0]); h++)
        for (unsigned step = 20; step <= 500; step += 160) {
            begin();
            look.prompt = false;
            CHECK(run(hostile[h], step, 1000) <= CORE1_STOP_TOTAL_S);
            CHECK(verdict != CORE1_STOP_GOES_ON);
        }
}

// The prompt is core 0's knowledge: when it closes (a line was typed, or the prompt is left), the
// clocks run, whatever the task goes on saying.
TEST(the_clocks_run_once_core_0_closes_the_prompt) {
    begin();
    CHECK_EQ(run(says_line_and_beats, 100, 300), 300);          // at the open prompt: left alone
    CHECK_EQ(verdict, CORE1_STOP_GOES_ON);
    look.prompt = false;
    CHECK(run(says_line_and_beats, 100, 1000) <= CORE1_STOP_TOTAL_S);
    CHECK_EQ(verdict, CORE1_STOP_TOO_LONG);
}

TEST(what_core_0_takes_a_wait_for) {
    for (unsigned w = 0; w < 256; w++) {
        CHECK_EQ(core1_wait_seen((uint8_t)w, true), w <= CORE1_WAIT_SLEEP ? w : CORE1_WAIT_NONE);
        CHECK_EQ(core1_wait_seen((uint8_t)w, false),
                 w <= CORE1_WAIT_SLEEP && w != CORE1_WAIT_LINE ? w : CORE1_WAIT_NONE);
    }
}

// Core 1 was rung for: late after 100 ms that core 0 has seen, whatever a flash write took in between.
TEST(a_ring_is_late_by_what_core_0_saw) {
    core1_ring_t r = {0};
    uint64_t now = 5000000;
    CHECK(!core1_ring_late(&r, now));
    for (int ms = 1; ms < 100; ms++)
        CHECK(!core1_ring_late(&r, now += 1000));
    CHECK(core1_ring_late(&r, now += 1000));
    r = (core1_ring_t){0};
    CHECK(!core1_ring_late(&r, now));
    for (int i = 0; i < 4; i++)
        CHECK(!core1_ring_late(&r, now += 3000000));
    CHECK(core1_ring_late(&r, now += 3000000));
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
    RUN(a_line_the_task_only_says_it_waits_for_is_no_prompt);
    RUN(nothing_a_task_writes_puts_off_the_total);
    RUN(the_clocks_run_once_core_0_closes_the_prompt);
    RUN(what_core_0_takes_a_wait_for);
    RUN(a_ring_is_late_by_what_core_0_saw);
)

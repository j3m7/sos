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
static uint32_t wake_class = WAKE_CORE1;   // ... of this class

static uint64_t fake_clock(void) {
    return now_us;
}

static void fake_wait(uint64_t until_us) {
    waits++;
    last_until = until_us;
    if (wake_on_wait && waits == wake_on_wait) {
        now_us += 100;                  // part of the way, then core 1's request
        loop_wake(wake_class);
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
    wake_class = WAKE_CORE1;
    (void)loop_pass_begin();
    loop_stats_reset();
    loop_step_own(0);
    loop_typing_check(LOOP_TYPING_SSH, NULL);
    loop_typing_check(LOOP_TYPING_CONSOLE, NULL);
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

// --- decision 5's gap -----------------------------------------------------------------------
// The gap's time stays from one test to the next: each starts a second further on.

// A connection that hasn't logged in wakes the loop at once the first time; a second wake from it
// within LOOP_GAP_US waits out the gap.
TEST(a_wake_before_login_is_held_to_the_gap) {
    start(1000000);
    wake_class = WAKE_SSH_PRE;
    wake_on_wait = 1;
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(loop_stats()->by_wake, 1);
    CHECK_EQ(now_us, 1000100);                          // at once
    (void)loop_pass_begin();
    now_us += 200;                                      // the pass's work
    loop_wake(WAKE_SSH_PRE);                            // the next packet, during the pass
    wake_on_wait = 0;
    waits = 0;
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(loop_stats()->by_wake, 2);
    CHECK_EQ(now_us, 1000100 + LOOP_GAP_US);            // not before the gap
    CHECK_EQ(last_until, 1000100 + LOOP_GAP_US);
    CHECK_EQ(loop_stats()->gap_holds, 1);
}

// The web server's clients are strangers too: theirs, alone or with those, keep the same gap.
TEST(the_web_servers_wakes_are_held_too) {
    start(1500000);
    loop_wake(WAKE_HTTPD);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(now_us, 1500000);                          // the first at once
    (void)loop_pass_begin();
    loop_wake(WAKE_HTTPD | WAKE_SSH_PRE);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(now_us, 1500000 + LOOP_GAP_US);
    CHECK_EQ(loop_pass_begin(), WAKE_HTTPD | WAKE_SSH_PRE);
}

// Any other class ends the sleep at once, gap or not.
TEST(another_wake_isnt_held_by_the_gap) {
    start(2000000);
    loop_wake(WAKE_SSH_PRE);
    loop_sleep(fake_clock, fake_wait);
    (void)loop_pass_begin();
    loop_wake(WAKE_SSH_PRE);
    wake_class = WAKE_SSH_IN(0);
    wake_on_wait = 1;
    waits = 0;
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 1);
    CHECK_EQ(now_us, 2000100);                          // the logged-in session's wake, at once
    CHECK_EQ(loop_stats()->by_wake, 2);
}

// A due time before the gap ends the sleep at the due time.
TEST(a_due_time_before_the_gap_ends_the_sleep) {
    start(3000000);
    loop_wake(WAKE_SSH_PRE);
    loop_sleep(fake_clock, fake_wait);                  // gap until 3001000
    (void)loop_pass_begin();
    now_us = 3000990;
    loop_due(3001000 - 5);
    loop_wake(WAKE_SSH_PRE);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(now_us, 3000995);                          // the due time came first
    CHECK_EQ(loop_stats()->by_due, 1);
}

// --- loop_step_more() ----------------------------------------------------------------------

static bool typing_now;
static uint32_t typing_own;
static bool fake_typing(uint32_t own) {
    typing_own = own;
    return typing_now;
}

TEST(a_step_does_one_round_whatever_happens) {
    start(0);
    loop_typing_check(LOOP_TYPING_SSH, fake_typing);
    typing_now = true;
    CHECK(loop_step_more(1000, 1000 + 99999, 5000, 0));  // past the budget, typing: still one
    CHECK(!loop_step_more(1000, 1000 + 99999, 5000, 1));
    CHECK_EQ(loop_stats()->gave_way, 0);                // that was the budget
    CHECK(loop_step_more(2000, 2000, 5000, 0));         // within it, typing: one round, then not
    CHECK(!loop_step_more(2000, 2100, 5000, 1));
    CHECK_EQ(loop_stats()->gave_way, 1);
    typing_now = false;
}

TEST(a_step_ends_with_its_budget) {
    start(0);
    CHECK(loop_step_more(1000, 1000, 5000, 0));
    CHECK(loop_step_more(1000, 5999, 5000, 3));
    CHECK(!loop_step_more(1000, 6000, 5000, 4));
    CHECK_EQ(loop_stats()->gave_way, 0);
}

// Typing that came during the step ends it; what came before the step doesn't (the polls before
// it have handled that).
TEST(typing_during_the_step_ends_it) {
    start(0);
    loop_wake(WAKE_SSH_IN(1));                          // before the step: handled already
    CHECK(loop_step_more(2000, 2000, 5000, 0));
    CHECK(loop_step_more(2000, 2100, 5000, 1));
    loop_wake(WAKE_CORE1);                              // not typing
    CHECK(loop_step_more(2000, 2200, 5000, 2));
    loop_wake(WAKE_CONSOLE);
    CHECK(!loop_step_more(2000, 2300, 5000, 3));
    CHECK_EQ(loop_stats()->gave_way, 1);
    CHECK(loop_step_more(3000, 3000, 5000, 0));         // the next step starts afresh
    CHECK(loop_step_more(3000, 3100, 5000, 1));
}

// A do-while step's first check comes after its first round: that's when its step begins.
TEST(a_step_checked_first_after_a_round_starts_then) {
    start(0);
    loop_wake(WAKE_CONSOLE);
    CHECK(loop_step_more(4000, 4100, 5000, 1));
    loop_wake(WAKE_SSH_IN(0));
    CHECK(!loop_step_more(4000, 4200, 5000, 2));
}

// The stepping session's own SSH wakes don't end its steps (its client's window adjusts); the
// others' do.
TEST(the_stepping_sessions_own_wake_doesnt_count) {
    start(0);
    loop_step_own(WAKE_SSH_IN(2));
    CHECK(loop_step_more(5000, 5000, 5000, 0));
    loop_wake(WAKE_SSH_IN(2));
    CHECK(loop_step_more(5000, 5100, 5000, 1));
    loop_wake(WAKE_SSH_IN(0));
    CHECK(!loop_step_more(5000, 5200, 5000, 2));
    loop_step_own(0);
}

// The state check: input no shell has read yet, given the stepping session.
TEST(input_waiting_in_a_shell_ends_the_step) {
    start(0);
    loop_typing_check(LOOP_TYPING_SSH, fake_typing);
    loop_step_own(WAKE_SSH_IN(1));
    CHECK(loop_step_more(6000, 6000, 5000, 0));
    CHECK(loop_step_more(6000, 6100, 5000, 1));
    CHECK_EQ(typing_own, WAKE_SSH_IN(1));
    typing_now = true;
    CHECK(!loop_step_more(6000, 6200, 5000, 2));
    CHECK_EQ(loop_stats()->gave_way, 1);
    typing_now = false;
    loop_step_own(0);
}

// The console's state check: a keystroke from before the step, still unread, ends it, though its
// wake came before the step began. Either check is enough.
static bool console_unread;
static bool fake_console(uint32_t own) {
    (void)own;
    return console_unread;
}

TEST(console_input_unread_ends_the_step_whenever_it_came) {
    start(0);
    loop_typing_check(LOOP_TYPING_SSH, fake_typing);
    loop_typing_check(LOOP_TYPING_CONSOLE, fake_console);
    loop_wake(WAKE_CONSOLE);
    console_unread = true;
    CHECK(loop_step_more(7000, 7000, 5000, 0));
    CHECK(!loop_step_more(7000, 7100, 5000, 1));
    console_unread = false;                             // the console read it
    CHECK(loop_step_more(8000, 8000, 5000, 0));
    CHECK(loop_step_more(8000, 8100, 5000, 1));
}

// An SFTP session's traffic isn't typing (decision 8): its class ends no step.
TEST(sftp_traffic_doesnt_end_a_step) {
    start(0);
    CHECK(loop_step_more(9000, 9000, 5000, 0));
    loop_wake(WAKE_SSH_SFTP);
    loop_wake(WAKE_SSH_PRE);
    CHECK(loop_step_more(9000, 9100, 5000, 1));
}

// A job's wait (§3.4): a wake of its classes taken by a pass after the one it began waiting in
// ends it; one taken by that pass, or of another class, doesn't.
TEST(a_wait_sees_the_wakes_of_later_passes_only) {
    start(4000000);
    loop_wake(WAKE_CORE1);
    (void)loop_pass_begin();                    // the pass the job's step runs in
    uint32_t since = loop_pass_now();
    CHECK(!loop_woken_since(WAKE_CORE1, since));    // taken before the step: seen by it
    loop_wake(WAKE_CONSOLE);                    // during the step: the next pass takes it
    CHECK(!loop_woken_since(WAKE_CONSOLE, since));
    (void)loop_pass_begin();
    CHECK(loop_woken_since(WAKE_CONSOLE, since));
    CHECK(loop_woken_since(WAKE_CORE1 | WAKE_CONSOLE, since));
    CHECK(!loop_woken_since(WAKE_CORE1 | WAKE_SSH_IN(0), since));
    for (int i = 0; i < 5; i++)                 // passes without its wake don't end it
        (void)loop_pass_begin();
    CHECK(!loop_woken_since(WAKE_SSH_IN(0), since));
    loop_wake(WAKE_SSH_IN(0));
    (void)loop_pass_begin();
    CHECK(loop_woken_since(WAKE_SSH_IN(0), since));
    CHECK(!loop_woken_since(0, since));
}

// loop_wanted(): a poll goes on with its own work until something else is there.
TEST(the_loop_is_wanted_for_anything_but_its_own) {
    start(1000);
    (void)loop_pass_begin();            // start()'s pass asked for nothing
    CHECK(!loop_wanted(WAKE_FILE_CALL, now_us));
    loop_wake(WAKE_FILE_CALL);
    CHECK(!loop_wanted(WAKE_FILE_CALL, now_us));
    for (unsigned i = 0; i < WAKE_CLASSES; i++) {
        uint32_t other = 1u << i;
        if (other == WAKE_FILE_CALL)
            continue;
        loop_wake(other);               // during the pass
        CHECK(loop_wanted(WAKE_FILE_CALL, now_us));
        (void)loop_pass_begin();        // it began this pass: what it is for may come later in it
        CHECK(loop_wanted(WAKE_FILE_CALL, now_us));
        (void)loop_pass_begin();
        CHECK(!loop_wanted(WAKE_FILE_CALL, now_us));
    }
}

TEST(the_loop_is_wanted_when_a_time_is_due) {
    start(1000);
    (void)loop_pass_begin();
    loop_due(1500);
    CHECK(!loop_wanted(WAKE_FILE_CALL, 1499) && loop_wanted(WAKE_FILE_CALL, 1500));
    (void)loop_pass_begin();            // asked for in the pass before, and not again yet
    CHECK(!loop_wanted(WAKE_FILE_CALL, 1499) && loop_wanted(WAKE_FILE_CALL, 1500));
    (void)loop_pass_begin();
    CHECK(!loop_wanted(WAKE_FILE_CALL, 1500));
    loop_due_now();
    CHECK(loop_wanted(WAKE_FILE_CALL, 1));
    (void)loop_pass_begin();
    CHECK(loop_wanted(WAKE_FILE_CALL, 1));
    (void)loop_pass_begin();
    CHECK(!loop_wanted(WAKE_FILE_CALL, 1));
}

TEST(only_the_polls_after_it_count_from_the_last_pass) {
    start(1000);
    (void)loop_pass_begin();
    loop_due(1100);                     // before it: in the next pass they have had their turn when it is asked
    loop_rest_follows();
    CHECK(loop_wanted(WAKE_FILE_CALL, 1100) && loop_due_at() == 1100);
    loop_due(1300);
    (void)loop_pass_begin();
    CHECK(!loop_wanted(WAKE_FILE_CALL, 1299) && loop_wanted(WAKE_FILE_CALL, 1300));
    loop_due_now();
    loop_rest_follows();
    CHECK_EQ(loop_due_at(), 0);
    (void)loop_pass_begin();
    CHECK(!loop_wanted(WAKE_FILE_CALL, 5000));
    loop_rest_follows();
    loop_due_now();
    (void)loop_pass_begin();
    CHECK(loop_wanted(WAKE_FILE_CALL, 1));
}

TEST(a_wake_from_outside_is_told_apart) {
    start(1000);
    (void)loop_pass_begin();
    loop_wake(WAKE_CORE1 | WAKE_LOOP | WAKE_FILE_CALL);
    CHECK(!loop_woken_by(WAKE_OUTSIDE));
    const uint32_t outside[] = { WAKE_CONSOLE, WAKE_CONSOLE_ROOM, WAKE_SSH_PRE, WAKE_SSH_SFTP, WAKE_SSH_IN(0), WAKE_SSH_IN(WAKE_SSH_SLOTS - 1),
                                 WAKE_SSH_ROOM(0), WAKE_SSH_ROOM(WAKE_SSH_SLOTS - 1), WAKE_NET, WAKE_HTTPD };
    for (unsigned i = 0; i < sizeof outside / sizeof *outside; i++) {
        loop_wake(outside[i]);
        CHECK(loop_woken_by(WAKE_OUTSIDE));     // since the pass began
        (void)loop_pass_begin();
        CHECK(loop_woken_by(WAKE_OUTSIDE));     // it began the pass
        (void)loop_pass_begin();
        CHECK(!loop_woken_by(WAKE_OUTSIDE));
    }
}

TEST(taken_bits_start_no_pass_and_the_others_stay) {
    start(1000);
    loop_wake(WAKE_FILE_CALL | WAKE_NET);
    loop_take(WAKE_FILE_CALL);
    CHECK_EQ(loop_pass_begin(), WAKE_NET);
    loop_wake(WAKE_FILE_CALL);
    loop_take(WAKE_FILE_CALL);
    loop_sleep(fake_clock, fake_wait);
    CHECK_EQ(waits, 1);                 // it sleeps
    loop_take(WAKE_FILE_CALL);
    loop_wake(WAKE_FILE_CALL);          // after the take: kept
    CHECK_EQ(loop_pass_begin(), WAKE_FILE_CALL);
}

TEST_MAIN(
    RUN(the_loop_is_wanted_for_anything_but_its_own);
    RUN(the_loop_is_wanted_when_a_time_is_due);
    RUN(only_the_polls_after_it_count_from_the_last_pass);
    RUN(a_wake_from_outside_is_told_apart);
    RUN(taken_bits_start_no_pass_and_the_others_stay);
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
    RUN(a_wake_before_login_is_held_to_the_gap);
    RUN(the_web_servers_wakes_are_held_too);
    RUN(another_wake_isnt_held_by_the_gap);
    RUN(a_due_time_before_the_gap_ends_the_sleep);
    RUN(a_step_does_one_round_whatever_happens);
    RUN(a_step_ends_with_its_budget);
    RUN(typing_during_the_step_ends_it);
    RUN(a_step_checked_first_after_a_round_starts_then);
    RUN(the_stepping_sessions_own_wake_doesnt_count);
    RUN(input_waiting_in_a_shell_ends_the_step);
    RUN(console_input_unread_ends_the_step_whenever_it_came);
    RUN(sftp_traffic_doesnt_end_a_step);
    RUN(a_wait_sees_the_wakes_of_later_passes_only);
)

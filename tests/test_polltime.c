// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/polltime.c: main-loop time per section (test builds).
#include "core/polltime.h"
#include "test.h"

#include <stdio.h>

static const char *const A = "wifi", *const B = "sshd", *const C = "log";

// One pass at `t`: A for `a` us, B for `b` us, C for `c` us; then `sleep` us. Returns the time
// after the sleep.
static uint64_t pass(polltime_t *p, uint64_t t, uint32_t a, uint32_t b, uint32_t c,
                     uint32_t sleep) {
    polltime_pass_begin(p, t);
    polltime_mark(p, A, t);
    t += a;
    polltime_mark(p, B, t);
    t += b;
    polltime_mark(p, C, t);
    t += c;
    polltime_pass_end(p, t);
    return t + sleep;
}

static const polltime_section_t *find(const polltime_t *p, const char *name) {
    for (unsigned i = 0; i < p->count; i++)
        if (strcmp(p->sec[i].name, name) == 0)
            return &p->sec[i];
    return NULL;
}

TEST(sections_add_up_to_the_pass) {
    static polltime_t p;
    polltime_reset(&p, 0);
    uint64_t t = 100;
    for (int i = 0; i < 10; i++)
        t = pass(&p, t, 50, 30, 20, 5000);
    CHECK_EQ(p.count, 3u);
    CHECK_EQ(p.passes, 10u);
    CHECK_EQ(p.work_us, 1000u);
    CHECK_EQ(find(&p, "wifi")->total_us, 500u);
    CHECK_EQ(find(&p, "sshd")->total_us, 300u);
    CHECK_EQ(find(&p, "log")->total_us, 200u);
    CHECK_EQ(find(&p, "wifi")->runs, 10u);
    CHECK_EQ(find(&p, "wifi")->slow, 0u);
    CHECK_EQ(p.sleeps, 9u);                      // between the ten passes
    CHECK_EQ(p.sleep_us, 9u * 5000u);
    CHECK_EQ(p.sleep_max_us, 5000u);
}

static const polltime_call_t *call(const polltime_t *p, const char *name) {
    for (unsigned i = 0; i < p->calls; i++)
        if (strcmp(p->call[i].name, name) == 0)
            return &p->call[i];
    return NULL;
}

TEST(calls_are_counted_by_kind) {
    static polltime_t p;
    polltime_reset(&p, 0);
    polltime_call(&p, "read", 100, true);
    polltime_call(&p, "write", 999, false);      // it has to wait: another look later
    polltime_call(&p, "write", 1000, true);
    char same[] = "read";                        // by its text, not its address
    polltime_call(&p, same, 300, true);
    CHECK_EQ(p.calls, 2u);
    CHECK_EQ(call(&p, "read")->looks, 2u);
    CHECK_EQ(call(&p, "read")->answered, 2u);
    CHECK_EQ(call(&p, "read")->total_us, 400u);
    CHECK_EQ(call(&p, "read")->max_us, 300u);
    CHECK_EQ(call(&p, "read")->slow, 0u);
    CHECK_EQ(call(&p, "write")->looks, 2u);
    CHECK_EQ(call(&p, "write")->answered, 1u);
    CHECK_EQ(call(&p, "write")->slow, 1u);
    polltime_reset(&p, 5);
    CHECK_EQ(p.calls, 2u);
    CHECK_EQ(call(&p, "write")->looks, 0u);
    CHECK_EQ(call(&p, "write")->total_us, 0u);
    CHECK_EQ(call(&p, "write")->max_us, 0u);
}

TEST(too_many_kinds_of_calls_go_to_other) {
    static polltime_t p;
    static char names[POLLTIME_CALLS + 5][8];
    polltime_reset(&p, 0);
    for (unsigned i = 0; i < POLLTIME_CALLS + 5; i++) {
        snprintf(names[i], sizeof names[i], "c%u", i);
        polltime_call(&p, names[i], 1, true);
    }
    CHECK_EQ(p.calls, (unsigned)POLLTIME_CALLS);
    CHECK_EQ(call(&p, "other")->looks, 6u);
    CHECK_EQ(call(&p, "c0")->looks, 1u);
}

TEST(the_longest_pass_is_kept_section_by_section) {
    static polltime_t p;
    polltime_reset(&p, 0);
    uint64_t t = pass(&p, 0, 10, 10, 10, 5000);
    t = pass(&p, t, 10, 600000, 20, 5000);       // a long sshd step
    t = pass(&p, t, 2000, 10, 10, 5000);         // a slow wifi one, shorter than that pass
    CHECK_EQ(p.max_pass_us, 600030u);
    CHECK_EQ(p.worst_us[0], 10u);                // wifi, sshd, log in the order marked
    CHECK_EQ(p.worst_us[1], 600000u);
    CHECK_EQ(p.worst_us[2], 20u);
    CHECK_EQ(find(&p, "sshd")->max_us, 600000u);
    CHECK_EQ(find(&p, "sshd")->slow, 1u);
    CHECK_EQ(find(&p, "wifi")->max_us, 2000u);
    CHECK_EQ(find(&p, "wifi")->slow, 1u);
    CHECK_EQ(find(&p, "log")->slow, 0u);
}

TEST(a_name_marked_twice_in_a_pass_adds_up) {
    static polltime_t p;
    polltime_reset(&p, 0);
    polltime_pass_begin(&p, 0);
    polltime_mark(&p, A, 0);
    polltime_mark(&p, B, 10);
    polltime_mark(&p, A, 30);                    // back to wifi
    polltime_pass_end(&p, 35);
    CHECK_EQ(p.count, 2u);
    CHECK_EQ(find(&p, "wifi")->total_us, 15u);
    CHECK_EQ(find(&p, "wifi")->runs, 1u);        // one pass, not two
    CHECK_EQ(find(&p, "sshd")->total_us, 20u);
}

TEST(a_name_is_found_by_its_text_too) {
    static polltime_t p;
    polltime_reset(&p, 0);
    char other_copy[] = "wifi";                  // the same name at another address
    polltime_pass_begin(&p, 0);
    polltime_mark(&p, A, 0);
    polltime_mark(&p, other_copy, 5);
    polltime_pass_end(&p, 10);
    CHECK_EQ(p.count, 1u);
    CHECK_EQ(find(&p, "wifi")->total_us, 10u);
}

TEST(a_section_not_marked_in_a_pass_isnt_counted_as_run) {
    static polltime_t p;
    polltime_reset(&p, 0);
    uint64_t t = pass(&p, 0, 10, 10, 10, 5000);
    polltime_pass_begin(&p, t);                  // a pass with wifi only
    polltime_mark(&p, A, t);
    polltime_pass_end(&p, t + 10);
    CHECK_EQ(find(&p, "wifi")->runs, 2u);
    CHECK_EQ(find(&p, "sshd")->runs, 1u);
    CHECK_EQ(find(&p, "log")->runs, 1u);
}

TEST(work_before_the_first_mark_counts_for_the_pass_only) {
    static polltime_t p;
    polltime_reset(&p, 0);
    polltime_pass_begin(&p, 0);
    polltime_mark(&p, A, 40);                    // 40 us before any section was named
    polltime_pass_end(&p, 50);
    CHECK_EQ(p.work_us, 50u);
    CHECK_EQ(find(&p, "wifi")->total_us, 10u);
}

TEST(a_reset_clears_counts_but_keeps_names_and_order) {
    static polltime_t p;
    polltime_reset(&p, 0);
    uint64_t t = pass(&p, 0, 10, 2000, 10, 5000);
    polltime_reset(&p, t);
    CHECK_EQ(p.count, 3u);
    CHECK(strcmp(p.sec[1].name, "sshd") == 0);
    CHECK_EQ(p.passes, 0u);
    CHECK_EQ(p.max_pass_us, 0u);
    CHECK_EQ(find(&p, "sshd")->total_us, 0u);
    CHECK_EQ(find(&p, "sshd")->slow, 0u);
    t = pass(&p, t, 1, 2, 3, 5000);
    CHECK_EQ(p.sleeps, 0u);                      // reset between passes: no gap to measure
    CHECK_EQ(p.passes, 1u);
    CHECK_EQ(find(&p, "log")->total_us, 3u);
}

TEST(a_reset_inside_a_pass_counts_only_what_follows) {
    static polltime_t p;
    polltime_reset(&p, 0);
    polltime_pass_begin(&p, 0);
    polltime_mark(&p, A, 0);
    polltime_reset(&p, 100);                     // `load polls reset`, run from a shell poll
    polltime_mark(&p, B, 130);
    polltime_pass_end(&p, 150);
    CHECK_EQ(p.passes, 1u);
    CHECK_EQ(p.work_us, 50u);
    CHECK_EQ(find(&p, "wifi")->total_us, 30u);
    CHECK_EQ(find(&p, "wifi")->runs, 1u);
    CHECK_EQ(find(&p, "sshd")->total_us, 20u);
}

TEST(a_reset_inside_a_pass_measures_the_sleep_after_it) {
    static polltime_t p;
    polltime_reset(&p, 0);
    uint64_t t = pass(&p, 0, 10, 10, 10, 5000);
    polltime_pass_begin(&p, t);                  // the pass that runs `load polls reset`
    polltime_mark(&p, A, t);
    polltime_reset(&p, t + 5);
    polltime_pass_end(&p, t + 20);
    t = pass(&p, t + 20 + 5000, 10, 10, 10, 5000);
    CHECK_EQ(p.passes, 2u);
    CHECK_EQ(p.sleeps, 1u);                      // the gap after the reset's pass
    CHECK_EQ(p.sleep_us, 5000u);
}

TEST(the_zeroed_state_works_without_a_reset) {
    static polltime_t p;                         // as the board's: never reset at boot
    uint64_t t = pass(&p, 1000, 10, 20, 30, 5000);
    t = pass(&p, t, 10, 20, 30, 5000);
    CHECK_EQ(p.count, 3u);
    CHECK_EQ(p.passes, 2u);
    CHECK_EQ(p.work_us, 120u);
    CHECK_EQ(p.sleeps, 1u);
    CHECK_EQ(find(&p, "log")->total_us, 60u);
}

TEST(names_sharing_other_count_one_run_per_pass) {
    static polltime_t p;
    static char names[POLLTIME_SECTIONS + 4][8];
    polltime_reset(&p, 0);
    for (int i = 0; i < POLLTIME_SECTIONS + 4; i++)
        snprintf(names[i], sizeof(names[i]), "s%d", i);
    for (int k = 0; k < 2; k++) {
        uint64_t t = (uint64_t)k * 10000;
        polltime_pass_begin(&p, t);
        for (int i = 0; i < POLLTIME_SECTIONS + 4; i++)
            polltime_mark(&p, names[i], t + (uint64_t)i * 10);
        polltime_pass_end(&p, t + (POLLTIME_SECTIONS + 4) * 10);
    }
    CHECK_EQ(p.sec[POLLTIME_SECTIONS - 1].runs, 2u);         // five names, two passes
    CHECK_EQ(p.sec[POLLTIME_SECTIONS - 1].total_us, 100u);
}

TEST(a_pass_too_long_for_32_bits_is_capped) {
    static polltime_t p;
    polltime_reset(&p, 0);
    polltime_pass_begin(&p, 100);
    polltime_mark(&p, A, 100);
    polltime_pass_end(&p, 100 + 5000000000ull);  // 5000 s: past UINT32_MAX microseconds
    CHECK_EQ(p.max_pass_us, UINT32_MAX);
    CHECK_EQ(find(&p, "wifi")->max_us, UINT32_MAX);
}

TEST(a_clock_going_back_counts_nothing) {
    static polltime_t p;
    polltime_reset(&p, 0);
    polltime_pass_begin(&p, 1000);
    polltime_mark(&p, A, 1000);
    polltime_mark(&p, B, 900);                   // earlier than the mark before it
    polltime_pass_end(&p, 800);                  // and than the pass's start
    CHECK_EQ(find(&p, "wifi")->total_us, 0u);
    CHECK_EQ(p.work_us, 0u);
    polltime_pass_begin(&p, 700);                // before the last pass's end: no sleep
    polltime_pass_end(&p, 710);
    CHECK_EQ(p.sleeps, 0u);
    CHECK_EQ(p.passes, 2u);
}

TEST(names_past_the_table_go_to_other) {
    static polltime_t p;
    static char names[POLLTIME_SECTIONS + 4][8];
    polltime_reset(&p, 0);
    polltime_pass_begin(&p, 0);
    for (int i = 0; i < POLLTIME_SECTIONS + 4; i++) {
        snprintf(names[i], sizeof(names[i]), "s%d", i);
        polltime_mark(&p, names[i], (uint64_t)i * 10);
    }
    polltime_pass_end(&p, (POLLTIME_SECTIONS + 4) * 10);
    CHECK_EQ(p.count, (unsigned)POLLTIME_SECTIONS);
    CHECK(strcmp(p.sec[POLLTIME_SECTIONS - 1].name, "other") == 0);
    CHECK_EQ(p.sec[POLLTIME_SECTIONS - 1].total_us, 50u);    // the last five names
    CHECK_EQ(p.sec[0].total_us, 10u);
}

TEST(marks_outside_a_pass_are_ignored) {
    static polltime_t p;
    polltime_reset(&p, 0);
    polltime_mark(&p, A, 5);
    polltime_pass_end(&p, 10);
    CHECK_EQ(p.count, 0u);
    CHECK_EQ(p.passes, 0u);
}

TEST(card_calls_are_kept_for_all_passes_and_for_the_longest) {
    static polltime_t p;
    polltime_reset(&p, 0);
    polltime_card(&p, 77);                       // outside a pass: ignored
    polltime_pass_begin(&p, 0);
    polltime_card(&p, 30);
    polltime_card(&p, 50);
    polltime_pass_end(&p, 100);                  // the longest pass
    polltime_pass_begin(&p, 200);
    polltime_card(&p, 60);
    polltime_pass_end(&p, 270);
    CHECK_EQ(p.card.calls, 3u);
    CHECK_EQ(p.card.total_us, 140u);
    CHECK_EQ(p.card.max_us, 60u);
    CHECK_EQ(p.worst_card.calls, 2u);
    CHECK_EQ(p.worst_card.total_us, 80u);
    CHECK_EQ(p.worst_card.max_us, 50u);
    polltime_reset(&p, 300);
    CHECK_EQ(p.card.calls, 0u);
    CHECK_EQ(p.worst_card.calls, 0u);
}

TEST_MAIN(
    RUN(sections_add_up_to_the_pass);
    RUN(calls_are_counted_by_kind);
    RUN(too_many_kinds_of_calls_go_to_other);
    RUN(the_longest_pass_is_kept_section_by_section);
    RUN(a_name_marked_twice_in_a_pass_adds_up);
    RUN(a_name_is_found_by_its_text_too);
    RUN(a_section_not_marked_in_a_pass_isnt_counted_as_run);
    RUN(work_before_the_first_mark_counts_for_the_pass_only);
    RUN(a_reset_clears_counts_but_keeps_names_and_order);
    RUN(a_reset_inside_a_pass_counts_only_what_follows);
    RUN(a_reset_inside_a_pass_measures_the_sleep_after_it);
    RUN(the_zeroed_state_works_without_a_reset);
    RUN(names_sharing_other_count_one_run_per_pass);
    RUN(a_pass_too_long_for_32_bits_is_capped);
    RUN(a_clock_going_back_counts_nothing);
    RUN(names_past_the_table_go_to_other);
    RUN(marks_outside_a_pass_are_ignored);
    RUN(card_calls_are_kept_for_all_passes_and_for_the_longest);
)

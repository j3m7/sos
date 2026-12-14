// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/load.c: CPU load accounting (#655).
#include "core/load.h"
#include "test.h"

// Run `seconds` of passes: `work_us` of work, then `sleep_us` of sleep; core 1 busy on the
// passes `core1(i)` says. Returns the time at the end.
static uint64_t run(load_t *l, uint64_t t, unsigned seconds, uint32_t work_us, uint32_t sleep_us,
                    bool (*core1)(unsigned)) {
    uint64_t end = t + (uint64_t)seconds * 1000000u;
    for (unsigned i = 0; t < end; i++) {
        load_pass_begin(l, t);
        t += work_us;
        load_pass_end(l, t, core1 ? core1(i) : false);
        t += sleep_us;
    }
    return t;
}

static bool never(unsigned i) { (void)i; return false; }
static bool every_other(unsigned i) { return i & 1; }
static bool always(unsigned i) { (void)i; return true; }

TEST(a_steady_load_converges_to_its_fraction) {
    load_t l;
    load_init(&l, 1000);
    run(&l, 1000, 900, 2000, 5000, never);       // 2 of 7 ms busy: 28.6 %
    CHECK(load_percent(l.core0[0]) >= 28 && load_percent(l.core0[0]) <= 29);
    CHECK(load_percent(l.core0[1]) >= 27 && load_percent(l.core0[1]) <= 29);   // 15 min in: ~95 %
    CHECK(load_percent(l.core0[2]) >= 17 && load_percent(l.core0[2]) <= 19);   // 1 - e^-1 of it
    CHECK(load_percent(l.core1[0]) == 0);
    CHECK(l.seconds >= 899 && l.seconds <= 900);
}

TEST(the_averages_answer_a_step_at_their_time_constants) {
    load_t l;
    load_init(&l, 0);
    uint64_t t = run(&l, 0, 60, 0, 5000, never);          // a minute idle (passes of no work)
    CHECK(load_percent(l.core0[0]) == 0);
    t = run(&l, t, 60, 5000, 5000, never);                // then 50 % for a minute
    unsigned m1 = load_percent(l.core0[0]), m5 = load_percent(l.core0[1]),
             m15 = load_percent(l.core0[2]);
    CHECK(m1 >= 30 && m1 <= 33);                          // 50 % × (1 - e^-1) = 31.6
    CHECK(m5 >= 8 && m5 <= 10);                           // 50 % × (1 - e^-0.2) = 9.1
    CHECK(m15 >= 3 && m15 <= 4);                          // 50 % × (1 - e^-(1/15)) = 3.2
    CHECK(m1 > m5 && m5 > m15);
}

TEST(full_load_for_fifteen_minutes_stays_at_one_hundred) {
    load_t l;
    load_init(&l, 0);
    run(&l, 0, 900, 7000, 0, always);                     // no sleep at all, core 1 busy too
    CHECK(load_percent(l.core0[0]) == 100);
    CHECK(load_percent(l.core0[1]) >= 95);
    CHECK(load_percent(l.core0[2]) >= 60);
    CHECK(load_percent(l.core1[0]) == 100);
    CHECK(l.core0[0] <= 65536 && l.core1[0] <= 65536);
}

TEST(core_one_is_weighed_by_the_pass_wall_time) {
    load_t l;
    load_init(&l, 0);
    run(&l, 0, 300, 2000, 5000, every_other);             // busy on half the passes
    CHECK(load_percent(l.core1[0]) >= 49 && load_percent(l.core1[0]) <= 51);
    CHECK(load_percent(l.core0[0]) >= 28 && load_percent(l.core0[0]) <= 29);  // unchanged by it
}

TEST(minute_statistics_roll_at_the_boundary) {
    load_t l;
    load_init(&l, 0);
    uint64_t t = run(&l, 0, 59, 2000, 5000, never);
    CHECK(l.last.passes == 0);                            // no complete minute yet
    CHECK(l.cur.passes > 8000 && l.cur.max_us == 2000);
    load_pass_begin(&l, t);
    load_pass_end(&l, t + 40000, false);                  // one long pass of 40 ms
    t = run(&l, t + 45000, 2, 2000, 5000, never);         // past the minute
    CHECK(l.last.passes > 8000);
    CHECK(l.last.max_us == 40000);
    CHECK(load_minute_avg_us(&l.last) >= 2000 && load_minute_avg_us(&l.last) < 2100);
    CHECK(l.cur.passes < 400 && l.cur.max_us == 2000);
}

// Passes only a peer that hasn't logged in woke are counted with the minute's, and roll with it.
TEST(peer_passes_roll_with_the_minute) {
    load_t l;
    load_init(&l, 0);
    uint64_t t = 0;
    for (int i = 0; i < 3000; i++) {
        load_pass_begin(&l, t);
        load_pass_peer(&l);
        load_pass_end(&l, t + 300, false);
        t += 1000;
    }
    CHECK(l.cur.peer_passes == 3000 && l.last.peer_passes == 0);
    run(&l, t, 60, 300, 4700, never);                     // past the minute, no peer
    CHECK(l.last.peer_passes == 3000);                    // the first minute's, all of them
    CHECK(l.cur.peer_passes == 0);
}

TEST(a_pass_longer_than_a_second_counts_for_each_second) {
    load_t l;
    load_init(&l, 0);
    load_pass_begin(&l, 0);
    load_pass_end(&l, 3000000, false);                    // 3 s of work, no sleep
    CHECK(l.seconds == 3);
    CHECK(load_percent(l.core0[0]) >= 4 && load_percent(l.core0[0]) <= 6);   // 3 × 1.65 % steps
    CHECK(l.cur.max_us == 3000000);
}

TEST(percent_rounds) {
    CHECK(load_percent(0) == 0);
    CHECK(load_percent(65536) == 100);
    CHECK(load_percent(32768) == 50);
    CHECK(load_percent(327) == 0);                        // 0.499 %
    CHECK(load_percent(328) == 1);                        // 0.5 %
    load_minute_t m = {0};
    CHECK(load_minute_avg_us(&m) == 0);
}

TEST_MAIN(
    RUN(a_steady_load_converges_to_its_fraction);
    RUN(the_averages_answer_a_step_at_their_time_constants);
    RUN(full_load_for_fifteen_minutes_stays_at_one_hundred);
    RUN(core_one_is_weighed_by_the_pass_wall_time);
    RUN(minute_statistics_roll_at_the_boundary);
    RUN(peer_passes_roll_with_the_minute);
    RUN(a_pass_longer_than_a_second_counts_for_each_second);
    RUN(percent_rounds);
)

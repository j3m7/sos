// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/meter.c: what a `time` line used. The shell's side (every way a line can
// end) is in test_shell_line.c.
#include "core/meter.h"
#include "test.h"

TEST(only_the_entered_time_counts) {
    meter_id_t a = meter_take();
    meter_figures_t f;
    CHECK(a != 0);
    meter_id_t was = meter_enter(a, 1000);
    meter_leave(was, 1500);
    was = meter_enter(a, 9000);                 // 7500 us elsewhere: not counted
    CHECK(meter_read(a, 9100, &f));             // read inside: this part too
    CHECK_EQ(f.cpu_us, 600);
    meter_leave(was, 9200);
    CHECK(meter_read(a, 99999, &f));
    CHECK_EQ(f.cpu_us, 700);
    CHECK(!f.core1);
    meter_drop(&a);
    CHECK_EQ(a, 0);
    CHECK_EQ(meter_in_use(), 0);
}

// Entering none, or the same again, inside a line's step changes nothing; another line's code
// inside it is the other's.
TEST(nesting) {
    meter_id_t a = meter_take(), b = meter_take();
    meter_figures_t f;
    meter_id_t w0 = meter_enter(a, 0);
    meter_id_t w1 = meter_enter(0, 100);
    meter_id_t w2 = meter_enter(a, 200);
    meter_leave(w2, 300);
    meter_leave(w1, 400);
    meter_id_t w3 = meter_enter(b, 500);
    meter_leave(w3, 800);
    meter_leave(w0, 1000);
    CHECK(meter_read(a, 1000, &f));
    CHECK_EQ(f.cpu_us, 700);
    CHECK(meter_read(b, 1000, &f));
    CHECK_EQ(f.cpu_us, 300);
    meter_drop(&a);
    meter_drop(&b);
}

// A number kept after the drop finds nothing, also once the place has a new meter: dropped inside
// its own step, dropped with a task on core 1, dropped twice.
TEST(an_old_number_finds_nothing) {
    meter_id_t a = meter_take(), old = a;
    meter_figures_t f;
    meter_id_t was = meter_enter(a, 0);
    meter_core1_start();
    meter_drop(&a);
    meter_id_t b = meter_take();                // the same place
    CHECK(b != old);
    meter_core1_sample(10000);                  // the old line's task still runs
    meter_leave(was, 5000);
    CHECK(!meter_read(old, 5000, &f));
    CHECK(meter_read(b, 5000, &f));
    CHECK_EQ(f.cpu_us, 0);
    CHECK_EQ(f.core1_ms, 0);
    CHECK(!f.core1);
    meter_drop(&old);                           // not b's
    CHECK_EQ(meter_in_use(), 1);
    meter_core1_end();
    meter_drop(&b);
    CHECK_EQ(meter_in_use(), 0);
    for (int i = 0; i < 1000; i++) {            // a number is never 0, however often taken
        meter_id_t c = meter_take();
        CHECK(c != 0);
        meter_drop(&c);
    }
}

TEST(a_full_table) {
    meter_id_t id[METERS];
    for (int i = 0; i < METERS; i++)
        CHECK((id[i] = meter_take()) != 0);
    CHECK_EQ(meter_take(), 0);
    for (int i = 0; i < METERS; i++)
        meter_drop(&id[i]);
    CHECK_EQ(meter_in_use(), 0);
}

// Core 1's time goes to the line whose step started the task, while other lines run; a task
// nobody's `time` started is nobody's.
TEST(core1_is_the_starters) {
    meter_id_t a = meter_take(), b = meter_take();
    meter_figures_t f;
    meter_id_t was = meter_enter(a, 0);
    meter_core1_start();
    meter_leave(was, 10);
    was = meter_enter(b, 20);
    meter_core1_sample(10000);
    meter_core1_sample(10000);
    meter_leave(was, 30);
    meter_core1_end();
    meter_core1_start();                        // outside any line
    meter_core1_sample(10000);
    meter_core1_end();
    CHECK(meter_read(a, 30, &f));
    CHECK(f.core1);
    CHECK_EQ(f.core1_ms, 20);
    CHECK(meter_read(b, 30, &f));
    CHECK(!f.core1);
    CHECK_EQ(f.core1_ms, 0);
    meter_drop(&a);
    meter_drop(&b);
}

static uint32_t card_r, card_w;
static bool card_known = true;
bool meter_card_sectors(uint32_t *read, uint32_t *written) {
    *read = card_r;
    *written = card_w;
    return card_known;
}

// The sectors moved inside the line's code, a count that wraps included; not those moved outside
// it, nor any while a card job on core 1 moves its own.
TEST(sectors) {
    meter_id_t a = meter_take();
    meter_figures_t f;
    card_r = 0xFFFFFFF0u;
    meter_id_t was = meter_enter(a, 0);
    card_r += 32;
    card_w += 3;
    meter_leave(was, 1);
    card_r += 1000;                             // the log's writer, another line
    was = meter_enter(a, 2);
    card_w += 2;
    meter_leave(was, 3);
    CHECK(meter_read(a, 3, &f));
    CHECK_EQ(f.card_read, 32);
    CHECK_EQ(f.card_written, 5);
    was = meter_enter(a, 4);
    card_known = false;                         // it starts a card job
    card_r += 500;
    meter_leave(was, 5);
    was = meter_enter(a, 6);
    card_known = true;                          // ...which ends during a step
    card_r += 500;
    meter_leave(was, 7);
    was = meter_enter(a, 8);
    card_r += 1;
    meter_leave(was, 9);
    CHECK(meter_read(a, 9, &f));
    CHECK_EQ(f.card_read, 33);
    meter_drop(&a);
}

TEST(connection_bytes) {
    meter_id_t a = meter_take();
    meter_figures_t f;
    meter_net_in(100);                          // nobody's
    meter_id_t was = meter_enter(a, 0);
    meter_net_in(5);
    meter_net_out(7);
    meter_net_in(5);
    meter_leave(was, 1);
    meter_net_out(100);
    CHECK(meter_read(a, 1, &f));
    CHECK_EQ(f.net_in, 10);
    CHECK_EQ(f.net_out, 7);
    meter_drop(&a);
}

static meter_where_t here;
meter_where_t meter_where(void) {
    return here;
}

// The peak of what was taken less what was freed, by pool; core 1's goes to the line that started
// its task, also between that line's steps; an interrupt's and other code's to nobody.
TEST(heap) {
    meter_id_t a = meter_take();
    meter_figures_t f;
    meter_heap(false, 5000);
    meter_id_t was = meter_enter(a, 0);
    meter_heap(false, 1000);
    meter_heap(false, 500);
    meter_heap(false, -1200);
    meter_heap(false, 700);
    here = METER_INTERRUPT;
    meter_heap(false, 9000);
    here = METER_CORE0;
    meter_core1_start();
    meter_leave(was, 1);
    here = METER_CORE1;
    meter_heap(false, 600);
    meter_heap(true, 4000);
    here = METER_CORE0;
    meter_heap(true, 9000);
    CHECK(meter_read(a, 1, &f));
    CHECK_EQ(f.heap_peak[0], 1600);
    CHECK_EQ(f.heap_peak[1], 4000);
    meter_core1_end();
    here = METER_CORE1;
    meter_heap(false, 9000);                    // after the task: nobody's
    here = METER_CORE0;
    CHECK(meter_read(a, 1, &f));
    CHECK_EQ(f.heap_peak[0], 1600);
    meter_drop(&a);
    a = meter_take();                           // a line that only frees: 0, not a huge number
    was = meter_enter(a, 2);
    meter_heap(false, -800);
    meter_leave(was, 3);
    CHECK(meter_read(a, 3, &f));
    CHECK_EQ(f.heap_peak[0], 0);
    meter_drop(&a);
}

TEST(the_memory_of_the_one_that_used_most) {
    meter_figures_t f;
    meter_id_t a = meter_take(), b = meter_take();
    CHECK(meter_read(a, 0, &f) && !f.memory.most);
    meter_memory(a, &(meter_memory_t){.name = "first", .most = 500, .given = 900});
    meter_memory(a, &(meter_memory_t){.name = "small", .most = 499, .given = 5000});
    meter_memory(0, &(meter_memory_t){.name = "nobody's", .most = 9999});
    CHECK(meter_read(a, 0, &f) && f.memory.most == 500 && f.memory.given == 900 && !strcmp(f.memory.name, "first"));
    CHECK(meter_read(b, 0, &f) && !f.memory.most);
    meter_drop(&a);
    a = meter_take();
    CHECK(meter_read(a, 0, &f) && !f.memory.most);
    meter_drop(&a);
    meter_drop(&b);
}

TEST_MAIN(
    RUN(the_memory_of_the_one_that_used_most);
    RUN(heap);
    RUN(sectors);
    RUN(connection_bytes);
    RUN(only_the_entered_time_counts);
    RUN(nesting);
    RUN(an_old_number_finds_nothing);
    RUN(a_full_table);
    RUN(core1_is_the_starters);
)

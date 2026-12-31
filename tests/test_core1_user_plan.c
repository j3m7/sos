// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/core1_user_plan.c: the MPU table of a task that runs without privilege. Checked by asking,
// address by address, what the table lets such a task do.

#include "core/core1_user.h"
#include "test.h"

// The region an address is in, or -1: none, which faults for code without privilege.
static int region_of(const core1_regions_t *t, uint32_t a) {
    int in = -1;
    for (unsigned i = 0; i < t->n; i++) {
        uint32_t base = core1_region_rbar(t, i) & ~31u, last = core1_region_rlar(t, i) | 31u;
        if (a >= base && a <= last) {
            CHECK_EQ(in, -1);
            in = (int)i;
        }
    }
    return in;
}

enum { NOTHING, READ = 1, WRITE = 2, RUN = 4 };

// What code without privilege may do at `a` (Armv8-M: RBAR bit 0 no execute, bit 1 unprivileged too,
// bit 2 read-only).
static unsigned may(const core1_regions_t *t, uint32_t a) {
    int i = region_of(t, a);
    if (i < 0)
        return NOTHING;
    uint32_t rbar = core1_region_rbar(t, (unsigned)i);
    if (!(rbar & 2u))
        return NOTHING;
    return READ | (rbar & 4u ? 0 : WRITE) | (rbar & 1u ? 0 : RUN);
}

// As a Plus 2 W image has them: the image in flash, the reads at the start of .data, .core1_priv
// just before the statics, the stack with its privileged part above, the block, the arena in PSRAM.
static core1_user_mem_t mem(void) {
    return (core1_user_mem_t){
        .image = {0x10000000, 0x1025c0e0},
        .code = {0x20000120, 0x20002000},
        .reads = {0x20002000, 0x20002780},
        .statics = {0x2002a620, 0x2002b2a0},
        .stack = {0x20040000, 0x20048000},
        .block = {0x20050000, 0x20052400},
        .arena = {0x11600000, 0x11800000},
        .priv = {0x2002a600, 0x2002a620},
        .stack_priv = {0x20048000, 0x20049000},
    };
}

static bool in(core1_span_t s, uint32_t a) {
    return a >= s.start && a < s.end;
}

TEST(a_task_reaches_what_is_listed_and_nothing_else) {
    core1_user_mem_t m = mem();
    core1_regions_t t;
    CHECK(core1_user_plan(&t, &m));
    CHECK_EQ(t.n, 7);
    const core1_span_t walk[] = {{0x0fff0000, 0x10010000}, {0x10250000, 0x10270000}, {0x115f0000, 0x11610000},
                                 {0x117f0000, 0x11810000}, {0x1ffff000, 0x20060000}};
    for (size_t w = 0; w < sizeof walk / sizeof *walk; w++)
        for (uint32_t a = walk[w].start; a < walk[w].end; a += 4) {
            unsigned want = in(m.image, a) || in(m.code, a) ? READ | RUN
                          : in(m.reads, a) ? READ
                          : in(m.statics, a) || in(m.stack, a) || in(m.block, a) || in(m.arena, a) ? READ | WRITE
                          : NOTHING;
            if (may(&t, a) != want)
                CHECK_EQ(a, 0);
        }
    // The places a task must not reach, by name: the boot ROM, the vectors, core 0's statics before
    // and after the reads, the privileged statics and stack part, the heap, the peripherals.
    const uint32_t closed[] = {0x00000000, 0x00007e00, 0x20000000, 0x2000011c, 0x20002780, 0x2002a5fc,
                               0x2002a600, 0x2002a61c, 0x2002b2a0, 0x20048000, 0x20048ffc, 0x2003fffc,
                               0x20052400, 0x20081ffc, 0x11000000, 0x115ffffc, 0x11800000, 0x15000000,
                               0x40000000, 0x400b0000, 0xd0000000, 0xe000ed00, 0xe000ed94};
    for (size_t i = 0; i < sizeof closed / sizeof *closed; i++)
        if (may(&t, closed[i]) != NOTHING)
            CHECK_EQ(closed[i], 0);
}

// Wherever in the cache an arena starts (core1_mem.h), the task reaches its own from the first byte to the last, and none
// of the memory in front of it, which the start's place leaves free, or behind it, which may be another's.
TEST(an_arena_is_reached_from_its_start_to_its_end) {
    for (uint32_t at = 0; at < CORE1_ARENA_WAY; at += CORE1_MEM_ALIGN) {
        core1_user_mem_t m = mem();
        core1_regions_t t;
        m.arena = (core1_span_t){0x11200000 + at, 0x11400000 + at};
        CHECK(core1_user_plan(&t, &m));
        CHECK_EQ(may(&t, m.arena.start), READ | WRITE);
        CHECK_EQ(may(&t, m.arena.end - 1), READ | WRITE);
        CHECK_EQ(may(&t, m.arena.start - 1), NOTHING);
        CHECK_EQ(may(&t, m.arena.end), NOTHING);
    }
}

// A stack in PSRAM right below the arena: both are reached whole, nothing before or after them, and none of it can be run.
TEST(a_stack_below_the_arena) {
    core1_user_mem_t m = mem();
    core1_regions_t t;
    const uint32_t was = m.stack.start;
    m.arena = (core1_span_t){0x11200fc0, 0x11400fc0};
    m.stack = (core1_span_t){0x11200fc0 - 0x8000, 0x11200fc0};
    CHECK(core1_user_plan(&t, &m));
    CHECK_EQ(may(&t, m.stack.start - 1), NOTHING);
    CHECK_EQ(may(&t, m.stack.start), READ | WRITE);
    CHECK_EQ(may(&t, m.stack.end - 1), READ | WRITE);
    CHECK_EQ(may(&t, m.arena.start), READ | WRITE);
    CHECK_EQ(may(&t, m.arena.end - 1), READ | WRITE);
    CHECK_EQ(may(&t, m.arena.end), NOTHING);
    CHECK_EQ(may(&t, was), NOTHING);        // where it is otherwise
}

TEST(nothing_is_both_written_and_run) {
    core1_user_mem_t m = mem();
    core1_regions_t t;
    CHECK(core1_user_plan(&t, &m));
    for (unsigned i = 0; i < t.n; i++)
        CHECK((t.may[i] & (CORE1_MAY_WRITE | CORE1_MAY_RUN)) != (CORE1_MAY_WRITE | CORE1_MAY_RUN));
    // Nor what core 0 writes for the task: a path it chose, a line typed to it.
    CHECK_EQ(may(&t, m.reads.start), READ);
    CHECK_EQ(may(&t, m.reads.end - 4), READ);
    m.code = (core1_span_t){0, 0};              // an image with no code in RAM
    CHECK(core1_user_plan(&t, &m));
    CHECK_EQ(may(&t, m.reads.start), READ);
}

// A service: no statics of its own, and the runner's record of it and stack lie in its memory's closed part.
TEST(a_service_has_no_statics) {
    core1_user_mem_t m = mem();
    core1_regions_t t;
    m.statics = (core1_span_t){0, 0};
    m.no_statics = true;
    m.told = (core1_span_t){0x20049000, 0x2004a020};
    m.mem_priv = (core1_span_t){0x20048000, 0x20049000};
    m.stack_priv = (core1_span_t){0, 0};
    CHECK(core1_user_plan(&t, &m));
    CHECK_EQ(t.n, 7);
    CHECK_EQ(may(&t, 0x2002a620), NOTHING);
    CHECK_EQ(may(&t, 0x20048ffc), NOTHING);
    CHECK_EQ(may(&t, 0x20049000), READ);
    m.no_statics = false;               // one that should have some
    CHECK(!core1_user_plan(&t, &m));
    m.no_statics = true;
    m.told.start -= 32;                 // a region that reaches into the closed part
    CHECK(!core1_user_plan(&t, &m));
}

// A script with -s has its arena in SRAM, beside its block.
TEST(an_arena_in_sram_or_none) {
    core1_user_mem_t m = mem();
    m.arena = (core1_span_t){0x20052400, 0x20062400};
    core1_regions_t t;
    CHECK(core1_user_plan(&t, &m));
    CHECK_EQ(t.n, 7);
    CHECK_EQ(may(&t, 0x20052400), READ | WRITE);
    CHECK_EQ(may(&t, 0x20062400), NOTHING);
    m.arena = (core1_span_t){0, 0};
    CHECK(core1_user_plan(&t, &m));
    CHECK_EQ(t.n, 6);
}

// The statics a task writes start where privileged code's own end: a table whose statics begin at
// the privileged ones (as the write guard's does, for a task with privilege) is refused.
TEST(a_table_that_reaches_what_privileged_code_keeps_is_refused) {
    core1_regions_t t;
    core1_user_mem_t m = mem();
    m.statics.start = m.priv.start;
    CHECK(!core1_user_plan(&t, &m));
    m = mem();
    m.statics.start = m.priv.end - 32;          // one region step into it
    m.priv.start = m.priv.end - 64;
    CHECK(!core1_user_plan(&t, &m));
    m = mem();
    m.stack.end = m.stack_priv.end;             // all of core 1's stack
    CHECK(!core1_user_plan(&t, &m));
    m = mem();
    m.stack.end += 32;
    CHECK(!core1_user_plan(&t, &m));
    m = mem();
    m.reads.end = m.priv.end;                   // the reads grown over everything up to the statics
    CHECK(!core1_user_plan(&t, &m));
}

// A task whose memory has the runner's part, then what core 0 tells it, then its block: it reads the
// second and reaches nothing of the first.
TEST(what_core_0_tells_a_task_is_read_only) {
    core1_user_mem_t m = mem();
    m.mem_priv = (core1_span_t){0x2004f000, 0x2004fa00};
    m.told = (core1_span_t){0x2004fa00, 0x20050000};
    core1_regions_t t;
    CHECK(core1_user_plan(&t, &m));
    CHECK_EQ(t.n, 8);
    CHECK_EQ(may(&t, m.mem_priv.end - 4), NOTHING);
    CHECK_EQ(may(&t, m.told.start), READ);
    CHECK_EQ(may(&t, m.told.end - 4), READ);
    CHECK_EQ(may(&t, m.block.start), READ | WRITE);
    m.told.start -= 32;                         // into the runner's part
    CHECK(!core1_user_plan(&t, &m));
    m.told.start += 32;
    m.block.start -= 32;                        // the block over what core 0 writes
    CHECK(!core1_user_plan(&t, &m));
}

// §3.1, rule 2: a tick's frame goes just below the interrupted one, and only in the stack part.
TEST(a_ticks_frame_goes_on_the_stack_part_or_nowhere) {
    core1_span_t stack = mem().stack;
    const uint32_t basic = 0xfffffffdu, fp = 0xffffffedu;
    CHECK_EQ(core1_user_tick_at(stack, stack.end - 32, basic), stack.end - 64);
    CHECK_EQ(core1_user_tick_at(stack, stack.end - 104, fp), stack.end - 136);
    CHECK_EQ(core1_user_tick_at(stack, stack.start + 32, basic), stack.start);   // the last room there is
    CHECK_EQ(core1_user_tick_at(stack, stack.start + 24, basic), 0);            // none: below the limit
    CHECK_EQ(core1_user_tick_at(stack, stack.start, basic), 0);
    // The interrupted frame anywhere else, also where the task may write: the arena, the statics,
    // the block; in the privileged part above; partly outside; not on 8 bytes.
    core1_user_mem_t m = mem();
    const uint32_t elsewhere[] = {m.arena.start + 256, m.statics.start + 64, m.block.start + 64,
                                  m.stack_priv.start, m.stack_priv.start + 64, stack.end, stack.end - 24,
                                  stack.start - 32, stack.start - 8, stack.end - 36, 0, 0xfffffff8u};
    for (size_t i = 0; i < sizeof elsewhere / sizeof *elsewhere; i++)
        if (core1_user_tick_at(stack, elsewhere[i], basic))
            CHECK_EQ(elsewhere[i], 1);
    CHECK_EQ(core1_user_tick_at(stack, stack.end - 96, fp), 0);                 // its frame would end above
    // Only the task's own two kinds of frame: not the runner's, a handler's or a Non-secure one.
    const uint32_t other[] = {0xfffffff9u, 0xfffffff1u, 0xffffffe9u, 0xffffffbcu, 0xfffffffcu, 0};
    for (size_t i = 0; i < sizeof other / sizeof *other; i++)
        CHECK_EQ(core1_user_tick_at(stack, stack.end - 256, other[i]), 0);
}

TEST(a_table_that_can_not_be_exact_is_refused) {
    core1_regions_t t;
    core1_user_mem_t m = mem();
    m.block.end += 16;                          // not on a region's boundary
    CHECK(!core1_user_plan(&t, &m));
    m = mem();
    m.reads.start += 4;
    CHECK(!core1_user_plan(&t, &m));
    m = mem();
    m.code.end -= 4;
    CHECK(!core1_user_plan(&t, &m));
    m = mem();
    m.block = (core1_span_t){m.stack.start + 64, m.stack.start + 128};  // one inside another
    CHECK(!core1_user_plan(&t, &m));
    // Without one of the five a task always has, there is nothing to run.
    core1_span_t *each[] = {&m.image, &m.reads, &m.statics, &m.stack, &m.block};
    for (size_t i = 0; i < sizeof each / sizeof *each; i++) {
        m = mem();
        *each[i] = (core1_span_t){0, 0};
        CHECK(!core1_user_plan(&t, &m));
        m = mem();
        each[i]->end = each[i]->start - 32;     // backwards
        CHECK(!core1_user_plan(&t, &m));
    }
}

TEST_MAIN(
    RUN(a_task_reaches_what_is_listed_and_nothing_else);
    RUN(an_arena_is_reached_from_its_start_to_its_end);
    RUN(a_stack_below_the_arena);
    RUN(nothing_is_both_written_and_run);
    RUN(a_service_has_no_statics);
    RUN(an_arena_in_sram_or_none);
    RUN(a_table_that_reaches_what_privileged_code_keeps_is_refused);
    RUN(what_core_0_tells_a_task_is_read_only);
    RUN(a_table_that_can_not_be_exact_is_refused);
    RUN(a_ticks_frame_goes_on_the_stack_part_or_nowhere);
)

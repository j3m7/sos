// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/native/box_check.c: a native program's MPU table and the checks of its addresses; and
// src/core/core1_box_frame.c: the frame a call leaves.

#include "core/core1_box.h"
#include "native/box_check.h"
#include "test.h"

static const box_mem_t mem = {.code = {0x11100000, 0x11110000}, .data = {0x11110000, 0x11180000}};
#define NONE ((core1_span_t){0})

TEST(the_table_has_two_regions_and_none_both_writable_and_runnable) {
    core1_regions_t t;
    CHECK(box_regions(&t, &mem, NONE));
    CHECK_EQ(t.n, 2);
    for (unsigned i = 0; i < t.n; i++) {
        uint32_t rbar = core1_region_rbar(&t, i);
        CHECK(rbar & 2);                            // unprivileged code
        CHECK((rbar & 4) || (rbar & 1));            // read-only, or not runnable
    }
    CHECK_EQ(core1_region_rbar(&t, 0), 0x11100006u);    // read-only, may run
    CHECK_EQ(core1_region_rbar(&t, 1), 0x11110003u);    // may write, not run
}

TEST(a_start_has_one_more) {
    core1_regions_t t;
    CHECK(box_regions(&t, &mem, (core1_span_t){0x10012340, 0x10012580}));
    CHECK_EQ(t.n, 3);
    CHECK_EQ(core1_region_rbar(&t, 2), 0x10012346u);    // read-only, may run
    CHECK_EQ(core1_region_rlar(&t, 2), 0x10012561u);
    CHECK(!box_may(&mem, 0x10012340, 4, false));        // no call may name it
    // Not on whole lines, or over the program's own: no start.
    CHECK(!box_regions(&t, &mem, (core1_span_t){0x10012344, 0x10012580}));
    CHECK(!box_regions(&t, &mem, (core1_span_t){0x10012340, 0x10012570}));
    CHECK(!box_regions(&t, &mem, (core1_span_t){0x10012580, 0x10012340}));
    CHECK(!box_regions(&t, &mem, (core1_span_t){0x1117ffe0, 0x11180020}));
}

TEST(while_it_is_loaded_its_data_alone) {
    core1_regions_t t;
    box_mem_t m = {.data = mem.data};               // where the code will be isn't known yet
    CHECK(box_regions_loading(&t, &m));
    CHECK_EQ(t.n, 1);
    CHECK_EQ(core1_region_rbar(&t, 0), 0x11110003u);
    m.data.end = m.data.start;
    CHECK(!box_regions_loading(&t, &m));
    m.data.end += 33;
    CHECK(!box_regions_loading(&t, &m));
}

TEST(memory_that_can_not_be_protected_is_refused) {
    core1_regions_t t;
    // With a gap in its data: two regions, and the routine and all its libraries still fit; a gap that isn't in it, none.
    box_mem_t g = mem;
    g.gap = (core1_span_t){ 0x11130000, 0x11170020 };
    for (unsigned i = 0; i < BOX_LIBS; i++)
        g.lib[i] = (core1_span_t){ 0x11000000 + i * 0x1000, 0x11000800 + i * 0x1000 };
    CHECK(box_regions(&t, &g, (core1_span_t){ 0x10012340, 0x10012580 }) && t.n == CORE1_REGIONS_MAX);
    CHECK(t.at[1].start == 0x11110000 && t.at[1].end == 0x11130000 && t.at[2].start == 0x11170020 && t.at[2].end == 0x11180000);
    CHECK(t.may[1] == (CORE1_MAY_USER | CORE1_MAY_WRITE) && t.may[2] == t.may[1]);
    for (uint32_t at = g.data.start - 64; at < g.data.end + 64; at += 4 + at % 3)        // what a call may name is what the table opens
        for (uint32_t n = 1; n < 0x70000; n = n * 3 + 1) {
            bool in = (at >= g.data.start && at + n <= g.gap.start) || (at >= g.gap.end && at + n <= g.data.end);
            if (box_may(&g, at, n, true) != in)
                CHECK(!"another answer than the table's");
        }
    g.gap.end = 0x11180020;
    CHECK(!box_regions(&t, &g, NONE));
    g.gap = (core1_span_t){ 0x1110ffe0, 0x11120000 };
    CHECK(!box_regions(&t, &g, NONE));

    box_mem_t m = mem;
    m.data.start = m.code.end - 32;                 // overlap
    CHECK(!box_regions(&t, &m, NONE));
    m = mem, m.code.end -= 4;                       // off the MPU's step
    CHECK(!box_regions(&t, &m, NONE));
    m = mem, m.code.end = m.code.start;
    CHECK(!box_regions(&t, &m, NONE));
    m = mem, m.data.end = m.data.start;
    CHECK(!box_regions(&t, &m, NONE));
    m = mem, m.data.end = m.data.start - 32;
    CHECK(!box_regions(&t, &m, NONE));
}

TEST(addresses_at_the_edges) {
    CHECK(box_may(&mem, mem.data.start, mem.data.end - mem.data.start, true));
    CHECK(!box_may(&mem, mem.data.start, mem.data.end - mem.data.start + 1, true));
    CHECK(box_may(&mem, mem.data.end - 1, 1, true));
    CHECK(!box_may(&mem, mem.data.end, 1, false));
    CHECK(box_may(&mem, mem.code.start, 16, false));
    CHECK(!box_may(&mem, mem.code.start, 16, true));    // code isn't written
    CHECK(!box_may(&mem, mem.code.start - 1, 2, false));
    CHECK(!box_may(&mem, mem.data.start - 4, 8, false));    // across the two
}

TEST(lengths_that_wrap) {
    CHECK(!box_may(&mem, mem.data.start, UINT32_MAX, false));
    CHECK(!box_may(&mem, mem.data.end - 4, UINT32_MAX - 3, false));
    CHECK(!box_may(&mem, UINT32_MAX, 2, false));
    CHECK(!box_may(&mem, 0, 4, false));
    CHECK(!box_may(&mem, 0x20000000, 4, true));         // core 0's memory
    CHECK(box_may(&mem, 0, 0, true));
}

TEST(only_a_program_s_own_frame) {
    CHECK_EQ(box_frame(mem.data, mem.data.end - 32, 0xfffffffd), 32);
    CHECK_EQ(box_frame(mem.data, mem.data.end - 104, 0xffffffed), 104);
    CHECK_EQ(box_frame(mem.data, mem.data.end - 96, 0xffffffed), 0);    // the end of it is outside
    CHECK_EQ(box_frame(mem.data, mem.data.end - 28, 0xfffffffd), 0);
    CHECK_EQ(box_frame(mem.data, mem.data.start + 4, 0xfffffffd), 0);   // not on 8 bytes
    CHECK_EQ(box_frame(mem.data, mem.code.start, 0xfffffffd), 0);
    CHECK_EQ(box_frame(mem.data, 0x20070000, 0xfffffffd), 0);
    CHECK_EQ(box_frame(mem.data, mem.data.start, 0xfffffff9), 0);       // the main stack
    CHECK_EQ(box_frame(mem.data, mem.data.start, 0xfffffff1), 0);       // from a handler
    CHECK_EQ(box_frame(mem.data, mem.data.start, 0xffffffbd), 0);       // Non-secure
    // Only the two values the hardware gives here: any other bit changed is refused.
    for (unsigned bit = 0; bit < 32; bit++)
        CHECK_EQ(box_frame(mem.data, mem.data.start, 0xfffffffdu ^ 1u << bit), bit == 4 ? 104 : 0);
}

// A task whose frames may lie in a part of what it can write only (a script's stack part, not its
// block or its arena): memory it can write outside that part holds no frame.
TEST(a_frame_only_within_the_span_given) {
    core1_span_t stack = {mem.data.start + 0x1000, mem.data.start + 0x2000};
    CHECK_EQ(box_frame(stack, stack.start, 0xfffffffd), 32);
    CHECK_EQ(box_frame(stack, stack.end - 32, 0xfffffffd), 32);
    CHECK_EQ(box_frame(stack, stack.end - 104, 0xffffffed), 104);
    CHECK_EQ(box_frame(stack, stack.start - 8, 0xfffffffd), 0);         // starts below it
    CHECK_EQ(box_frame(stack, stack.end - 24, 0xfffffffd), 0);          // ends above it
    CHECK_EQ(box_frame(stack, stack.end - 96, 0xffffffed), 0);
    CHECK_EQ(box_frame(stack, stack.end, 0xfffffffd), 0);               // writable memory, but
    CHECK_EQ(box_frame(stack, mem.data.start, 0xfffffffd), 0);          // not the span
    CHECK_EQ(box_frame(stack, mem.data.end - 32, 0xfffffffd), 0);
    CHECK_EQ(box_frame((core1_span_t){stack.start, stack.start}, stack.start, 0xfffffffd), 0);
    CHECK_EQ(box_frame((core1_span_t){0xffffffe0, 0xfffffff8}, 0xfffffff0, 0xfffffffd), 0);  // no wrap
}

TEST_MAIN(
    RUN(the_table_has_two_regions_and_none_both_writable_and_runnable);
    RUN(a_start_has_one_more);
    RUN(while_it_is_loaded_its_data_alone);
    RUN(memory_that_can_not_be_protected_is_refused);
    RUN(addresses_at_the_edges);
    RUN(lengths_that_wrap);
    RUN(only_a_program_s_own_frame);
    RUN(a_frame_only_within_the_span_given);
)

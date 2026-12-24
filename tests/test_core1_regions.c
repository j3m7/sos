// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/core1_regions.c: core 1's MPU table. Checked by asking, address by address, what the
// table lets through.

#include "core/core1_regions.h"
#include "test.h"

// The region an address is in, or -1: none, the default map. Two is a fault on the chip.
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

static bool writable(const core1_regions_t *t, uint32_t a) {
    int i = region_of(t, a);
    return i < 0 || !(core1_region_rbar(t, (unsigned)i) & 4u);
}

#define SPACE ((core1_span_t){0x20025500, 0x20082000})

TEST(only_the_windows_can_be_written) {
    // Given out of order, as the heap may place them.
    const core1_span_t w[] = {{0x20050000, 0x20052400}, {0x20030000, 0x20038000}};
    core1_regions_t t = {0};
    core1_regions_except(&t, SPACE, 0, w, 2);
    CHECK(!t.failed);
    CHECK_EQ(t.n, 3);
    for (uint32_t a = SPACE.start; a < SPACE.end; a += 4) {
        bool in = (a >= w[0].start && a < w[0].end) || (a >= w[1].start && a < w[1].end);
        if (writable(&t, a) != in)
            CHECK_EQ(a, 0);
    }
    CHECK_EQ(region_of(&t, SPACE.start - 1), -1);
    CHECK_EQ(region_of(&t, SPACE.end), -1);
}

TEST(windows_at_the_edges_and_side_by_side_need_no_region_between) {
    core1_regions_t t = {0};
    core1_regions_except(&t, SPACE, 0, (core1_span_t[]){{SPACE.start, 0x20030000},
                                                       {0x20030000, 0x20040000}}, 2);
    CHECK(!t.failed && t.n == 1);
    CHECK_EQ(t.at[0].start, 0x20040000);
    t = (core1_regions_t){0};
    core1_regions_except(&t, SPACE, 0, &SPACE, 1);          // all of it a window
    CHECK(!t.failed && t.n == 0);
    core1_regions_except(&t, SPACE, 0, NULL, 0);            // none
    CHECK(!t.failed && t.n == 1);
}

TEST(a_table_that_would_protect_less_is_refused) {
    const core1_span_t bad[][2] = {
        {{0x20030010, 0x20031000}, {0x20040000, 0x20041000}},   // not on a boundary
        {{0x20030000, 0x20031010}, {0x20040000, 0x20041000}},
        {{0x20030000, 0x20031000}, {0x20030fe0, 0x20041000}},   // one into the other
        {{0x20030000, 0x20031000}, {0x20030000, 0x20031000}},
        {{0x20031000, 0x20030000}, {0x20040000, 0x20041000}},   // backwards
        {{0x20030000, 0x20030000}, {0x20040000, 0x20041000}},   // empty
        {{0x20020000, 0x20031000}, {0x20040000, 0x20041000}},   // outside the space
        {{0x20030000, 0x20031000}, {0x20040000, 0x20083000}},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        core1_regions_t t = {0};
        core1_regions_except(&t, SPACE, 0, bad[i], 2);
        CHECK(t.failed);
    }
    core1_regions_t t = {0};
    core1_regions_add(&t, SPACE, 0);
    core1_regions_add(&t, (core1_span_t){0x20081fe0, 0x20083000}, 0);     // two over one address
    CHECK(t.failed);
}

TEST(no_more_regions_than_there_are) {
    core1_regions_t t = {0};
    for (uint32_t i = 0; i < CORE1_REGIONS_MAX; i++)
        core1_regions_add(&t, (core1_span_t){i * 64, i * 64 + 32}, 0);
    CHECK(!t.failed);
    core1_regions_add(&t, (core1_span_t){4096, 4128}, 0);
    CHECK(t.failed);
}

// The values the Armv8-M manual gives: AP[2:1] in RBAR bits 2 and 1, XN in bit 0, EN in RLAR bit 0.
TEST(the_registers_values) {
    core1_regions_t t = {0};
    core1_regions_add(&t, (core1_span_t){0x20000000, 0x20024d40}, CORE1_MAY_RUN);
    core1_regions_add(&t, (core1_span_t){0x20030000, 0x20030020}, 0);
    core1_regions_add(&t, (core1_span_t){0x11000000, 0x11100000}, CORE1_MAY_WRITE | CORE1_MAY_USER);
    core1_regions_add(&t, (core1_span_t){0x11100000, 0x11200000}, CORE1_MAY_RUN | CORE1_MAY_USER);
    CHECK_EQ(core1_region_rbar(&t, 0), 0x20000004u);
    CHECK_EQ(core1_region_rlar(&t, 0), 0x20024d21u);
    CHECK_EQ(core1_region_rbar(&t, 1), 0x20030005u);
    CHECK_EQ(core1_region_rlar(&t, 1), 0x20030001u);
    CHECK_EQ(core1_region_rbar(&t, 2), 0x11000003u);
    CHECK_EQ(core1_region_rbar(&t, 3), 0x11100006u);
}

TEST_MAIN(
    RUN(only_the_windows_can_be_written);
    RUN(windows_at_the_edges_and_side_by_side_need_no_region_between);
    RUN(a_table_that_would_protect_less_is_refused);
    RUN(no_more_regions_than_there_are);
    RUN(the_registers_values);
)

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/memguard_plan.c: the MPU table for SOS's own code. Checked by asking, address by address,
// what it lets through.

#include "core/memguard.h"
#include "test.h"

// As in a Plus 2 W image; its end in flash isn't on a boundary.
static const memguard_places_t places = {
    .image_start = 0x10000000, .image_end = 0x10269144,
    .vectors_start = 0x20000000, .vectors_end = 0x20000120,
    .code_start = 0x20000140, .code_end = 0x20002380,
    .ram_start = 0x20000000, .ram_end = 0x20082000,
};

enum { NONE = 0, WRITE = 1, RUN_IT = 2, DEFAULT = 4 };

static int may(const core1_regions_t *t, uint32_t a) {
    int found = DEFAULT;
    for (unsigned i = 0; i < t->n; i++) {
        uint32_t rbar = core1_region_rbar(t, i), rlar = core1_region_rlar(t, i);
        if (a < (rbar & ~31u) || a > (rlar | 31u))
            continue;
        CHECK_EQ(found, DEFAULT);       // in two regions: a fault on the chip
        CHECK(!(rbar & 2u));            // nothing for unprivileged code
        found = (rbar & 4u ? 0 : WRITE) | (rbar & 1u ? 0 : RUN_IT);
    }
    return found;
}

TEST(each_place_may_what_it_needs) {
    core1_regions_t t;
    CHECK(memguard_plan(&t, &places));
    CHECK(t.n <= CORE1_REGIONS_MAX);
    static const struct {
        uint32_t at;
        int may;
    } want[] = {
        {0x00000100, DEFAULT},          // the boot ROM runs
        {0x10000000, RUN_IT}, {0x10269143, RUN_IT}, {0x1026915f, RUN_IT},
        {0x10269160, WRITE}, {0x10ffffff, WRITE},
        {0x11000000, WRITE}, {0x18000000, WRITE}, {0x1fffffff, WRITE},  // PSRAM, cache maintenance
        {0x20000000, NONE}, {0x2000011f, NONE},
        {0x20000120, WRITE}, {0x2000013f, WRITE},
        {0x20000140, RUN_IT}, {0x2000237f, RUN_IT},
        {0x20002380, WRITE}, {0x20040000, WRITE}, {0x20081fff, WRITE},  // data, heap, stack
        {0x20082000, DEFAULT}, {0x40000000, DEFAULT}, {0xe000ed94, DEFAULT},
    };
    for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++)
        CHECK_EQ(may(&t, want[i].at), want[i].may);
}

TEST(no_ram_or_flash_is_left_to_the_default_map_or_both_written_and_run) {
    core1_regions_t t;
    CHECK(memguard_plan(&t, &places));
    for (uint32_t a = 0x10000000; a < 0x20082000; a += a < 0x20000000 && a >= 0x10270000 ? 0x10000 : 32) {
        int m = may(&t, a);
        if (m == DEFAULT || m == (WRITE | RUN_IT))
            CHECK_EQ(a, 0);
    }
}

TEST(places_that_dont_fit_are_refused) {
    core1_regions_t t;
    memguard_places_t p = places;
    p.vectors_end = 0x20000110;
    CHECK(!memguard_plan(&t, &p));      // not on a boundary
    p = places;
    p.vectors_start = 0x20000020;
    CHECK(!memguard_plan(&t, &p));      // a gap before the vectors
    p = places;
    p.code_start = 0x20000100;
    CHECK(!memguard_plan(&t, &p));      // the code begins in the vectors
    p = places;
    p.code_end = 0x20002390;
    CHECK(!memguard_plan(&t, &p));
    p = places;
    p.vectors_end = p.code_start;       // nothing between them: fine
    CHECK(memguard_plan(&t, &p));
}

TEST_MAIN(
    RUN(each_place_may_what_it_needs);
    RUN(no_ram_or_flash_is_left_to_the_default_map_or_both_written_and_run);
    RUN(places_that_dont_fit_are_refused);
)

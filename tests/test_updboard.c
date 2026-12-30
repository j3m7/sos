// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/updboard.c: each board's name and its largest image, which must be its slots' and stores'
// own (slots_16mb.h, slots_4mb.h, flashlayout.h).

#include "core/updboard.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/slots_16mb.h"
enum { PLUS_SLOT = SLOT_SIZE };
#undef SLOT_SIZE
#undef SLOT_A_OFFSET
#undef SLOT_B_OFFSET
#undef UPDRUN_FIRST_OFFSET
#undef UPDRUN_FLAG_OFFSET
#undef UPDRUN_RECORD_OFFSET
#include "core/slots_4mb.h"
enum { PICO_SLOT = SLOT_SIZE };

#include "test.h"

// The lowest store's sector, counted from the end of flash. flashlayout.h itself needs the SDK.
static unsigned lowest_store(void) {
    char line[256], name[64];
    unsigned n, lowest = 0;
    FILE *f = fopen(FLASHLAYOUT_H, "r");
    CHECK(f != NULL);
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "#define %63s FLASHLAYOUT_SECTOR_FROM_END(%u)", name, &n) == 2 && n > lowest)
            lowest = n;
    if (f)
        fclose(f);
    return lowest;
}

TEST(sizes) {
    CHECK_EQ(updboard_limit("pimoroni_pico_plus2_w_rp2350/adalogger/1"), PLUS_SLOT);
    CHECK_EQ(updboard_limit("pico2_w/adalogger/1"), PICO_SLOT);
    CHECK_EQ(updboard_limit(NULL), 4u * 1024 * 1024 - lowest_store() * 4096);
    CHECK_EQ(UPDBOARD_MOST, PLUS_SLOT);
    CHECK_EQ(updboard_limit("pico2_w"), 0);
    CHECK_EQ(updboard_limit("pico2_w2/adalogger/1"), 0);
    CHECK_EQ(updboard_limit(""), 0);
}

TEST(names) {
    CHECK(!strcmp(updboard_name("pimoroni_pico_plus2_w_rp2350/adalogger/1"), "a Pico Plus 2 W with an Adalogger"));
    CHECK(!strcmp(updboard_name("pimoroni_pico_plus2_w_rp2350/none/0"), "a Pico Plus 2 W"));
    CHECK(!strcmp(updboard_name("pico2_w/adalogger/1"), "a Pico 2 W with an Adalogger"));
    CHECK(updboard_name("other/adalogger/1") == NULL && updboard_name(NULL) == NULL);
}

TEST_MAIN(RUN(sizes); RUN(names);)

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// core/keysector.h's keysector_page_state(): what decides whether the retired device-key page
// still has to be wiped at boot (#409).

#include <string.h>

#include "core/flashop.h"
#include "core/keysector.h"
#include "test.h"

TEST(page_states) {
    uint8_t page[256];
    memset(page, 0xff, sizeof(page));
    CHECK_EQ(keysector_page_state(page, sizeof(page)), KEYSECTOR_PAGE_ERASED);
    memset(page, 0, sizeof(page));
    CHECK_EQ(keysector_page_state(page, sizeof(page)), KEYSECTOR_PAGE_ZEROED);
    // An old device-key record: magic "SOSD", the key, a check. Data: to be wiped.
    memset(page, 0xff, sizeof(page));
    memcpy(page, "SOSD", 4);
    CHECK_EQ(keysector_page_state(page, sizeof(page)), KEYSECTOR_PAGE_DATA);
    // One byte off either pattern is data too, at either end.
    memset(page, 0xff, sizeof(page));
    page[255] = 0xfe;
    CHECK_EQ(keysector_page_state(page, sizeof(page)), KEYSECTOR_PAGE_DATA);
    memset(page, 0, sizeof(page));
    page[0] = 1;
    CHECK_EQ(keysector_page_state(page, sizeof(page)), KEYSECTOR_PAGE_DATA);
    // Zeroing in place only clears bits: whatever the page held, all zero is reachable, and it
    // reads as wiped.
    CHECK(KEYSECTOR_RETIRED == 1);
    CHECK(KEYSECTOR_PAGES == 2);
}

// flashop.h's source check (the wrap around flash_range_program): only a buffer wholly inside
// RAM is accepted.
TEST(flash_source_must_be_ram) {
    const uintptr_t lo = 0x20000000u, hi = 0x20082000u;   // RP2350 SRAM_BASE, SRAM_END
    CHECK(flashop_source_in_ram(0x20000000u, 256, lo, hi));
    CHECK(flashop_source_in_ram(0x20081f00u, 256, lo, hi));        // ends exactly at the end
    CHECK(!flashop_source_in_ram(0x20081f01u, 256, lo, hi));       // one byte past it
    CHECK(!flashop_source_in_ram(0x10004000u, 256, lo, hi));       // flash (XIP): a const array
    CHECK(!flashop_source_in_ram(0x1fffff00u, 512, lo, hi));       // starts below RAM
    CHECK(!flashop_source_in_ram(0x20090000u, 16, lo, hi));        // above RAM
    CHECK(!flashop_source_in_ram(0x20000000u, SIZE_MAX, lo, hi));  // no wrap-around
}

TEST_MAIN(
    RUN(page_states);
    RUN(flash_source_must_be_ram);
)

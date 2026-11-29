// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// core/keysector.h's keysector_page_state(): what decides whether the retired device-key page
// still has to be wiped at boot (#409).

#include <string.h>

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

TEST_MAIN(
    RUN(page_states);
)

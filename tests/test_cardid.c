// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/cardid.h: the card at the answer is the card asked about (#559).

#include <string.h>

#include "files/cardid.h"
#include "test.h"

TEST(same_card) {
    uint8_t a[CARDID_LEN], b[CARDID_LEN], zero[CARDID_LEN] = {0};
    for (int i = 0; i < CARDID_LEN; i++)
        a[i] = (uint8_t)(0x30 + i);
    memcpy(b, a, sizeof(b));
    CHECK(cardid_same(a, b));                   // the same card, read again
    b[9] ^= 1;                                  // another serial number
    CHECK(!cardid_same(a, b));
    CHECK(!cardid_same(a, zero));               // not read now: not known to be the same
    CHECK(!cardid_same(zero, zero));            // not read when asked: never the same
    CHECK(!cardid_same(zero, a));
}

TEST_MAIN(
    RUN(same_card);
)

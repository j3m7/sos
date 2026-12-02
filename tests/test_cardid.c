// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/cardid.h: the card at the answer is the card asked about (#559), and
// the card named by its CID and size in the questions and `sd info` (#663).

#include <stdio.h>
#include <string.h>

#include "files/cardid.h"
#include "test.h"

// The text is what's expected (and what it was, if not).
#define CHECK_STR(actual, expected) do {                                                    \
        if (strcmp((actual), (expected)) != 0)                                              \
            fprintf(stderr, "got \"%s\"\n", (actual));                                     \
        CHECK(strcmp((actual), (expected)) == 0);                                           \
    } while (0)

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

// A CID as a card sends it, most significant byte first: SanDisk-like (maker 0x03, OEM "SD"),
// product "SC32G", revision 8.0, serial 0x1a2b3c4d, made May 2023 (MDT: year 23 in [19:12],
// month 5 in [11:8]), then the CRC.
static const uint8_t sc32g[CARDID_LEN] = {
    0x03, 'S', 'D', 'S', 'C', '3', '2', 'G', 0x80, 0x1a, 0x2b, 0x3c, 0x4d, 0x01, 0x75, 0x9f,
};

TEST(cid_as_text) {
    char t[CARDID_TEXT_MAX];
    CHECK(cardid_text(sc32g, t, sizeof(t)));
    CHECK_STR(t, "SC32G (maker 0x03, OEM SD, rev 8.0), serial 0x1a2b3c4d, made 2023-05");

    uint8_t c[CARDID_LEN];
    memcpy(c, sc32g, sizeof(c));
    memcpy(c + 3, "AB   ", 5);              // a short name, padded with spaces
    c[2] = 0x07;                            // an OEM ID that isn't text
    c[8] = 0x13;                            // rev 1.3
    c[13] = 0x00;
    c[14] = 0xbc;                           // 2011-12
    CHECK(cardid_text(c, t, sizeof(t)));
    CHECK_STR(t, "AB (maker 0x03, OEM S?, rev 1.3), serial 0x1a2b3c4d, made 2011-12");

    static const uint8_t zero[CARDID_LEN];
    CHECK(!cardid_text(zero, t, sizeof(t)));
    CHECK_STR(t, "not read");

    char small[12];                         // cut, never overrun
    cardid_text(sc32g, small, sizeof(small));
    CHECK_STR(small, "SC32G (make");
}

TEST(size_as_text) {
    char t[CARDID_TEXT_MAX];
    cardid_size_text(62333952, t, sizeof(t));          // a "32 GB" card
    CHECK_STR(t, "31.9 GB (62333952 sectors)");
    cardid_size_text(3862528, t, sizeof(t));           // a "2 GB" card
    CHECK_STR(t, "1.9 GB (3862528 sectors)");
    cardid_size_text(1000000, t, sizeof(t));
    CHECK_STR(t, "512 MB (1000000 sectors)");
    cardid_size_text(0, t, sizeof(t));
    CHECK_STR(t, "unknown");
}

TEST_MAIN(
    RUN(same_card);
    RUN(cid_as_text);
    RUN(size_as_text);
)

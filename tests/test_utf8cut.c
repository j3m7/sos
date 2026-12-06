// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/utf8cut.h: text cut to fit, never inside a UTF-8 sequence (#886).

#include <string.h>

#include "core/utf8cut.h"
#include "test.h"

#define E2 "\xc3\xa9"           // U+00E9: 2 bytes
#define E3 "\xe4\xb8\xad"       // U+4E2D: 3 bytes
#define E4 "\xf0\x9f\x98\x80"   // U+1F600: 4 bytes

TEST(cut_keeps_whole_characters) {
    const char *s = "a" E2 E3 E4;           // characters end at 1, 3, 6, 10
    size_t len = strlen(s);
    CHECK_EQ(utf8_cut(s, len, 99), len);
    CHECK_EQ(utf8_cut(s, len, 10), 10);
    size_t want[] = {0, 1, 1, 3, 3, 3, 6, 6, 6, 6};
    for (size_t max = 0; max < 10; max++)
        CHECK_EQ(utf8_cut(s, len, max), want[max]);
}

TEST(tail_starts_on_a_character) {
    const char *s = E4 E3 E2 "a";           // characters start at 0, 4, 7, 9
    size_t len = strlen(s);                 // 10
    CHECK_EQ(utf8_tail(s, len, 99), 0);
    CHECK_EQ(utf8_tail(s, len, 10), 0);
    size_t want[] = {10, 9, 9, 7, 7, 7, 4, 4, 4, 4};    // by max: the end kept is <= max
    for (size_t max = 0; max < 10; max++)
        CHECK_EQ(utf8_tail(s, len, max), want[max]);
}

TEST(copy_cuts_to_fit) {
    char out[6];
    utf8_copy(out, sizeof(out), "ab" E3 "c");      // 6 bytes: 5 fit, a whole "ab" + E3
    CHECK(!strcmp(out, "ab" E3));
    utf8_copy(out, sizeof(out), "abcd" E2);        // 6 bytes: E2 would end at 6, past 5
    CHECK(!strcmp(out, "abcd"));
    utf8_copy(out, sizeof(out), "abc");
    CHECK(!strcmp(out, "abc"));
}

TEST_MAIN(
    RUN(cut_keeps_whole_characters);
    RUN(tail_starts_on_a_character);
    RUN(copy_cuts_to_fit);
)

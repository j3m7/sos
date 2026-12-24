// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host tests of files/card_logline.h: the priority in front of a card job's log line.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "files/card_logline.h"
#include "test.h"

// Every priority, as card_job.c writes it.
TEST(what_is_written_is_read) {
    for (int p = 0; p < 256; p++) {
        char line[16];
        snprintf(line, sizeof(line), "%02xtext", (unsigned)p);
        CHECK(card_logline_priority(line) == p);
    }
    CHECK(card_logline_priority("1c") == 0x1c);        // no text after it
    CHECK(card_logline_priority("1C") == 0x1c);
    CHECK(card_logline_priority("1cff") == 0x1c);      // the text may look like digits
}

// Any two bytes that aren't both digits, those sscanf("%2x") took among them.
TEST(anything_else_is_refused) {
    static const char digits[] = "0123456789abcdefABCDEF";
    for (int a = 0; a < 256; a++)
        for (int b = 0; b < 256; b++) {
            char line[4] = {(char)a, (char)b, 'x', 0};
            bool both = a && b && strchr(digits, a) && strchr(digits, b);
            CHECK((card_logline_priority(line) >= 0) == both);
        }
    static const char *const bad[] = {"", "5", " 5", "+5", "-5", "0x5", "5 text", "g0", "text"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(card_logline_priority(bad[i]) == -1);
}

TEST_MAIN(
    RUN(what_is_written_is_read);
    RUN(anything_else_is_refused);
)

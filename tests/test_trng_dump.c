// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/trng_dump.c: `health trng-dump`'s line format and accounting, which
// tools/board/trng-dump.py reads back (#936).

#include <stdio.h>
#include <string.h>

#include "core/trng_dump.h"
#include "test.h"

TEST(samples_round_up_to_whole_lines) {
    trng_dump_t d;
    CHECK(trng_dump_start(&d, 1000000));
    CHECK_EQ(d.lines, 2605u);                   // 1,000,320 samples
    CHECK(trng_dump_start(&d, 384));
    CHECK_EQ(d.lines, 1u);
    CHECK(trng_dump_start(&d, 385));
    CHECK_EQ(d.lines, 2u);
    CHECK(trng_dump_start(&d, 1));
    CHECK_EQ(d.lines, 1u);
    CHECK(trng_dump_start(&d, TRNG_DUMP_MAX));
    CHECK(!trng_dump_start(&d, 0));
    CHECK(!trng_dump_start(&d, TRNG_DUMP_MAX + 1));
}

TEST(reads_are_the_seed_size_then_the_rest) {
    trng_dump_t d;
    CHECK(trng_dump_start(&d, 5 * 384));        // five lines: 4 blocks, 4 blocks, then 2
    CHECK_EQ(trng_dump_next_blocks(&d), 4u);
    d.done = 2;
    CHECK_EQ(trng_dump_next_blocks(&d), 4u);
    d.done = 4;
    CHECK_EQ(trng_dump_next_blocks(&d), 2u);
    d.done = 5;
    CHECK_EQ(trng_dump_next_blocks(&d), 0u);
}

TEST(a_line_is_its_index_and_48_bytes_in_hex) {
    uint8_t bytes[TRNG_DUMP_LINE_BYTES];
    for (unsigned i = 0; i < sizeof(bytes); i++)
        bytes[i] = (uint8_t)(i * 37 + 1);
    char line[TRNG_DUMP_LINE_MAX];
    trng_dump_line(line, sizeof(line), 2604, bytes);
    CHECK_EQ(strlen(line), (size_t)TRNG_DUMP_LINE_MAX - 1);
    CHECK(!strncmp(line, "trng 002604 ", 12));
    CHECK(!strncmp(line + 12, "01264b70", 8));  // 1, 38, 75, 112: bytes in order
    char last[3];
    snprintf(last, sizeof(last), "%02x", bytes[TRNG_DUMP_LINE_BYTES - 1]);
    CHECK(!strcmp(line + strlen(line) - 2, last));
    char small[20];                             // cut short, still a string
    trng_dump_line(small, sizeof(small), 1, bytes);
    CHECK_EQ(strlen(small), (size_t)18);
}

TEST(header_and_summary_give_the_counts) {
    trng_dump_t d;
    CHECK(trng_dump_start(&d, 1000000));
    char text[TRNG_DUMP_TEXT_MAX];
    trng_dump_header(text, sizeof(text), &d);
    CHECK(strstr(text, "trng dump: 1000320 samples in 2605 lines of 384") == text);
    CHECK(strstr(text, "never used for a key") != NULL);
    CHECK(strlen(text) < sizeof(text) - 1);
    d.done = 2605;
    trng_dump_count(&d, 3, 0, 1200000);
    trng_dump_count(&d, 1, 0, 499);
    trng_dump_summary(text, sizeof(text), &d);
    CHECK(!strcmp(text, "trng dump: done: 1000320 samples in 2605 lines; blocks thrown away: 4 "
                        "by the CRNGT, 0 by the corrector; 1200 ms sampling"));
}

TEST_MAIN(
    RUN(samples_round_up_to_whole_lines);
    RUN(reads_are_the_seed_size_then_the_rest);
    RUN(a_line_is_its_index_and_48_bytes_in_hex);
    RUN(header_and_summary_give_the_counts);
)

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/sdfail.c: which failure is kept of a run of them, what ends a run, the
// texts, and which failed writes are logged.

#include <stdio.h>
#include <string.h>

#include "files/sdfail.h"
#include "test.h"

static sdfail_t first;
static char text[160];

static bool is(const char *want) {
    if (strcmp(text, want))
        fprintf(stderr, "  text: \"%s\", expected \"%s\"\n", text, want);
    return !strcmp(text, want);
}

static void fails(sdfail_op_t op, uint32_t sector) {
    sdfail_note(&first, &(sdfail_t){ .op = op, .sector = sector, .count = 8, .code = 128,
                                     .khz = 36333, .at_us = 1569886000, .written = 1790 * 2048,
                                     .who = "sd format" });
}

TEST(the_first_of_a_run_is_kept) {
    memset(&first, 0, sizeof(first));
    for (uint32_t i = 0; i < 66; i++)
        fails(SDFAIL_WRITE, 234636848 + 8 * i);
    CHECK_EQ(first.sector, 234636848);
    CHECK_EQ(first.in_a_row, 66);
    sdfail_worked(&first, SDFAIL_WRITE);        // over, and still there to be read
    CHECK_EQ(first.sector, 234636848);
    CHECK_EQ(first.in_a_row, 66);
    fails(SDFAIL_WRITE, 100);
    CHECK_EQ(first.sector, 100);
    CHECK_EQ(first.in_a_row, 1);
}

TEST(a_read_does_not_end_a_run_of_writes) {
    memset(&first, 0, sizeof(first));
    sdfail_worked(&first, SDFAIL_READ);         // nothing failed yet
    CHECK_EQ(first.in_a_row, 0);
    fails(SDFAIL_WRITE, 100);
    sdfail_worked(&first, SDFAIL_READ);
    fails(SDFAIL_WRITE, 200);
    CHECK_EQ(first.sector, 100);
    sdfail_worked(&first, SDFAIL_WRITE);
    fails(SDFAIL_READ, 300);
    CHECK_EQ(first.sector, 300);
    sdfail_worked(&first, SDFAIL_READ);         // but it ends one of reads
    fails(SDFAIL_READ, 400);
    CHECK_EQ(first.sector, 400);
}

TEST(texts) {
    memset(&first, 0, sizeof(first));
    fails(SDFAIL_WRITE, 234636848);
    sdfail_what(&first, text, sizeof(text));
    CHECK(is("writing 8 sectors at 234636848: the card didn't answer (128)"));
    sdfail_ended(&first, text, sizeof(text));
    CHECK(is("the card didn't answer at sector 234636848, 1790 MB written, at 36.3 MHz"));
    sdfail_when(&first, 1570000000, text, sizeof(text));
    CHECK(is("0 s ago (uptime 1569 s), in sd format, at 36.3 MHz, 1790 MB written since the card "
             "was started"));
    fails(SDFAIL_WRITE, 234636856);
    first.who = NULL;
    sdfail_when(&first, 2039694000, text, sizeof(text));
    CHECK(is("the first of 2 failures, 7 min ago (uptime 1569 s), at 36.3 MHz, 1790 MB written "
             "since the card was started"));
    first.op = SDFAIL_SYNC;
    sdfail_what(&first, text, sizeof(text));
    CHECK(is("ending a write: the card didn't answer (128)"));
    sdfail_ended(&first, text, sizeof(text));
    CHECK(is("the card didn't answer, 1790 MB written, at 36.3 MHz"));
    first.op = SDFAIL_READ;
    first.count = 1;
    first.code = 32768;
    sdfail_what(&first, text, sizeof(text));
    CHECK(is("reading 1 sector at 234636848: the card can't read the data (32768)"));
}

// The longest texts fit what sdcard.c gives them (200, and 128 for a job's end).
TEST(the_longest_texts_fit) {
    first = (sdfail_t){ .in_a_row = UINT32_MAX, .op = SDFAIL_ERASE, .code = 1 << 8,
                        .sector = UINT32_MAX, .count = UINT32_MAX, .khz = 75000,
                        .at_us = 4294967295000000ull, .written = 1ull << 40, .who = "sd probe full" };
    char big[400];
    sdfail_what(&first, big, sizeof(big));
    CHECK(strlen(big) < 200);
    sdfail_when(&first, 1ull << 60, big, sizeof(big));
    CHECK(strlen(big) < 200);
    sdfail_ended(&first, big, sizeof(big));
    CHECK(strlen(big) < 128);
}

TEST(words) {
    CHECK(!strcmp(sdfail_words(1 << 10), "the card failed the write"));
    CHECK(!strcmp(sdfail_words(1 << 7 | 1 << 10), "the card didn't answer"));
    CHECK(!strcmp(sdfail_words(0), "an error"));
}

TEST(the_first_writes_are_said) {
    sdfail_writes_t w = { 0 };
    for (uint32_t i = 0; i < SDFAIL_WRITES_SAID; i++)
        CHECK(sdfail_write_said(&w, 1000 + 8 * i, 8));
    CHECK_EQ(w.held, 0);
    CHECK(!sdfail_write_said(&w, 2000, 8));
    CHECK(!sdfail_write_said(&w, 1500, 8));
    CHECK(!sdfail_write_said(&w, 1700, 8));
    CHECK_EQ(w.held, 3);
    CHECK_EQ(w.from, 1500);
    CHECK_EQ(w.to, 2007);
}

TEST_MAIN(
    RUN(the_first_of_a_run_is_kept);
    RUN(a_read_does_not_end_a_run_of_writes);
    RUN(texts);
    RUN(the_longest_texts_fit);
    RUN(words);
    RUN(the_first_writes_are_said);
)

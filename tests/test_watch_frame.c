// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/watch_frame.c (#718): watch's header row and output rows over
// screen.c's layout, and the interval keys.

#include <stdio.h>
#include <string.h>

#include "edit/watch_frame.h"
#include "rowscratch.h"
#include "test.h"

static char out[SCREEN_ROW_BYTES + 1];

// Row r's contents, without screen_row_start()'s positioning.
static const char *row(const watch_frame_t *f, int r, int cols) {
    char start[32];
    size_t skip = screen_row_start(r, start);
    // into a block of exactly the bytes a screen that wide may use (rowscratch.h)
    TIGHT_ROW(out, cols, watch_frame_row(f, r, cols, tight));
    return out + skip;
}

#define CHECK_ROW(f, r, cols, want) do {                                                    \
        const char *got_ = row((f), (r), (cols));                                           \
        CHECK(!strcmp(got_, want));                                                         \
        if (strcmp(got_, want))                                                             \
            fprintf(stderr, "  row %d: \"%s\"\n  wanted: \"%s\"\n", (r), got_, want);       \
    } while (0)

static watch_frame_t f;

static void frame(const char *text) {
    memset(&f, 0, sizeof(f));
    f.line = "mem";
    f.interval = 20;
    f.text = text;
    f.len = text ? strlen(text) : 0;
    f.up = 3723;                                    // 1:02:03
    watch_frame_index(&f);
}

TEST(header_has_the_interval_line_and_uptime) {
    frame(NULL);
    CHECK_ROW(&f, 0, 30, "Every 2.0 s: mem    up 1:02:03");
    f.interval = 5;
    f.failed = true;
    CHECK_ROW(&f, 0, 40, "Every 0.5 s: mem  (failed)    up 1:02:03");
    f.failed = false;
    f.slow = 34;
    CHECK_ROW(&f, 0, 50, "Every 0.5 s: mem  (slow: 3.4 s)         up 1:02:03");
    f.slow = 0;
    f.note = "not enough memory";
    CHECK_ROW(&f, 0, 50, "Every 0.5 s: mem  (not enough memory)   up 1:02:03");
    // Too narrow for both: the line is cut before the time; narrower still, no time.
    CHECK_ROW(&f, 0, 20, "Every 0.5 up 1:02:03");
    CHECK_ROW(&f, 0, 10, "Every 0.5 ");
}

TEST(rows_are_the_output_lines_cut_not_wrapped) {
    frame("one\r\ntwo is longer than the screen\n\nlast without newline");
    CHECK_EQ(f.lines, 4);
    CHECK_ROW(&f, 1, 12, "one");
    CHECK_ROW(&f, 2, 12, "two is longe");
    CHECK_ROW(&f, 3, 12, "");
    CHECK_ROW(&f, 4, 12, "last without");
    CHECK_ROW(&f, 5, 12, "");                       // past the output: an empty row
    frame("a\x1b[2Jb\n");                          // a terminal's control: shown, not acted on
    CHECK_ROW(&f, 1, 20, "a?[2Jb");
    frame("");
    CHECK_EQ(f.lines, 0);
}

TEST(lines_past_the_screen_are_not_indexed) {
    static char many[SCREEN_ROWS_MAX * 3];
    many[0] = '\0';
    for (int i = 0; i < SCREEN_ROWS_MAX + 10; i++)
        strcat(many, "x\n");
    frame(many);
    CHECK_EQ(f.lines, SCREEN_ROWS_MAX - 1);
}

TEST(interval_keys_stay_in_bounds) {
    CHECK_EQ(watch_interval_key(20, '+'), 25);
    CHECK_EQ(watch_interval_key(20, '-'), 15);
    CHECK_EQ(watch_interval_key(WATCH_INTERVAL_MIN, '-'), WATCH_INTERVAL_MIN);
    CHECK_EQ(watch_interval_key(WATCH_INTERVAL_MAX, '+'), WATCH_INTERVAL_MAX);
    CHECK_EQ(watch_interval_key(20, 'x'), 20);
}

// The row scratch is as big as the width in use needs, no more (#1332; rowscratch.h gives the
// tests one of exactly that size): the header with the longest command line and every
// note, and rows of the characters that take the most bytes a column (four bytes with two
// four-byte marks each), fit at every width.
TEST(worst_case_rows_fit_the_scratch_of_their_width) {
    static const int widths[] = {20, 21, 33, 80, 132, 399, 400};
    static char text[3 * (402 * 12 + 1) + 1], line[256];
    size_t n = 0;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 402; c++) {
            memcpy(text + n, "\xf0\x9d\x90\x80\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7", 12);
            n += 12;
        }
        text[n++] = '\n';
    }
    text[n] = '\0';
    for (size_t i = 0; i + 12 < sizeof(line); i += 12)
        memcpy(line + i, "\xf0\x9d\x90\x80\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7", 12);
    frame(text);
    f.line = line;
    f.failed = true;
    f.slow = 12345;
    f.note = "not enough memory";
    f.up = 359999999;
    for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); w++)
        for (int r = 0; r < 4; r++)
            row(&f, r, widths[w]);
    f.up = 3;
    for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); w++)
        row(&f, 0, widths[w]);
}

TEST_MAIN(
    RUN(worst_case_rows_fit_the_scratch_of_their_width);
    RUN(header_has_the_interval_line_and_uptime);
    RUN(rows_are_the_output_lines_cut_not_wrapped);
    RUN(lines_past_the_screen_are_not_indexed);
    RUN(interval_keys_stay_in_bounds);
)

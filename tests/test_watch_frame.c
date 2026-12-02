// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/watch_frame.c (#718): watch's header row and output rows over
// screen.c's layout, and the interval keys.

#include <stdio.h>
#include <string.h>

#include "edit/watch_frame.h"
#include "test.h"

static char out[SCREEN_ROW_BYTES];

// Row r's contents, without screen_row_start()'s positioning.
static const char *row(const watch_frame_t *f, int r, int cols) {
    char start[32];
    size_t skip = screen_row_start(r, start);
    size_t n = watch_frame_row(f, r, cols, out);
    out[n] = '\0';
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

TEST_MAIN(
    RUN(header_has_the_interval_line_and_uptime);
    RUN(rows_are_the_output_lines_cut_not_wrapped);
    RUN(lines_past_the_screen_are_not_indexed);
    RUN(interval_keys_stay_in_bounds);
)

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `watch`'s screen (#718, docs/design/jobs.md §5): a header row, `Every 2.0 s: <line>` with the
// state after it and the uptime at the right, then the last run's output, a line per row, long
// lines cut (not wrapped), anything a terminal could act on shown as '?' (screen.c's layout).
// And the interval's keys. Pure C over screen.c, host tested.

#ifndef SOS_WATCH_FRAME_H
#define SOS_WATCH_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edit/screen.h"

#define WATCH_INTERVAL_MIN  5           // tenths of a second: 0.5 s
#define WATCH_INTERVAL_MAX  600         // 60 s
#define WATCH_INTERVAL_DEF  20          // 2 s
#define WATCH_INTERVAL_STEP 5           // + and - change it by 0.5 s

typedef struct {
    const char *line;           // the watched line, as typed
    unsigned interval;          // tenths of a second
    const char *text;           // the last run's output (NULL: none yet)
    size_t len;
    bool failed;                // the command said it failed
    unsigned slow;              // tenths of a second the run under way has taken past the
                                // interval (0: not slow)
    const char *note;           // a short state for the header ("not enough memory"), or NULL
    uint32_t up;                // seconds since boot, at the right
    // Where each shown line starts (watch_frame_index()).
    size_t start[SCREEN_ROWS_MAX];
    size_t end[SCREEN_ROWS_MAX];
    int lines;
} watch_frame_t;

// Find the lines of f->text (after it changed): at most SCREEN_ROWS_MAX - 1, the rows under the
// header; a "\r" before a line's "\n" isn't shown.
void watch_frame_index(watch_frame_t *f);

// Row r (0 the header) of a screen `cols` wide, into out (SCREEN_ROW_BYTES_FOR(cols)): screen_row_start()
// and the contents. Returns the length.
size_t watch_frame_row(const watch_frame_t *f, int r, int cols, char *out);

// The interval after a key: '+' and '-' move it by WATCH_INTERVAL_STEP within the limits; any
// other key leaves it.
unsigned watch_interval_key(unsigned interval, int key);

#endif

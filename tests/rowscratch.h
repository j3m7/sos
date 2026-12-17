// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The row scratch for a renderer's tests: a block of exactly the bytes a screen of that width may
// use (SCREEN_ROW_BYTES_FOR()), as the full-screen host sizes it on the board (#1332), so the
// sanitizer catches a row that outgrows its width's bound. The tests' sizes go through
// scratch_for() before the renderer's own resize: a screen is never wider than its scratch.

#ifndef SOS_TEST_ROWSCRATCH_H
#define SOS_TEST_ROWSCRATCH_H

#include <stdlib.h>

#include "edit/screen.h"

static char *scratch_block;

// A new scratch for `cols` columns (clamped as screen_resize() does), in place of the last one:
// one screen at a time, and not while a row is cut short.
static inline void scratch_for(screen_t *s, int cols) {
    if (cols < SCREEN_COLS_MIN)
        cols = SCREEN_COLS_MIN;
    if (cols > SCREEN_COLS_MAX)
        cols = SCREEN_COLS_MAX;
    char *block = malloc(SCREEN_ROW_BYTES_FOR(cols));
    if (!block)
        abort();
    screen_set_row(s, block, cols);
    free(scratch_block);
    scratch_block = block;
}

// One row rendered into a block of exactly `cols` columns' bytes by `call` (which uses `tight`
// as its output and gives the length), copied to `out` with a NUL.
#define TIGHT_ROW(out, cols, call) do {                                                     \
        char *tight = malloc(SCREEN_ROW_BYTES_FOR(cols));                                   \
        if (!tight)                                                                         \
            abort();                                                                        \
        size_t n_ = (call);                                                                 \
        memcpy((out), tight, n_);                                                           \
        (out)[n_] = '\0';                                                                   \
        free(tight);                                                                        \
    } while (0)

#endif

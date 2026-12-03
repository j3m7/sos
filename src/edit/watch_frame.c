// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See watch_frame.h.

#include "edit/watch_frame.h"

#include <stdio.h>
#include <string.h>

void watch_frame_index(watch_frame_t *f) {
    f->lines = 0;
    size_t i = 0;
    while (f->text && i < f->len && f->lines < SCREEN_ROWS_MAX - 1) {
        const char *nl = memchr(f->text + i, '\n', f->len - i);
        size_t end = nl ? (size_t)(nl - f->text) : f->len;
        f->start[f->lines] = i;
        f->end[f->lines] = end > i && f->text[end - 1] == '\r' ? end - 1 : end;
        f->lines++;
        i = end + 1;
    }
}

static size_t header(const watch_frame_t *f, int cols, char *out, size_t n) {
    char left[384];                                 // the line (256 at most) and the state
    int l = snprintf(left, sizeof(left), "Every %u.%u s: %s", f->interval / 10, f->interval % 10,
                     f->line);
    if (f->failed && l >= 0 && (size_t)l < sizeof(left))
        l += snprintf(left + l, sizeof(left) - (size_t)l, "  (failed)");
    if (f->slow && l >= 0 && (size_t)l < sizeof(left))
        l += snprintf(left + l, sizeof(left) - (size_t)l, "  (slow: %u.%u s)", f->slow / 10,
                      f->slow % 10);
    if (f->note && l >= 0 && (size_t)l < sizeof(left))
        snprintf(left + l, sizeof(left) - (size_t)l, "  (%s)", f->note);
    char right[32];
    snprintf(right, sizeof(right), "up %lu:%02lu:%02lu", (unsigned long)(f->up / 3600),
             (unsigned long)(f->up / 60 % 60), (unsigned long)(f->up % 60));
    size_t rlen = strlen(right);
    if ((size_t)cols < rlen + 2) {                  // no room for the time: the left part only
        size_t used;
        return screen_put_text(out, n, left, (size_t)cols, &used);
    }
    size_t used;
    n = screen_put_text(out, n, left, (size_t)cols - rlen - 1, &used);
    for (; used < (size_t)cols - rlen; used++)
        out[n++] = ' ';
    return screen_put(out, n, right, rlen);
}

size_t watch_frame_row(const watch_frame_t *f, int r, int cols, char *out) {
    size_t n = screen_row_start(r, out);
    if (r == 0)
        return header(f, cols, out, n);
    int i = r - 1;
    if (i >= f->lines)
        return n;
    return screen_text(out, n, (const unsigned char *)f->text + f->start[i],
                       f->end[i] - f->start[i], 0, (size_t)cols);
}

unsigned watch_interval_key(unsigned interval, int key) {
    if (key == '+' && interval + WATCH_INTERVAL_STEP <= WATCH_INTERVAL_MAX)
        return interval + WATCH_INTERVAL_STEP;
    if (key == '-' && interval >= WATCH_INTERVAL_MIN + WATCH_INTERVAL_STEP)
        return interval - WATCH_INTERVAL_STEP;
    return interval;
}

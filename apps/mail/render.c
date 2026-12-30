// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See render.h.

#include "render.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "proto/mime_text.h"

#define TEXT_STEP (32u << 10)

static void add_text(void *arg, const uint8_t *b, size_t n) {
    render_t *t = arg;
    while (n && !t->cut) {
        if (t->n == t->room) {
            char *more = t->most && t->n >= t->most ? NULL : realloc(t->b, t->room + TEXT_STEP);
            if (!more) {
                t->cut = true;
                break;
            }
            t->b = more;
            t->room += TEXT_STEP;
        }
        size_t k = t->room - t->n < n ? t->room - t->n : n;
        memcpy(t->b + t->n, b, k);
        t->n += k;
        b += k;
        n -= k;
    }
}

const char *render_message(int fd, unsigned flags, size_t most, render_t *to) {
    static uint8_t piece[4096];
    ssize_t n;
    uint64_t pos, end;
    mime_text_t *t = malloc(mime_text_size());
    memset(to, 0, sizeof *to);
    to->most = most;
    if (!t)
        return "not enough memory";
    mime_text_init(t, flags, add_text, to);
    while ((n = read(fd, piece, sizeof piece)) > 0)
        mime_text_scan(t, piece, (size_t)n);
    if (n == 0 && mime_text_start(t, &pos, &end)) {
        if (lseek(fd, (off_t)pos, SEEK_SET) < 0)
            n = -1;
        while (n >= 0 && pos < end) {
            n = read(fd, piece, end - pos < sizeof piece ? (size_t)(end - pos) : sizeof piece);
            if (n <= 0)
                break;
            mime_text_body(t, piece, (size_t)n);
            pos += (uint64_t)n;
        }
        if (n >= 0)
            mime_text_body_end(t);
    }
    const char *why = n < 0 ? strerror(errno) : NULL;
    if (!why)
        mime_text_list(t);
    free(t);
    return why;
}

void render_free(render_t *t) {
    free(t->b);
    memset(t, 0, sizeof *t);
}

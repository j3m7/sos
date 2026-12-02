// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Output held for a terminal that isn't there now (see holdbuf.h).

#include "shell/holdbuf.h"

#include <stdio.h>
#include <string.h>

void holdbuf_init(holdbuf_t *h, char *buf, size_t cap) {
    h->buf = buf;
    h->cap = cap;
    h->start = h->len = h->dropped = 0;
    h->dropped_last = '\n';
}

size_t holdbuf_room(const holdbuf_t *h) {
    return h->cap - h->len;
}

void holdbuf_put(holdbuf_t *h, const char *s, size_t n) {
    if (!n || !h->cap)
        return;
    if (n >= h->cap) {                  // only its end fits: everything held before goes
        h->dropped += h->len + (n - h->cap);
        if (n > h->cap)
            h->dropped_last = s[n - h->cap - 1];
        else if (h->len)
            h->dropped_last = h->buf[(h->start + h->len - 1) % h->cap];
        memcpy(h->buf, s + (n - h->cap), h->cap);
        h->start = 0;
        h->len = h->cap;
        return;
    }
    size_t over = h->len + n > h->cap ? h->len + n - h->cap : 0;
    if (over) {
        h->dropped_last = h->buf[(h->start + over - 1) % h->cap];
        h->start = (h->start + over) % h->cap;
        h->len -= over;
        h->dropped += over;
    }
    size_t end = (h->start + h->len) % h->cap;
    size_t first = n < h->cap - end ? n : h->cap - end;
    memcpy(h->buf + end, s, first);
    memcpy(h->buf, s + first, n - first);
    h->len += n;
}

void holdbuf_replay(holdbuf_t *h, void (*write)(void *ctx, const char *s, int n), void *ctx,
                    const char *eol) {
    size_t skip = 0;
    if (h->dropped && h->len && h->dropped_last != '\n') {
        while (skip < h->len && h->buf[(h->start + skip) % h->cap] != '\n')
            skip++;
        skip = skip < h->len ? skip + 1 : 0;    // no newline at all: show it as it is
    }
    if (h->dropped + skip) {
        char note[64];
        int n = snprintf(note, sizeof(note), "[... %u bytes not shown ...]%s",
                         (unsigned)(h->dropped + skip), eol);
        write(ctx, note, n);
    }
    size_t at = (h->start + skip) % h->cap, left = h->len - skip;
    while (left) {
        size_t chunk = left < h->cap - at ? left : h->cap - at;
        write(ctx, h->buf + at, (int)chunk);
        at = (at + chunk) % h->cap;
        left -= chunk;
    }
    h->start = h->len = h->dropped = 0;
    h->dropped_last = '\n';
}

size_t holdbuf_get(holdbuf_t *h, char *out, size_t n) {
    if (n > h->len)
        n = h->len;
    if (!n)
        return 0;
    size_t first = n < h->cap - h->start ? n : h->cap - h->start;
    memcpy(out, h->buf + h->start, first);
    memcpy(out + first, h->buf, n - first);
    h->len -= n;
    h->start = h->len ? (h->start + n) % h->cap : 0;
    return n;
}

void holdbuf_move(holdbuf_t *h, char *buf, size_t cap) {
    size_t len = h->len;
    if (len > cap)                      // can't happen: the caller sized it
        len = cap;
    if (len) {
        size_t first = len < h->cap - h->start ? len : h->cap - h->start;
        memcpy(buf, h->buf + h->start, first);
        memcpy(buf + first, h->buf, len - first);
    }
    h->buf = buf;
    h->cap = cap;
    h->start = 0;
    h->len = len;
}

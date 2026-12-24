// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The writer of the record format of script_info.h.

#include "script/script_info.h"

#include <string.h>

void script_info_begin(script_info_t *w, uint8_t *buf, size_t cap) {
    *w = (script_info_t){.buf = buf, .cap = cap};
}

static void put(script_info_t *w, const void *p, size_t n) {
    if (w->failed || n > w->cap - w->len) {
        w->failed = true;
        return;
    }
    memcpy(w->buf + w->len, p, n);
    w->len += n;
}

static void head(script_info_t *w, char type, const char *name) {
    size_t n = strlen(name);
    if (n > UINT8_MAX) {
        w->failed = true;
        return;
    }
    uint8_t h[2] = {(uint8_t)type, (uint8_t)n};
    put(w, h, sizeof(h));
    put(w, name, n);
}

void script_info_int(script_info_t *w, const char *name, int64_t v) {
    head(w, 'i', name);
    put(w, &v, sizeof(v));
}

void script_info_num(script_info_t *w, const char *name, double v) {
    head(w, 'n', name);
    put(w, &v, sizeof(v));
}

void script_info_bool(script_info_t *w, const char *name, bool v) {
    uint8_t b = v ? 1 : 0;
    head(w, 'b', name);
    put(w, &b, 1);
}

void script_info_str(script_info_t *w, const char *name, const char *s) {
    if (!s)
        return;
    size_t n = strlen(s);
    if (n > UINT16_MAX) {
        w->failed = true;
        return;
    }
    uint16_t len = (uint16_t)n;
    head(w, 's', name);
    put(w, &len, sizeof(len));
    put(w, s, n);
}

void script_info_open(script_info_t *w, const char *name) {
    if (++w->depth > SCRIPT_INFO_DEPTH)
        w->failed = true;
    head(w, '{', name);
}

void script_info_close(script_info_t *w) {
    if (--w->depth < 0)
        w->failed = true;
    uint8_t t = '}';
    put(w, &t, 1);
}

size_t script_info_end(script_info_t *w) {
    return w->failed || w->depth != 0 ? 0 : w->len;
}

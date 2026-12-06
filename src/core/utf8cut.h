// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Cutting UTF-8 text to fit a buffer on a character boundary, never inside a sequence (#886). A
// cut inside one leaves a broken character that the terminal shows as '?' and a pipe passes on
// as it is. Header-only.

#ifndef SOS_UTF8CUT_H
#define SOS_UTF8CUT_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static inline bool utf8_continuation(char c) {
    return ((unsigned char)c & 0xc0) == 0x80;
}

// The length of the longest start of s[0..len) that is at most `max` bytes and ends on a
// character boundary.
static inline size_t utf8_cut(const char *s, size_t len, size_t max) {
    if (len <= max)
        return len;
    size_t n = max;
    while (n > 0 && utf8_continuation(s[n]))
        n--;
    return n;
}

// Where the longest end of s[0..len) that is at most `max` bytes and starts on a character
// boundary begins.
static inline size_t utf8_tail(const char *s, size_t len, size_t max) {
    if (len <= max)
        return 0;
    size_t at = len - max;
    while (at < len && utf8_continuation(s[at]))
        at++;
    return at;
}

// `s` into out[cap] (cap > 0), cut on a character boundary if it doesn't fit.
static inline void utf8_copy(char *out, size_t cap, const char *s) {
    size_t n = utf8_cut(s, strlen(s), cap - 1);
    memcpy(out, s, n);
    out[n] = '\0';
}

#endif

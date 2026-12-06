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
#include <stdio.h>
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

// The bytes in the UTF-8 sequence that starts with `c` (1 for a stray byte).
static inline size_t utf8_seq_len(char c) {
    unsigned char u = (unsigned char)c;
    return u >= 0xf0 ? 4 : u >= 0xe0 ? 3 : u >= 0xc0 ? 2 : 1;
}

// `s` into out[cap] (cap > 0), cut on a character boundary if it doesn't fit. Only `out` is
// looked at after the copy: a short `s` is never read past its end.
static inline void utf8_copy(char *out, size_t cap, const char *s) {
    int r = snprintf(out, cap, "%s", s);
    if (r < 0 || (size_t)r < cap)
        return;                             // whole
    size_t n = cap - 1, lead = n;           // cut: drop a last character left incomplete
    while (lead > 0 && utf8_continuation(out[lead - 1]))
        lead--;
    if (lead > 0 && lead - 1 + utf8_seq_len(out[lead - 1]) > n)
        out[lead - 1] = '\0';
}

#endif

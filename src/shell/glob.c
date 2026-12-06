// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See glob.h.

#include "shell/glob.h"

#include <string.h>

// A byte that isn't part of a valid UTF-8 sequence: a value of its own, above every code point,
// so it equals only the same byte and is never folded.
#define GLOB_RAW 0x110000u

// The character at *s, and *s moved past it. *s must not be at the NUL.
static uint32_t next_char(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    unsigned char b = p[0];
    uint32_t c;
    int more;
    unsigned char lo = 0x80, hi = 0xbf;     // the second byte's range (RFC 3629's table)
    if (b < 0x80) {
        *s += 1;
        return b;
    } else if (b >= 0xc2 && b <= 0xdf) {
        c = b & 0x1f;
        more = 1;
    } else if (b >= 0xe0 && b <= 0xef) {
        c = b & 0x0f;
        more = 2;
        if (b == 0xe0)
            lo = 0xa0;                      // not overlong
        else if (b == 0xed)
            hi = 0x9f;                      // not a surrogate
    } else if (b >= 0xf0 && b <= 0xf4) {
        c = b & 0x07;
        more = 3;
        if (b == 0xf0)
            lo = 0x90;
        else if (b == 0xf4)
            hi = 0x8f;                      // not past U+10FFFF
    } else {
        *s += 1;
        return GLOB_RAW + b;
    }
    for (int i = 1; i <= more; i++) {
        unsigned char x = p[i];             // a NUL stops here: it's out of every range
        if (x < (i == 1 ? lo : 0x80) || x > (i == 1 ? hi : 0xbf)) {
            *s += 1;
            return GLOB_RAW + b;
        }
        c = c << 6 | (x & 0x3f);
    }
    *s += 1 + more;
    return c;
}

static uint32_t folded(uint32_t c, glob_fold_fn fold) {
    return c < GLOB_RAW ? fold(c) : c;
}

bool glob_match(const char *pattern, const char *name, glob_fold_fn fold) {
    if (name[0] == '.' && pattern[0] != '.')
        return false;
    const char *p = pattern, *n = name;
    // The last `*` seen: the pattern after it, and where in the name it would take one more
    // character from. A mismatch goes back there; an earlier `*` never needs revisiting (the
    // usual linear-backtracking loop, without recursion).
    const char *star_p = NULL, *star_n = NULL;
    while (*n) {
        if (*p == '*') {
            while (*p == '*')
                p++;
            star_p = p;
            star_n = n;
            continue;
        }
        if (*p == '?') {
            p++;
            next_char(&n);
            continue;
        }
        if (*p) {
            const char *pp = p, *nn = n;
            uint32_t a = next_char(&pp), b = next_char(&nn);
            if (a == b || folded(a, fold) == folded(b, fold)) {
                p = pp;
                n = nn;
                continue;
            }
        }
        if (!star_p)
            return false;
        next_char(&star_n);                 // the `*` takes one more character
        n = star_n;
        p = star_p;
    }
    while (*p == '*')
        p++;
    return !*p;
}

bool glob_has_wildcard(const char *s) {
    return strpbrk(s, "*?") != NULL;
}

int glob_compare(const char *a, const char *b, glob_fold_fn fold) {
    const char *x = a, *y = b;
    while (*x && *y) {
        uint32_t c = folded(next_char(&x), fold), d = folded(next_char(&y), fold);
        if (c != d)
            return c < d ? -1 : 1;
    }
    if (*x || *y)                           // one is the start of the other: it comes first
        return *x ? 1 : -1;
    int r = strcmp(a, b);
    return r < 0 ? -1 : r > 0;
}

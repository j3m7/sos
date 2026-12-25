// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a terminal keeps between sequences, as xterm does it, for the tests of what an SSH session
// leaves behind (src/ssh/sshc_term.c): fed with the filter's output, whole sequences only.

#ifndef SOS_TERMSIM_H
#define SOS_TERMSIM_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    bool colour, shifted, g0, g1;       // text attributes, and character sets other than ASCII
} termsim_pen_t;

typedef struct {
    termsim_pen_t pen, saved;           // the cursor's, and those saved with it
    bool alt, margins, insert, keypad, cursor_keys, reverse, no_wrap, hidden, paste;
} termsim_t;                            // all zero: as a session finds it

static inline void termsim_mode(termsim_t *t, unsigned n, bool on) {
    if (n == 1048 || n == 1049) {       // the cursor is saved, or restored, with its pen
        if (on)
            t->saved = t->pen;
        else
            t->pen = t->saved;
    }
    if (n == 47 || n == 1047 || n == 1049)
        t->alt = on;
    bool *flag = n == 1 ? &t->cursor_keys : n == 5 ? &t->reverse : n == 2004 ? &t->paste : NULL;
    if (flag)
        *flag = on;
    if (n == 7)
        t->no_wrap = !on;
    if (n == 25)
        t->hidden = !on;
}

static inline void termsim_feed(termsim_t *t, const char *p, size_t len) {
    const char *end = p + len;
    while (p < end) {
        char c = *p++;
        if (c == 0x0e || c == 0x0f)
            t->pen.shifted = c == 0x0e;
        if (c != 0x1b || p == end)
            continue;
        c = *p++;
        if ((c == '(' || c == ')') && p < end)
            *(c == '(' ? &t->pen.g0 : &t->pen.g1) = *p++ != 'B';
        else if (c == '7')
            t->saved = t->pen;
        else if (c == '8')
            t->pen = t->saved;
        else if (c == '=' || c == '>')
            t->keypad = c == '=';
        if (c != '[')
            continue;
        const char *from = p;
        while (p < end && (unsigned char)*p < 0x40)
            p++;
        if (p == end)
            return;
        size_t n = (size_t)(p - from);
        char final = *p++;
        if (final == 'm')
            t->pen.colour = !(n == 0 || (n == 1 && *from == '0'));
        else if (final == 'r')
            t->margins = n > 0;
        else if (final == 's')
            t->saved = t->pen;
        else if (final == 'u')
            t->pen = t->saved;
        else if ((final == 'h' || final == 'l') && n && *from != '?')
            t->insert = final == 'h';
        else if ((final == 'h' || final == 'l') && n)
            for (const char *q = from + 1; q < from + n; q++) {
                unsigned v = 0;
                for (; q < from + n && *q >= '0' && *q <= '9'; q++)
                    v = v * 10 + (unsigned)(*q - '0');
                termsim_mode(t, v, final == 'h');
            }
    }
}

// As a session found it? The saved cursor isn't looked at: nothing brings it back unasked.
static inline bool termsim_clean(const termsim_t *t) {
    return !t->pen.colour && !t->pen.shifted && !t->pen.g0 && !t->pen.g1 && !t->alt &&
           !t->margins && !t->insert && !t->keypad && !t->cursor_keys && !t->reverse &&
           !t->no_wrap && !t->hidden && !t->paste;
}

static inline bool termsim_same_modes(const termsim_t *a, const termsim_t *b) {
    return a->alt == b->alt && a->insert == b->insert && a->keypad == b->keypad &&
           a->cursor_keys == b->cursor_keys && a->reverse == b->reverse &&
           a->no_wrap == b->no_wrap && a->hidden == b->hidden && a->paste == b->paste;
}

#endif

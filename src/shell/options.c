// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See options.h.

#include "shell/options.h"

#include <stdio.h>
#include <string.h>

#define COUNT_DIGITS 6      // 999999

static bool digit(char c) { return c >= '0' && c <= '9'; }

static bool is_option(const char *w) { return w[0] == '-' && w[1]; }

// The letter in `known`, or NULL.
static const char *find(const char *known, char c) {
    return c == ':' || c == '#' ? NULL : strchr(known, c);
}

// Does the option word take the word after it as its value?
static bool takes_next(const char *w, const char *known) {
    if (w[1] == '-')
        return false;
    for (const char *p = w + 1; *p; p++) {
        if (known[0] == '#' && digit(*p))
            continue;
        const char *k = find(known, *p);
        if (!k)
            return false;
        if (k[1] == ':')
            return !p[1];
    }
    return false;
}

// Word `from` to place `to`, before it; those between move up by one.
static void move_down(char **v, unsigned char *kind, int from, int to) {
    char *w = v[from];
    memmove((void *)(v + to + 1), (const void *)(v + to), (size_t)(from - to) * sizeof(*v));
    v[to] = w;
    if (kind) {
        unsigned char k = kind[from];
        memmove(kind + to + 1, kind + to, (size_t)(from - to));
        kind[to] = k;
    }
}

int options_sort(int argc, char **argv, unsigned char *kind, const char *known) {
    int out = 1;
    for (int i = 1; i < argc; i++) {
        if (!is_option(argv[i]))
            continue;
        bool end = !strcmp(argv[i], "--"), value = takes_next(argv[i], known) && i + 1 < argc;
        move_down(argv, kind, i, out++);
        if (value)
            move_down(argv, kind, ++i, out++);
        if (end)
            break;
    }
    return out;
}

void options_begin(options_t *o, int argc, char **argv, const char *known) {
    int n = options_sort(argc, argv, NULL, known);
    *o = (options_t){.known = known, .v = argv, .n = n, .at = 1};
}

int options_next(options_t *o) {
    o->value = NULL;
    if (!o->in) {
        if (o->at >= o->n)
            return OPTIONS_END;
        const char *w = o->v[o->at++];
        if (!strcmp(w, "--"))                   // the last of them: options_sort() stopped there
            return OPTIONS_END;
        if (w[1] == '-') {
            snprintf(o->why, sizeof(o->why), "%.40s: unknown option", w);
            return OPTIONS_BAD;
        }
        o->in = w + 1;
    }
    const char *p = o->in;
    int c = (unsigned char)*p;
    if (o->known[0] == '#' && digit(*p)) {
        o->value = p;
        while (digit(*p))
            p++;
        c = '#';
    } else {
        const char *k = find(o->known, *p);
        if (!k) {                               // part of a character that isn't ASCII: the whole word
            if (c > ' ' && c < 0x7f)
                snprintf(o->why, sizeof(o->why), "-%c: unknown option", c);
            else
                snprintf(o->why, sizeof(o->why), "%.40s: unknown option", o->v[o->at - 1]);
            return OPTIONS_BAD;
        }
        p++;
        if (k[1] == ':') {
            o->value = *p ? p : o->at < o->n ? o->v[o->at++] : NULL;
            if (!o->value) {
                snprintf(o->why, sizeof(o->why), "-%c: a value is missing", c);
                return OPTIONS_BAD;
            }
            p = "";
        }
    }
    o->in = *p ? p : NULL;
    return c;
}

bool options_count(options_t *o, unsigned long least, unsigned long *n) {
    const char *p = o->value;
    unsigned long v = 0;
    while (*p == '0' && digit(p[1]))
        p++;
    int digits = 0;
    for (; digit(*p) && digits <= COUNT_DIGITS; p++, digits++)
        v = v * 10 + (unsigned long)(*p - '0');
    // After '#' more letters may follow (`-5f`): options_next() goes on there.
    bool whole = !*p || (o->in && p == o->in);
    if (digits && digits <= COUNT_DIGITS && whole && v >= least) {
        *n = v;
        return true;
    }
    snprintf(o->why, sizeof(o->why), "%.16s: not a number from %lu to 999999", o->value, least);
    return false;
}

bool options_part(options_t *o, int c, bool plus, options_part_t *part) {
    if (c == OPTIONS_BAD)
        return false;
    part->bytes = c == 'c';
    part->from = plus && *o->value == '+' && digit(o->value[1]);
    o->value += part->from;
    return options_count(o, 0, &part->n);
}

size_t options_part_skip(const char *buf, size_t len, bool bytes, unsigned long *skip) {
    size_t i = 0;
    if (bytes) {
        i = *skip < len ? (size_t)*skip : len;
        *skip -= i;
        return i;
    }
    while (i < len && *skip)
        if (buf[i++] == '\n')
            --*skip;
    return i;
}

int options_echo(int argc, char **argv, bool *newline) {
    int i = 1;
    *newline = true;
    for (; i < argc && is_option(argv[i]) && !argv[i][1 + strspn(argv[i] + 1, "neE")]; i++) {
        if (strchr(argv[i], 'e'))
            return -1;
        if (strchr(argv[i], 'n'))
            *newline = false;
    }
    return i;
}

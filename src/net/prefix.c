// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/prefix.h"

#include <stdio.h>
#include <string.h>

bool prefix_word(const char **text, char out[PREFIX_WORD]) {
    const char *t = *text;
    while (*t == ' ' || *t == '\t')
        t++;
    size_t n = 0;
    for (; *t && *t != ' ' && *t != '\t'; t++)
        if (n++ < PREFIX_WORD - 1)
            out[n - 1] = *t;
    if (n >= PREFIX_WORD)
        memcpy(out, "?", 2);
    else
        out[n] = '\0';
    *text = t;
    return n;
}

long prefix_number(const char *s, char end, long max, const char **after) {
    long v = 0;
    const char *t = s;
    for (; *t >= '0' && *t <= '9'; t++) {
        v = v * 10 + (*t - '0');
        if (v > max)
            return -1;
    }
    if (t == s || *t != end || (*s == '0' && t > s + 1))
        return -1;
    if (after)
        *after = t + 1;
    return v;
}

bool prefix_parse(const char *s, uint32_t *net, uint8_t *prefix) {
    const char *slash = strchr(s, '/');
    long bits = slash ? prefix_number(slash + 1, '\0', 32, NULL) : 32;
    if (bits < 0)
        return false;
    uint32_t ip = 0;
    for (int i = 0; i < 4; i++) {
        long v = prefix_number(s, i < 3 ? '.' : slash ? '/' : '\0', 255, &s);
        if (v < 0)
            return false;
        ip = ip << 8 | (uint32_t)v;
    }
    *prefix = (uint8_t)bits;
    *net = ip & prefix_mask(*prefix);
    return true;
}

void prefix_text(uint32_t net, unsigned prefix, char out[PREFIX_TEXT]) {
    int n = snprintf(out, PREFIX_TEXT, "%u.%u.%u.%u", (unsigned)(net >> 24),
                     (unsigned)(net >> 16 & 255), (unsigned)(net >> 8 & 255), (unsigned)(net & 255));
    if (prefix < 32)
        snprintf(out + n, PREFIX_TEXT - (size_t)n, "/%u", prefix & 31);
}

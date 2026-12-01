// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Reading the describe string (core/version.h). Pure text, no firmware state, so the host tests
// link it as is (tests/test_version.c).

#include "core/version.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

static bool all_hex(const char *s, size_t n) {
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
            return false;
    return true;
}

static bool all_digits(const char *s, size_t n) {
    if (n == 0 || n > 9)                // more than 9 digits doesn't fit an unsigned anyway
        return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

// cmake/version.cmake asks git for tags matching v[0-9]*, so a describe string naming a tag starts
// so, and a bare hash (no tag yet) or "unknown" never does.
static bool tagged(const char *describe) {
    return describe && describe[0] == 'v' && describe[1] >= '0' && describe[1] <= '9';
}

bool version_tag(const char *describe, char *tag, size_t tag_cap, unsigned *since) {
    if (tag_cap)
        tag[0] = '\0';
    *since = 0;
    if (!tagged(describe))
        return false;
    size_t len = strlen(describe);
    static const char dirty[] = "-dirty";
    if (len > sizeof dirty - 1 && strcmp(describe + len - (sizeof dirty - 1), dirty) == 0)
        len -= sizeof dirty - 1;
    // "<tag>-<n>-g<hash>" past a tag, from the end: a tag may hold '-' itself ("v0.4.0-rc.1").
    size_t tag_len = len;
    unsigned n = 0;
    const char *g = NULL;
    for (size_t i = len; i-- > 1;)
        if (describe[i] == 'g' && describe[i - 1] == '-') {
            g = describe + i - 1;
            break;
        }
    if (g && all_hex(g + 2, (size_t)(describe + len - (g + 2)))) {
        const char *dash = g;
        while (dash > describe && dash[-1] != '-')
            dash--;
        // dash is the first digit of <n>; the '-' before it ends the tag.
        if (dash > describe + 1 && all_digits(dash, (size_t)(g - dash))) {
            for (const char *p = dash; p < g; p++)
                n = n * 10 + (unsigned)(*p - '0');
            tag_len = (size_t)(dash - 1 - describe);
        }
    }
    if (tag_len >= tag_cap || tag_len > INT_MAX)
        return false;
    snprintf(tag, tag_cap, "%.*s", (int)tag_len, describe);
    *since = n;
    return true;
}

void version_name(char *buf, size_t cap, const char *describe, const char *commit) {
    if (tagged(describe))
        snprintf(buf, cap, "%s (%s)", describe, commit);
    else
        snprintf(buf, cap, "%s", commit);
}

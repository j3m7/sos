// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What Tab offers after a program's name (tabfile.h).

#include "shell/tabfile.h"

#include <stdio.h>
#include <string.h>

static bool blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// The next run of bytes that aren't blank in *at..end: its length, 0 for none. *at is behind it.
static size_t token(const char **at, const char *end, const char **word) {
    while (*at < end && blank(**at))
        (*at)++;
    *word = *at;
    while (*at < end && !blank(**at))
        (*at)++;
    return (size_t)(*at - *word);
}

// The next of the words typed from *i on that isn't an option, or NULL.
static const char *typed(char *const *words, int n, int *i) {
    while (*i < n && words[*i][0] == '-')
        (*i)++;
    return *i < n ? words[(*i)++] : NULL;
}

bool tabfile_find(const char *text, size_t len, char *const *words, int n, tabfile_line_t *line) {
    const char *at = text, *const end = text + len;
    int most = -1;
    while (at < end) {
        const char *stop = memchr(at, '\n', (size_t)(end - at));
        if (!stop)
            stop = end;
        const char *colon = *at == '#' ? NULL : memchr(at, ':', (size_t)(stop - at));
        if (colon) {
            int i = 0, count = 0;
            bool same = true;
            const char *word;
            for (size_t k; same && (k = token(&at, colon, &word)) > 0;) {
                if (*word == '-')
                    continue;
                count++;
                const char *t = typed(words, n, &i);
                same = t && strlen(t) == k && !memcmp(t, word, k);
            }
            if (same && count > most) {
                most = count;
                *line = (tabfile_line_t){colon + 1, stop, typed(words, n, &i) != NULL};
            }
        }
        at = stop < end ? stop + 1 : end;
    }
    return most >= 0;
}

// A folder, the n bytes at s: "<path>/*<ending>", an absolute path, with one '*' and that in its last part.
static bool folder(const char *s, size_t n, unsigned uid, tabfile_offer_t *o) {
    const char *star = memchr(s, '*', n);
    if (!star || *s != '/' || star[-1] != '/')
        return false;
    const char *ending = star + 1;
    const size_t left = (size_t)(s + n - ending);
    if (left > TABFILE_WORD_MAX || memchr(ending, '*', left) || memchr(ending, '/', left))
        return false;
    memcpy(o->ending, ending, left);
    o->ending[left] = '\0';
    size_t out = 0;
    for (const char *p = s; p < star;) {
        char id[12] = {*p, '\0'};
        size_t took = 1;
        if (star - p >= 4 && !memcmp(p, "%uid", 4)) {
            snprintf(id, sizeof(id), "%u", uid);
            took = 4;
        }
        const size_t k = strlen(id);
        if (out + k > TABFILE_DIR_MAX)
            return false;
        memcpy(o->text + out, id, k);
        out += k;
        p += took;
    }
    o->text[out] = '\0';
    o->kind = TABFILE_NAMES;
    return true;
}

static bool offer_of(const char *s, size_t n, unsigned uid, tabfile_offer_t *o) {
    *o = (tabfile_offer_t){.kind = TABFILE_WORD};
    for (size_t i = 0; i < n; i++)
        if (s[i] <= ' ' || s[i] > '~')
            return false;
    if (*s == '{') {
        if (n < 3 || s[n - 1] != '}')
            return false;
        if (n == 6 && !memcmp(s, "{file}", 6)) {
            o->kind = TABFILE_FILES;
            return true;
        }
        return folder(s + 1, n - 2, uid, o);
    }
    for (; n && (s[n - 1] == '!' || s[n - 1] == '+'); n--)
        *(s[n - 1] == '!' ? &o->root : &o->nospace) = true;
    if (!n || n > TABFILE_WORD_MAX || *s == '~')        // (a ~ in front would be the home on the line)
        return false;
    memcpy(o->text, s, n);
    o->text[n] = '\0';
    return true;
}

bool tabfile_next(tabfile_line_t *line, unsigned uid, tabfile_offer_t *offer) {
    const char *word;
    for (size_t n; (n = token(&line->at, line->end, &word)) > 0;)
        if (offer_of(word, n, uid, offer) && (!line->beyond || offer->kind == TABFILE_FILES))
            return true;
    return false;
}

bool tabfile_path(char *path) {
    char *name = strrchr(path, '/');
    if (!name || name - path < 4 || memcmp(name - 4, "/bin", 4))
        return false;
    memcpy(name - 3, "tab", 3);
    return true;
}

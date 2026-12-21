// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Running a script by its name: the name rules, the search and the first line (byname.h).

#include "shell/byname.h"

#include <stdio.h>
#include <string.h>

bool byname_name_ok(const char *word) {
    if (!word || !*word || *word == '-' || *word == '.')
        return false;
    size_t n = 0;
    for (const char *p = word; *p; p++, n++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
        if (!ok)
            return false;
    }
    return n <= BYNAME_NAME_MAX;
}

static size_t blanks(const char *s, size_t i, size_t n) {
    while (i < n && (s[i] == ' ' || s[i] == '\t'))
        i++;
    return i;
}

byname_kind_t byname_first_line(const char *head, size_t n, char *shown, size_t size) {
    if (shown && size)
        shown[0] = '\0';
    if (n < 2 || head[0] != '#' || head[1] != '!')
        return BYNAME_SH;
    size_t from = blanks(head, 2, n);
    const size_t len = sizeof(BYNAME_LUA_PATH) - 1;
    if (n - from >= len && !memcmp(head + from, BYNAME_LUA_PATH, len)) {
        size_t j = blanks(head, from + len, n);
        if (j < n && head[j] == '\r')
            j++;
        if (j < n && head[j] == '\n')
            return BYNAME_LUA;
        if (j == n && n < BYNAME_READ_MAX)      // the end of the file; a full read may go on
            return BYNAME_LUA;
    }
    if (shown && size) {
        size_t k = 0;
        for (size_t i = from; i < n && k < BYNAME_SHOW_MAX && k + 1 < size; i++, k++) {
            unsigned char c = (unsigned char)head[i];
            if (c == '\n' || c == '\r')
                break;
            shown[k] = c >= 0x20 && c < 0x7f ? (char)c : '?';
        }
        shown[k] = '\0';
    }
    return BYNAME_REFUSED;
}

// What the file at `path` is, by its first line: its kind, or BYNAME_REFUSED with the reason in
// `msg` (unreadable, another interpreter, words given to a shell script).
static byname_kind_t classify(const char *word, int nwords, const byname_card_t *card, void *ctx,
                              const char *path, char *msg, size_t msize) {
    char head[BYNAME_READ_MAX];
    const char *why = "can't be read";
    int n = card->head(ctx, path, head, sizeof(head), &why);
    if (n < 0) {
        snprintf(msg, msize, "%.32s: %s", word, why);
        return BYNAME_REFUSED;
    }
    char shown[BYNAME_SHOW_MAX + 1];
    byname_kind_t kind = byname_first_line(head, (size_t)n, shown, sizeof(shown));
    if (kind == BYNAME_REFUSED)
        snprintf(msg, msize, "%.32s: unknown interpreter '%s' (#!" BYNAME_LUA_PATH " runs Lua)",
                 word, shown);
    else if (kind == BYNAME_SH && nwords > 0) {
        snprintf(msg, msize, "%.32s: a shell script takes no words", word);
        kind = BYNAME_REFUSED;
    }
    return kind;
}

byname_kind_t byname_find(const char *word, const char *user, int nwords, const byname_card_t *card,
                          void *ctx, char *path, size_t psize, char *msg, size_t msize) {
    if (!word || !card || !path || !psize || !msg || !msize)
        return BYNAME_NOT;
    path[0] = msg[0] = '\0';
    if (strchr(word, '/')) {
        if (!card->resolve(ctx, word, path, psize)) {
            snprintf(msg, msize, "%.32s: path too long", word);
            return BYNAME_REFUSED;
        }
        if (!card->is_file(ctx, path)) {
            path[0] = '\0';
            return BYNAME_NOT;
        }
        return classify(word, nwords, card, ctx, path, msg, msize);
    }
    if (!byname_name_ok(word))
        return BYNAME_NOT;
    bool home = user && *user;                  // a user's own bin first; root's shell has none
    for (int i = home ? 0 : 1; i < 2; i++) {
        int n = i == 0
            ? snprintf(path, psize, BYNAME_HOME_DIR "/%s/" BYNAME_USER_BIN "/%s", user, word)
            : snprintf(path, psize, BYNAME_SYSTEM_DIR "/%s", word);
        if (n < 0 || (size_t)n >= psize || !card->is_file(ctx, path))
            continue;
        return classify(word, nwords, card, ctx, path, msg, msize);
    }
    path[0] = '\0';
    return BYNAME_NOT;
}

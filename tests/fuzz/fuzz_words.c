// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/words.c: a line typed at the shell (or pasted, or sent over SSH), split into words
// in place, then each command or stage segment joined as shell_execute() joins it; and the word
// Tab would complete at its end. Each plain word's wildcard marks, and the glob matcher on the
// words (src/shell/glob.c). A line of several parts, as the shell, cron and scripts take it apart, and
// that a line made from words is one command for them too. The last status in the place of $?.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "shell/glob.h"
#include "shell/words.h"

// Checked in every build (NDEBUG or not).
#define MUST(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

// The next part of `line` in a block of exactly its own size; NULL: none.
static char *next_part(const char *line, size_t *at) {
    const size_t size = strlen(line) + 1, was = *at;
    char *part = malloc(size);
    if (!words_next_part(line, at, part, size)) {
        MUST(*at == was);
        free(part);
        return NULL;
    }
    MUST(*at > was && *at < size && strlen(part) < size);
    return part;
}

// A line's parts, `a && b ; c`: each splits, and they are the same parts with ; between them.
static void check_parts(const char *text) {
    char *line = strdup(text);              // exactly as long as it is
    const size_t len = strlen(line);
    MUST(words_comment(line) <= len);
    for (size_t from = 0, end, next; from <= len; from = next) {
        const words_op_t op = words_part(line, from, &end, &next);
        MUST(from <= end && end <= next && next <= len);
        if (op == WORDS_LAST)
            break;
        MUST(end < next && (end >= words_comment(line) || words_many(line)));
    }
    char *alone = strndup(line, words_comment(line));   // the check is for a line without its comment
    const char *no = words_list_check(alone);
    free(alone);
    if (no) {
        free(line);
        return;
    }
    char *again = calloc(1, 4 * len + 1), *part;
    size_t used = 0, at = 0, parts = 0;
    while ((part = next_part(line, &at))) {
        words_t w;
        char *copy = strdup(part);
        words_trim(copy);
        MUST(!strcmp(copy, part) && !words_many(part));
        const char *why = words_split(copy, &w);
        MUST(!why || !strcmp(why, "too many words"));
        if (*part) {                        // empty: a line of spaces, or its comment
            if (parts++)
                used += (size_t)snprintf(again + used, 4 * len + 1 - used, " ; ");
            used += (size_t)snprintf(again + used, 4 * len + 1 - used, "%s", part);
        }
        free(copy);
        free(part);
    }
    MUST(!parts || !words_list_check(again));
    for (size_t a = 0, b = 0; parts; parts--) {
        char *one, *two = next_part(again, &b);
        while ((one = next_part(line, &a)) && !*one)
            free(one);
        MUST(one && two && !strcmp(one, two));
        free(one);
        free(two);
    }
    free(again);
    free(line);
}

// $?: in a block of exactly `size` bytes, against a scan of our own that puts two bytes no line has in its place.
static void check_status(const char *line, size_t limit, size_t room, unsigned status) {
    const size_t len = strlen(line), size = len + 1 + room;
    if (strpbrk(line, "\x01\x02") || strstr(line, "2>&$?"))     // (2>&1 then: the shell refuses its >& before that)
        return;
    char digits[8], *mark = strdup(line), quote = '\0';
    snprintf(digits, sizeof(digits), "%u", status);
    size_t found = 0;
    for (size_t i = 0; i < len && i < limit; i++) {
        const char c = line[i], d = line[i + 1];
        if (quote == '\'')
            quote = c == '\'' ? '\0' : quote;
        else if (c == '\\' && d && (!quote || d == '"' || d == '\\' || (d == '$' && line[i + 2] == '?')))
            i++;
        else if (c == '"')
            quote = quote ? '\0' : '"';
        else if (c == '\'' && !quote)
            quote = '\'';
        else if (c == '$' && d == '?') {
            memcpy(mark + i++, "\x01\x02", 2);
            found++;
        }
    }
    char *put = malloc(size);
    memcpy(put, line, len + 1);
    if (!words_put_status(put, limit, size, status)) {
        MUST(!strcmp(put, line) && room < found * 3);
    } else {
        MUST(strlen(put) < size && (found || !strcmp(put, line)));
        words_t a, b;                       // the same words, but for the number
        const char *no = words_split_any(put, &a), *no2 = words_split_any(mark, &b);
        MUST(no == no2);
        MUST(no || a.n == b.n);
        for (int i = 0; !no && i < a.n; i++) {
            MUST(a.kind[i] == b.kind[i] && !a.v[i] == !b.v[i]);
            const char *is = a.v[i];
            for (const char *p = b.v[i]; p && *p; p++) {
                const size_t n = *p == '\x01' ? strlen(digits) : 1;
                MUST(!strncmp(is, *p == '\x01' ? digits : p, n));
                is += n;
                p += *p == '\x01';
            }
            MUST(!is || !*is);
        }
    }
    free(put);
    free(mark);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char line[1024];
    if (size >= sizeof(line))
        size = sizeof(line) - 1;
    memcpy(line, data, size);
    line[size] = '\0';
    size_t len = strlen(line);              // the line stops at a NUL, as the shell's does
    // Tab's view (words_at()) of the line up to its end: the word is inside it, its text no
    // longer, and the words before it split without an error but "too many words".
    char text[1024], before[1024];
    word_at_t at;
    words_at(line, len, text, &at);
    check_parts(line);
    static const unsigned statuses[] = {0, 1, 2, 127};
    for (unsigned i = 0; i < 4; i++) {
        check_status(line, SIZE_MAX, size ? data[size - 1] % 64 : 0, statuses[i]);
        check_status(line, size ? data[0] : 0, i, statuses[i]);
    }
    MUST(at.start <= len && at.len <= len - at.start && text[at.len] == '\0');
    MUST(at.after <= WORD_AFTER_REDIRECT);
    MUST(at.quote == '\0' || at.quote == '\'' || at.quote == '"');
    memcpy(before, line, at.start);
    before[at.start] = '\0';
    words_t w;
    const char *why = words_split_any(before, &w);
    MUST(!why || !strcmp(why, "too many words"));
    if (at.start < len && !at.quote && !at.escape) {    // a whole word: as words_split() has it
        memcpy(before, line + at.start, len - at.start + 1);
        MUST(words_split_any(before, &w) == NULL && w.n == 1 && !strcmp(w.v[0], text));
        MUST(at.home == !!(w.kind[0] & WORD_HOME));
    }
    // The operators this shell doesn't have: none of a line in quotes, and the split asks first.
    const char *no = words_unsupported(line);
    char quoted[1024 + 2] = "'";
    size_t q = 1;
    for (size_t i = 0; i < len; i++)
        if (line[i] != '\'')
            quoted[q++] = line[i];
    quoted[q] = '\'';
    quoted[q + 1] = '\0';
    MUST(!words_unsupported(quoted));
    memcpy(before, line, len + 1);
    why = words_split(before, &w);
    MUST(!no || why == no);
    if (!no && !why)                        // so an operator character left over is text
        for (int i = 0; i < w.n; i++)
            MUST(!w.v[i] || !strpbrk(w.v[i], ";<&") || strpbrk(line, "'\"\\") ||
                 (i == w.n - 1 && !strcmp(w.v[i], "&")));
    if (words_split_any(line, &w))
        return 0;
    MUST(w.n >= 0 && w.n <= SHELL_WORDS_MAX && w.cap == SHELL_WORDS_MAX);
    MUST(w.v == w.own_v && w.kind == w.own_kind);
    MUST(w.v[w.n] == NULL);
    const char *prev_end = line;            // the words lie in order, without overlapping
    size_t out = 0;
    for (int i = 0; i < w.n; i++) {
        if (word_kind(&w, i) != WORD_PLAIN) {
            MUST(w.kind[i] <= WORD_ERR_OUT);        // operators carry no marks
            MUST(w.v[i] == NULL);
            continue;
        }
        MUST(w.v[i] != NULL);
        MUST(!(w.kind[i] & ~(WORD_KIND_MASK | WORD_GLOB | WORD_GLOB_QUOTED | WORD_HOME)));
        // The home's mark: the text still starts with its ~, alone or before a /.
        MUST(!(w.kind[i] & WORD_HOME) ||
             (w.v[i][0] == '~' && (!w.v[i][1] || w.v[i][1] == '/')));
        // A mark is set only when the word holds a wildcard, and a wildcard always sets one.
        MUST(glob_has_wildcard(w.v[i]) == !!(w.kind[i] & (WORD_GLOB | WORD_GLOB_QUOTED)));
        MUST(w.v[i] >= prev_end && w.v[i] <= line + len);
        const char *nul = memchr(w.v[i], '\0', (size_t)(line + len + 1 - w.v[i]));
        MUST(nul != NULL);                // NUL-terminated inside the buffer
        prev_end = nul + 1;
        out += (size_t)(nul - w.v[i]) + 1;
    }
    MUST(out <= len + 1);                 // the output is never longer than the input
    // The words back into a line: it splits, by the shell's own rules, into the same words, and each
    // that is a pattern or starts with the home still does, unless it had a quoted wildcard too.
    static char again[4 * sizeof(line)];
    size_t used = 0;
    int plain = 0;
    for (int i = 0; i < w.n; i++)
        if (w.v[i]) {
            MUST(words_unsplit(again, sizeof(again), &used, w.v[i], w.kind[i]));
            plain++;
        }
    if (plain) {
        words_t r;
        MUST(strlen(again) == used);
        MUST(!words_list_check(again) && !words_many(again) && words_comment(again) == used);
        MUST(words_split(again, &r) == NULL && r.n == plain);
        for (int i = 0, k = 0; i < w.n; i++) {
            if (!w.v[i])
                continue;
            MUST(!strcmp(w.v[i], r.v[k]));
            MUST((r.kind[k] & WORD_HOME) == (w.kind[i] & WORD_HOME));
            MUST(!(r.kind[k] & WORD_GLOB) == !((w.kind[i] & WORD_GLOB) && !(w.kind[i] & WORD_GLOB_QUOTED)));
            k++;
        }
    }
    // The matcher on the words: any pattern against any name ends (no recursion, so nothing for
    // a long pattern to exhaust). A word without wildcards matches itself and, unless it's a
    // dot name, `*` matches it; ordering is a total order.
    for (int i = 0; i + 1 < w.n; i++) {
        const char *a = w.v[i], *b = w.v[i + 1];
        if (!a || !b)
            continue;
        (void)glob_match(a, b);
        if (!glob_has_wildcard(a))
            MUST(glob_match(a, a));
        MUST(glob_match("*", a) == (a[0] != '.'));
        int ab = glob_compare(a, b), ba = glob_compare(b, a);
        MUST((ab < 0) == (ba > 0) && (ab == 0) == (strcmp(a, b) == 0));
    }
    // Join each segment, as shell_execute() does for its command.
    for (int i = 0; i < w.n;) {
        int n = 0;
        while (i + n < w.n && w.v[i + n])
            n++;
        if (n) {
            size_t want = 0;
            for (int j = 1; j < n; j++)
                want += strlen(w.v[i + j]) + (j > 1);
            char *joined = words_join(n, &w.v[i]);
            MUST(want ? joined && strlen(joined) == want : !joined);
        }
        i += n ? n : 1;
    }
    return 0;
}

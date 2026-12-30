// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/words.c: a line typed at the shell (or pasted, or sent over SSH), split into words
// in place, then each command or stage segment joined as shell_execute() joins it; and the word
// Tab would complete at its end. Each plain word's wildcard marks, and the glob matcher on the
// words (src/shell/glob.c).

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "shell/glob.h"
#include "shell/words.h"

// Checked in every build (NDEBUG or not).
#define MUST(x) do { if (!(x)) abort(); } while (0)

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
            MUST(w.kind[i] == WORD_PIPE || w.kind[i] == WORD_REDIRECT ||
                   w.kind[i] == WORD_APPEND);       // operators carry no marks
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

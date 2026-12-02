// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/fileform.c (#715): `head [<n>] <file>`, `grep ... <text> <file>` and
// `wc <file>` become `cat <file> | <filter>`, with the stages typed after them kept.

#include <stdio.h>
#include <string.h>

#include "shell/fileform.h"
#include "shell/words.h"
#include "test.h"

static char line[512];
static words_t w;
static int n_cmd;

// Split `in`, count the command's words, rewrite; the result as text ("|" for a pipe, ">" for
// a redirect), and whether it was rewritten.
static const char *rewrite(const char *in, bool *done) {
    snprintf(line, sizeof(line), "%s", in);
    CHECK(words_split(line, &w) == NULL);
    n_cmd = 0;
    while (n_cmd < w.n && w.v[n_cmd])
        n_cmd++;
    *done = fileform_rewrite(&w, &n_cmd);
    static char text[512];
    text[0] = '\0';
    for (int i = 0; i < w.n; i++) {
        if (i)
            strcat(text, " ");
        strcat(text, w.v[i] ? w.v[i] : w.kind[i] == WORD_PIPE ? "|" : ">");
    }
    CHECK(w.v[w.n] == NULL);
    return text;
}

#define CHECK_REWRITE(in, out, n) do {                                                      \
        bool done_;                                                                         \
        const char *got_ = rewrite(in, &done_);                                             \
        CHECK(done_);                                                                       \
        CHECK(!strcmp(got_, out));                                                          \
        if (strcmp(got_, out))                                                              \
            fprintf(stderr, "  got: \"%s\"\n  wanted: \"%s\"\n", got_, out);                 \
        CHECK(n_cmd == (n));                                                                 \
    } while (0)

#define CHECK_KEPT(in) do {                                                                 \
        bool done_;                                                                         \
        const char *got_ = rewrite(in, &done_);                                             \
        CHECK(!done_);                                                                      \
        (void)got_;                                                                         \
    } while (0)

TEST(the_three_filters) {
    CHECK_REWRITE("head /a.txt", "cat /a.txt | head", 2);
    CHECK_REWRITE("head 5 /a.txt", "cat /a.txt | head 5", 2);
    CHECK_REWRITE("wc /a.txt", "cat /a.txt | wc", 2);
    CHECK_REWRITE("grep wifi /a.txt", "cat /a.txt | grep wifi", 2);
    CHECK_REWRITE("grep -v -i wifi /a.txt", "cat /a.txt | grep -v -i wifi", 2);
    CHECK_REWRITE("grep -vn 'no route' /a.txt", "cat /a.txt | grep -vn no route", 2);
}

TEST(stages_after_are_kept) {
    CHECK_REWRITE("grep x /a | head 3", "cat /a | grep x | head 3", 2);
    CHECK_REWRITE("head 5 /a > /b", "cat /a | head 5 > /b", 2);
    CHECK_REWRITE("wc '/my file' | tee /c", "cat /my file | wc | tee /c", 2);
    // The rewritten line's segments are argv slices: the filter's ends at the next operator.
    bool done;
    rewrite("grep -i x /a | wc", &done);
    CHECK(w.v[3] && !strcmp(w.v[3], "grep") && w.v[6] == NULL && w.kind[6] == WORD_PIPE);
}

TEST(no_file_no_rewrite) {
    CHECK_KEPT("head");
    CHECK_KEPT("head 5");                           // a count, not a file named 5
    CHECK_KEPT("wc");
    CHECK_KEPT("grep x");
    CHECK_KEPT("grep -v x");
    CHECK_KEPT("tail /a.txt");                      // tail is a command of its own
    CHECK_KEPT("cat /a.txt | head 5");
    CHECK_KEPT("ls / | wc");
}

TEST(no_room_no_rewrite) {
    // 31 words: two more don't fit in SHELL_WORDS_MAX (32).
    char in[256] = "grep x /a";
    for (int i = 0; i < 14; i++)
        strcat(in, " | wc");
    bool done;
    rewrite(in, &done);
    CHECK(w.n == 31 && !done);
}

TEST_MAIN(
    RUN(the_three_filters);
    RUN(stages_after_are_kept);
    RUN(no_file_no_rewrite);
    RUN(no_room_no_rewrite);
)

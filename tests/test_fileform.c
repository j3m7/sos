// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/fileform.c (#715, #986): `head [<n>] <file>...`, `grep ... <text>
// <file>...` and `wc <file>...` become `cat-files <filter> <file>... | <filter>`, with the stages
// typed after them kept.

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

#define CAT FILEFORM_CAT " "

TEST(the_three_filters) {
    CHECK_REWRITE("head /a.txt", CAT "head /a.txt | head", 3);
    CHECK_REWRITE("head 5 /a.txt", CAT "head /a.txt | head 5", 3);
    CHECK_REWRITE("wc /a.txt", CAT "wc /a.txt | wc", 3);
    CHECK_REWRITE("grep wifi /a.txt", CAT "grep /a.txt | grep wifi", 3);
    CHECK_REWRITE("grep wifi /a.txt -v", CAT "grep /a.txt | grep -v wifi", 3);
    CHECK_REWRITE("grep -- -v /a.txt", CAT "grep /a.txt | grep -- -v", 3);
    CHECK_REWRITE("grep -v -i wifi /a.txt", CAT "grep /a.txt | grep -v -i wifi", 3);
    CHECK_REWRITE("grep -vn 'no route' /a.txt", CAT "grep /a.txt | grep -vn no route", 3);
}

// Options before or after the files, each value with its option; what the shell can't know, the filter
// refuses before anything runs.
TEST(options_of_head_and_wc) {
    CHECK_REWRITE("head -n 5 /a", CAT "head /a | head -n 5", 3);
    CHECK_REWRITE("head -5 /a /b", CAT "head /a /b | head -5", 4);
    CHECK_REWRITE("head -c 5 /a", CAT "head /a | head -c 5", 3);
    CHECK_REWRITE("head /a -n 5 /b", CAT "head /a /b | head -n 5", 4);
    CHECK_REWRITE("head -n 5 6 /a", CAT "head 6 /a | head -n 5", 4);    // a file named 6
    CHECK_REWRITE("head -- 5 /a", CAT "head 5 /a | head --", 4);
    CHECK_REWRITE("head -x /a", CAT "head /a | head -x", 3);
    CHECK_REWRITE("wc /a -l", CAT "wc /a | wc -l", 3);
    CHECK_REWRITE("wc -lw -c -- -a | tee /c", CAT "wc -a | wc -lw -c -- | tee /c", 3);
    CHECK_KEPT("head -n 5");
    CHECK_KEPT("wc -l");
    bool done;
    rewrite("wc a* -l b?", &done);
    CHECK((w.kind[2] & WORD_GLOB) && (w.kind[3] & WORD_GLOB) && !(w.kind[6] & WORD_GLOB));
}

// #986: several files, all handed to cat-files, the filter's own words after the pipe.
TEST(several_files) {
    CHECK_REWRITE("head /a /b", CAT "head /a /b | head", 4);
    CHECK_REWRITE("head 5 /a /b /c", CAT "head /a /b /c | head 5", 5);
    CHECK_REWRITE("head 5 6", CAT "head 6 | head 5", 3);       // a count, then a file named 6
    CHECK_REWRITE("wc /a /b", CAT "wc /a /b | wc", 4);
    CHECK_REWRITE("grep -n x /a /b", CAT "grep /a /b | grep -n x", 4);
    CHECK_REWRITE("grep -v -i 'no route' a b c | head 2",
                  CAT "grep a b c | grep -v -i no route | head 2", 5);
}

TEST(stages_after_are_kept) {
    CHECK_REWRITE("grep x /a | head 3", CAT "grep /a | grep x | head 3", 3);
    CHECK_REWRITE("head 5 /a > /b", CAT "head /a | head 5 > /b", 3);
    CHECK_REWRITE("wc '/my file' | tee /c", CAT "wc /my file | wc | tee /c", 3);
    // The rewritten line's segments are argv slices: cat-files's ends at the pipe, the filter's
    // at the next operator.
    bool done;
    rewrite("grep -i x /a /b | wc", &done);
    CHECK(w.v[4] == NULL && w.kind[4] == WORD_PIPE);
    CHECK(w.v[5] && !strcmp(w.v[5], "grep") && w.v[8] == NULL && w.kind[8] == WORD_PIPE);
    CHECK(!strcmp(w.v[9], "wc") && w.v[10] == NULL && w.n == 10);
}

// The words keep their kinds: a pattern's WORD_GLOB mark moves with its word (globbing.md §5).
TEST(marks_move_with_their_words) {
    bool done;
    rewrite("grep x a* b?", &done);
    CHECK(done);
    CHECK(!strcmp(w.v[2], "a*") && (w.kind[2] & WORD_GLOB));
    CHECK(!strcmp(w.v[3], "b?") && (w.kind[3] & WORD_GLOB));
    CHECK(word_kind(&w, 0) == WORD_PLAIN && !(w.kind[0] & WORD_GLOB));
    CHECK(!strcmp(w.v[6], "x") && !(w.kind[6] & WORD_GLOB));
}

TEST(no_file_no_rewrite) {
    CHECK_KEPT("head");
    CHECK_KEPT("head 5");                           // a count, not a file named 5
    CHECK_KEPT("wc");
    CHECK_KEPT("grep x");
    CHECK_KEPT("grep -v x");
    CHECK_KEPT("grep -v");
    CHECK_KEPT("tail /a.txt");                      // tail is a command of its own
    CHECK_KEPT("cat /a.txt | head 5");
    CHECK_KEPT("ls / | wc");
}

// The files a filter reached as a command has: >0 says its line had no room for the rewrite
// (shell.c then says "too many words", not the usage).
static int files_of(const char *in) {
    snprintf(line, sizeof(line), "%s", in);
    CHECK(words_split(line, &w) == NULL);
    return fileform_files(w.n, w.v);
}

TEST(files_counted_for_the_no_room_message) {
    CHECK(files_of("grep -v x /a /b") == 2);
    CHECK(files_of("head 5 /a") == 1);
    CHECK(files_of("wc /a /b /c") == 3);
    CHECK(files_of("head 5") == 0);
    CHECK(files_of("grep x") == 0);
    CHECK(files_of("tail /a") == 0);
}

// #970: the word the expander leaves alone.
static int text_of(const char *in) {
    snprintf(line, sizeof(line), "%s", in);
    CHECK(words_split(line, &w) == NULL);
    return fileform_grep_text(w.n, w.v);
}

TEST(grep_text_word_found) {
    CHECK(text_of("grep a* *.log") == 1);
    CHECK(text_of("grep -v -in a* *.log") == 3);
    CHECK(text_of("grep -vx a") == 2);      // an option it doesn't have is said by the filter
    CHECK(text_of("grep -- -v a") == 2);
    CHECK(text_of("grep a -v b") == 1);
    CHECK(text_of("grep -n") == 2);         // none
}

TEST(no_room_no_rewrite) {
    // 30 words: three more don't fit in SHELL_WORDS_MAX (32).
    char in[256] = "grep x /a /b";
    for (int i = 0; i < 13; i++)
        strcat(in, " | wc");
    bool done;
    rewrite(in, &done);
    CHECK(w.n == 30 && !done);
    // 29 words: they do.
    snprintf(in, sizeof(in), "grep x /a");
    for (int i = 0; i < 13; i++)
        strcat(in, " | wc");
    rewrite(in, &done);
    CHECK(w.n == 32 && done);
}

TEST_MAIN(
    RUN(the_three_filters);
    RUN(options_of_head_and_wc);
    RUN(several_files);
    RUN(stages_after_are_kept);
    RUN(marks_move_with_their_words);
    RUN(no_file_no_rewrite);
    RUN(files_counted_for_the_no_room_message);
    RUN(no_room_no_rewrite);
    RUN(grep_text_word_found);
)

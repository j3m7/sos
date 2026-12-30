// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/options.c: a command's options read as GNU's getopt() reads them.

#include <stdio.h>
#include <string.h>

#include "shell/options.h"
#include "test.h"

#define CHECK_STR(got_, want_) do { \
    const char *g_ = (got_), *w_ = (want_); \
    if (strcmp(g_, w_)) \
        printf("got '%s', want '%s'\n", g_, w_); \
    CHECK(!strcmp(g_, w_)); \
} while (0)

static char got[300], buf[300];
static char *v[40];
static int n;

static void split(const char *in) {
    snprintf(buf, sizeof(buf), "%s", in);
    n = 0;
    for (char *w = strtok(buf, " "); w; w = strtok(NULL, " "))
        v[n++] = w;
    v[n] = NULL;
}

// "l n=5 | a b": the options, then the other words; "! <why>" where it stopped.
static const char *read_all(const char *in, const char *known) {
    split(in);
    options_t o;
    options_begin(&o, n, v, known);
    got[0] = '\0';
    size_t len = 0;
    for (int c; (c = options_next(&o)) != OPTIONS_END;) {
        if (c == OPTIONS_BAD) {
            snprintf(got + len, sizeof(got) - len, "! %s", o.why);
            return got;
        }
        len += (size_t)snprintf(got + len, sizeof(got) - len, o.value ? "%c=%s " : "%c ", c, o.value);
    }
    len += (size_t)snprintf(got + len, sizeof(got) - len, "|");
    for (int i = o.at; i < n; i++)
        len += (size_t)snprintf(got + len, sizeof(got) - len, " %s", v[i]);
    return got;
}

TEST(letters_joined_and_apart) {
    CHECK_STR(read_all("ls", "la"), "|");
    CHECK_STR(read_all("ls -la d", "la"), "l a | d");
    CHECK_STR(read_all("ls -l -a d e", "la"), "l a | d e");
    CHECK_STR(read_all("ls - d", "la"), "| - d");
}

TEST(options_after_the_other_words) {
    CHECK_STR(read_all("ls d -l e -a", "la"), "l a | d e");
    CHECK_STR(read_all("head f -n 5 g", "#n:"), "n=5 | f g");
    CHECK_STR(read_all("ls d -- -l e", "la"), "| d -l e");
    CHECK_STR(read_all("rm -- -p", "rf"), "| -p");
    CHECK_STR(read_all("rm a -r -- -p -- b", "rf"), "r | a -p -- b");
}

TEST(values) {
    CHECK_STR(read_all("head -n5 f", "#n:"), "n=5 | f");
    CHECK_STR(read_all("head -n 5 f", "#n:"), "n=5 | f");
    CHECK_STR(read_all("head -n -5 f", "#n:"), "n=-5 | f");     // the value, whatever it is
    CHECK_STR(read_all("x -an -- f", "an:"), "a n=-- | f");
    CHECK_STR(read_all("head f -n", "#n:"), "! -n: a value is missing");
}

TEST(a_number_is_an_option) {
    CHECK_STR(read_all("head -12 f", "#n:"), "#=12 | f");
    CHECK_STR(read_all("tail -5f f", "#n:f"), "#=5f f | f");
    CHECK_STR(read_all("tail -f5 f", "#n:f"), "f #=5 | f");
    CHECK_STR(read_all("ls -5", "la"), "! -5: unknown option");
}

TEST(unknown_is_refused) {
    CHECK_STR(read_all("cat -n f", ""), "! -n: unknown option");
    CHECK_STR(read_all("cat f -n", ""), "! -n: unknown option");
    CHECK_STR(read_all("rm -rx f", "rf"), "r ! -x: unknown option");
    CHECK_STR(read_all("ls --all", "la"), "! --all: unknown option");
    CHECK_STR(read_all("ls -:", "n:"), "! -:: unknown option");
    CHECK_STR(read_all("ls -#", "#n:"), "! -#: unknown option");
    CHECK_STR(read_all("ls -\xc3\xa9", "la"), "! -\xc3\xa9: unknown option");
    CHECK_STR(read_all("ls -\x1b", "la"), "! -\x1b: unknown option");
}

static bool count(const char *in, unsigned long least, unsigned long *c) {
    split(in);
    options_t o;
    options_begin(&o, n, v, "#n:f");
    CHECK(options_next(&o) > 0);
    bool ok = options_count(&o, least, c);
    snprintf(got, sizeof(got), "%s", ok ? "" : o.why);
    return ok;
}

TEST(counts) {
    unsigned long c = 7;
    CHECK(count("head -n 5", 0, &c) && c == 5);
    CHECK(count("head -999999", 0, &c) && c == 999999);
    CHECK(count("tail -5f", 0, &c) && c == 5);
    CHECK(count("head -n 0", 0, &c) && c == 0);
    CHECK(count("head -n 0000000012", 0, &c) && c == 12);
    CHECK(!count("ping -n 0", 1, &c));
    CHECK_STR(got, "0: not a number from 1 to 999999");
    c = 7;
    static const char *const bad[] = {"head -n 1000000", "head -n -5", "head -n +5", "head -n 5x",
                                      "head -n x", "head -n 99999999999999999999", "head -1000000"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!count(bad[i], 0, &c) && c == 7);
}

TEST(kinds_move_with_their_words) {
    split("head a b -n 5 c -- -d");
    unsigned char kind[] = {0, 1, 2, 3, 4, 5, 6, 7};
    options_sort(n, v, kind, "#n:");
    static const char *const want[] = {"head", "-n", "5", "--", "a", "b", "c", "-d"};
    static const unsigned char kinds[] = {0, 3, 4, 6, 1, 2, 5, 7};
    for (int i = 0; i < n; i++)
        CHECK(!strcmp(v[i], want[i]) && kind[i] == kinds[i]);
}

static const char *echo(const char *in) {
    split(in);
    bool newline;
    int at = options_echo(n, v, &newline);
    if (at < 0)
        return "refused";
    int len = snprintf(got, sizeof(got), "%s", newline ? "line" : "text");
    for (int i = at; i < n; i++)
        len += snprintf(got + len, sizeof(got) - (size_t)len, " %s", v[i]);
    return got;
}

// What bash's echo prints for each.
TEST(echo_has_its_own_rule) {
    CHECK_STR(echo("echo"), "line");
    CHECK_STR(echo("echo a -n"), "line a -n");
    CHECK_STR(echo("echo -n a"), "text a");
    CHECK_STR(echo("echo -nE b"), "text b");
    CHECK_STR(echo("echo -E -n b"), "text b");
    CHECK_STR(echo("echo -x c"), "line -x c");
    CHECK_STR(echo("echo -n -x d"), "text -x d");
    CHECK_STR(echo("echo - e"), "line - e");
    CHECK_STR(echo("echo -- f"), "line -- f");
    CHECK_STR(echo("echo -e a"), "refused");
    CHECK_STR(echo("echo -n -ne a"), "refused");
}

TEST_MAIN(
    RUN(letters_joined_and_apart);
    RUN(options_after_the_other_words);
    RUN(values);
    RUN(a_number_is_an_option);
    RUN(unknown_is_refused);
    RUN(counts);
    RUN(kinds_move_with_their_words);
    RUN(echo_has_its_own_rule);
)

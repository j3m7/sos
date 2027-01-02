// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/tabfile.c: the line of a program's file for the words typed, and what it offers.

#include <stdio.h>
#include <string.h>

#include "shell/tabfile.h"
#include "test.h"

// The offers for the words typed, one behind the other: "add! {file} {/a/|.txt}"; "none" without a line.
static const char *offers_of(const char *text, size_t len, const char *typed) {
    static char out[4096];
    char buf[256], *words[32];
    int n = 0;
    snprintf(buf, sizeof(buf), "%s", typed);
    for (char *w = strtok(buf, " "); w; w = strtok(NULL, " "))
        words[n++] = w;
    tabfile_line_t line;
    if (!tabfile_find(text, len, words, n, &line))
        return "none";
    tabfile_offer_t o;
    size_t at = 0;
    out[0] = '\0';
    while (tabfile_next(&line, 1000, &o)) {
        const char *gap = at ? " " : "";
        at += (size_t)(o.kind == TABFILE_FILES ? snprintf(out + at, sizeof(out) - at, "%s{file}", gap)
                     : o.kind == TABFILE_NAMES ? snprintf(out + at, sizeof(out) - at, "%s{%s|%s}", gap, o.text, o.ending)
                     : snprintf(out + at, sizeof(out) - at, "%s%s%s%s", gap, o.text, o.root ? "!" : "", o.nospace ? "+" : ""));
    }
    return out;
}

static const char *offers(const char *text, const char *typed) { return offers_of(text, strlen(text), typed); }

static void is(int line, const char *text, const char *typed, const char *want) {
    const char *got = offers(text, typed);
    if (strcmp(got, want))
        fprintf(stderr, "line %d, '%s': '%s', not '%s'\n", line, typed, got, want);
    CHECK(!strcmp(got, want));
}
#define IS(text, typed, want) is(__LINE__, text, typed, want)

static const char PKG[] = "# pkg\n: install list key\ninstall: -f --unsigned {file}\nkey: add! remove! new\nkey add: {file}\n";

TEST(the_line_with_the_most_of_the_words_typed) {
    IS(PKG, "", "install list key");
    IS(PKG, "key", "add! remove! new");
    IS(PKG, "key add", "{file}");
    IS(PKG, "install", "-f --unsigned {file}");
    IS("a: one\na: two\n", "a", "one");                 // of two alike the first
    IS("a b: two\na: one\n", "a b", "two");             // whatever their order
}

TEST(options_do_not_count) {
    IS(PKG, "install -f", "-f --unsigned {file}");
    IS(PKG, "-x key --y add -z", "{file}");
    IS("a -f: x\n", "a", "x");                           // nor in the file
}

TEST(more_words_than_the_line_has_leave_file_names_only) {
    IS(PKG, "install a.tgz", "{file}");
    IS(PKG, "key add k", "{file}");
    IS(PKG, "list", "");
    IS(PKG, "key remove", "");
    IS(PKG, "nosuch", "");
}

TEST(without_a_line_nothing_is_said) {
    IS("", "", "none");
    IS("key: add\n", "", "none");
    IS("key: add\n", "keys", "none");
    IS("key: add\n", "ke", "none");
    IS("no colon\n#: comment\n", "", "none");
}

TEST(spaces_and_line_ends) {
    IS("\t key   add :\t{file}  x \r\n\r\n", "key add", "{file} x");
    IS(": last", "", "last");
    IS(":", "", "");
    IS("get: https://+\n", "get", "https://+");         // the first colon ends the words
}

TEST(folders) {
    IS(": {/sys/man/*.txt} {/var/mail/%uid/_accounts/*}", "", "{/sys/man/|.txt} {/var/mail/1000/_accounts/|}");
    IS(": {/*}", "", "{/|}");
    IS(": {/%uid%uid/%ui/*}", "", "{/10001000/%ui/|}");
    IS(": {} {*} {a/*} {/a} {/a*} {/a/*/b} {/a/**} {/a/* {new} {file {dir} x", "", "x");
}

TEST(what_cannot_be_read_is_passed_over) {
    IS(": a\x1b[2J b \xc3\xa9 ~/x ! + !+ c+! d", "", "b c!+ d");
    char text[400] = ": ";
    memset(text + 2, 'w', TABFILE_WORD_MAX + 1);
    strcat(text, " x");
    IS(text, "", "x");
    snprintf(text, sizeof(text), ": {/%0*d/*} {/%0*d/*}", TABFILE_DIR_MAX - 1, 0, TABFILE_DIR_MAX - 2, 0);
    char want[400];
    snprintf(want, sizeof(want), "{/%0*d/|}", TABFILE_DIR_MAX - 2, 0);
    IS(text, "", want);
    CHECK(!strcmp(offers_of(": a\0b c", 7, ""), "c"));
}

TEST(the_file_beside_the_program) {
    static const struct { const char *from, *to; } t[] = {
        {"/var/bin/man", "/var/tab/man"}, {"/home/al/bin/x", "/home/al/tab/x"}, {"/var/sbin/x", NULL},
        {"/var/apps/x", NULL}, {"bin/x", NULL}, {"/x", NULL}, {"x", NULL}, {"/bin/x", "/tab/x"}};
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char p[64];
        strcpy(p, t[i].from);
        CHECK_EQ(tabfile_path(p), t[i].to != NULL);
        CHECK(!strcmp(p, t[i].to ? t[i].to : t[i].from));
    }
}

// The files that our packages bring, as the shell reads them.
static const char *real(const char *file, const char *typed) {
    static char text[TABFILE_MAX + 1];
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", APPS, file);
    FILE *f = fopen(path, "rb");
    const size_t n = f ? fread(text, 1, sizeof(text), f) : 0;
    if (f)
        fclose(f);
    CHECK(n > 0 && n <= TABFILE_MAX);
    return offers_of(text, n, typed);
}
#define REAL(file, typed, want) CHECK(!strcmp(real(file, typed), want))

TEST(the_files_of_our_packages) {
    REAL("mail/tab/mail", "", "read add check accounts remove sync drafts send");
    static const char *const verbs[] = {"read", "check", "remove", "sync", "drafts", "send"};
    for (size_t i = 0; i < sizeof(verbs) / sizeof(verbs[0]); i++)
        REAL("mail/tab/mail", verbs[i], "{/var/mail/1000/_accounts/|}");
    REAL("mail/tab/mail", "add", "");
    REAL("mail/tab/mail", "sync me", "");
    REAL("irc/tab/irc", "", "setup show forget");
    REAL("irc/tab/irc", "show", "");
    REAL("http/tab/http", "", "get head post");
    REAL("http/tab/http", "get", "https://+");
    REAL("http/tab/http", "post", "https://+");
    REAL("base/tab/man", "", "{/sys/man/|.txt} {/var/man/|.txt}");
    REAL("base/tab/man", "wifi", "");
    REAL("base/tab/pkg", "", "install update available remove list info key pack build");
    REAL("base/tab/pkg", "install -f", "-f --unsigned {file}");
    REAL("base/tab/pkg", "install a.tgz", "{file}");
    REAL("base/tab/pkg", "key", "add! remove! new");
    REAL("base/tab/pkg", "key add", "{file}");
    REAL("base/tab/pkg", "pack -s", "-f -s {file}");
    REAL("base/tab/pkg", "list", "");
    REAL("base/tab/pkg", "remove", "");     // not -f: as the only match, Tab would type it
}

TEST_MAIN(
    RUN(the_files_of_our_packages);
    RUN(the_line_with_the_most_of_the_words_typed);
    RUN(options_do_not_count);
    RUN(more_words_than_the_line_has_leave_file_names_only);
    RUN(without_a_line_nothing_is_said);
    RUN(spaces_and_line_ends);
    RUN(folders);
    RUN(what_cannot_be_read_is_passed_over);
    RUN(the_file_beside_the_program);
)

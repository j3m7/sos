// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/glob.c: one pattern component against one name, and the order of
// matches (docs/design/globbing.md §3.2, §3.3).

#include <stdbool.h>

#include "shell/glob.h"
#include "test.h"

static bool match(const char *pattern, const char *name) {
    return glob_match(pattern, name);
}

TEST(star_and_question) {
    static const struct {
        const char *pattern, *name;
        bool want;
    } cases[] = {
        {"*", "a", true},
        {"*", "abc", true},
        {"*.log", "boot.log", true},
        {"*.log", "boot.log.1", false},
        {"*.log*", "boot.log.1", true},
        {"boot*", "boot", true},             // * takes nothing
        {"*boot*", "reboot.txt", true},
        {"a*b*c", "abc", true},
        {"a*b*c", "aXbYc", true},
        {"a*b*c", "acb", false},
        {"a*b", "abab", true},               // backtracks past the first b
        {"a*ab", "aaab", true},
        {"*a*a*a*a*b", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaac", false},
        {"?", "a", true},
        {"?", "", false},
        {"?", "ab", false},
        {"??.txt", "ab.txt", true},
        {"??.txt", "a.txt", false},
        {"a?c", "abc", true},
        {"**", "x", true},
        {"*?", "", false},
        {"*?", "x", true},
        {"", "", true},
        {"", "a", false},
        {"abc", "abc", true},
        {"abc", "abd", false},
        {"abc", "ab", false},
        {"ab", "abc", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        bool got = match(cases[i].pattern, cases[i].name);
        if (got != cases[i].want)
            printf("  %s vs %s: %d\n", cases[i].pattern, cases[i].name, got);
        CHECK(got == cases[i].want);
    }
}

// A name is its bytes on the card (ext4): case counts, as it does when a name is opened.
TEST(case_counts) {
    CHECK(match("README", "README"));
    CHECK(!match("README", "readme"));
    CHECK(!match("*.LOG", "boot.log"));
    CHECK(match("*.log", "boot.log"));
    CHECK(match("B?OT.*", "BOOT.txt"));
    CHECK(!match("b?OT.*", "BOOT.txt"));
    CHECK(!match("caf\xc3\xa9*", "CAF\xc3\x89.txt"));          // café* against CAFÉ.txt
    CHECK(match("caf\xc3\xa9*", "caf\xc3\xa9.txt"));
    CHECK(!match("cafe*", "caf\xc3\xa9.txt"));                   // é isn't e
}

TEST(question_is_one_code_point) {
    CHECK(match("caf?", "caf\xc3\xa9"));                         // é: two bytes, one character
    CHECK(!match("caf??", "caf\xc3\xa9"));
    CHECK(match("?", "\xe2\x82\xac"));                           // €: three bytes
    CHECK(match("?", "\xf0\x9f\x98\x80"));                       // an emoji: four bytes
    CHECK(match("?x", "\xf0\x9f\x98\x80x"));
    // A byte that isn't valid UTF-8 is one character of its own, and matches only itself.
    CHECK(match("?", "\xff"));
    CHECK(match("??", "\xc3x"));                                 // a lead byte without its tail
    CHECK(match("a\xff", "a\xff"));
    CHECK(!match("a\xfe", "a\xff"));
    CHECK(match("??", "\xe0\x80"));                              // overlong: two raw bytes
    CHECK(match("???", "\xed\xa0\x80"));                         // a surrogate: three raw bytes
}

TEST(dot_names) {
    CHECK(!match("*", ".profile"));
    CHECK(!match("?profile", ".profile"));
    CHECK(match(".*", ".profile"));
    CHECK(match(".p*", ".profile"));
    CHECK(match("*", "a.b"));                                    // a dot later is just a dot
    CHECK(!match("*", "."));
    CHECK(!match("*", ".."));
}

TEST(wildcard_test) {
    CHECK(glob_has_wildcard("*.log"));
    CHECK(glob_has_wildcard("a?"));
    CHECK(!glob_has_wildcard("plain.txt"));
    CHECK(!glob_has_wildcard(""));
}

static int sign(int x) {
    return x < 0 ? -1 : x > 0;
}

TEST(order_of_matches) {
    CHECK(sign(glob_compare("a", "b")) == -1);
    CHECK(sign(glob_compare("B", "a")) == -1);                   // by code point: B before a
    CHECK(sign(glob_compare("a", "ab")) == -1);                  // the shorter first
    CHECK(sign(glob_compare("ab", "a")) == 1);
    CHECK(glob_compare("same", "same") == 0);
    CHECK(sign(glob_compare("A.txt", "a.txt")) == -1);
    CHECK(sign(glob_compare("a.txt", "A.txt")) == 1);
    CHECK(sign(glob_compare("\xc3\xa9", "z")) == 1);             // é (U+00E9) after z
    CHECK(sign(glob_compare("\xff", "\xf4\x8f\xbf\xbf")) == 1);   // a stray byte after U+10FFFF
    CHECK(sign(glob_compare("\xfe", "\xff")) == -1);              // stray bytes by their value
    CHECK(sign(glob_compare("-r", "a")) == -1);                  // names with - sort first
}

TEST_MAIN(
    RUN(star_and_question);
    RUN(case_counts);
    RUN(question_is_one_code_point);
    RUN(dot_names);
    RUN(wildcard_test);
    RUN(order_of_matches);
)

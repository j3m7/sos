// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/partname.h: a writer's temporary name, "<path>.part", with a last component too long
// for it (FatFs: 255 UTF-16 units) cut to 250 units on a character boundary.

#include <stdio.h>
#include <string.h>

#include "files/partname.h"
#include "test.h"

static char out[2048];

// `n` copies of the UTF-8 character `c` after `pre`, into buf.
static char *rep(char *buf, const char *pre, const char *c, int n) {
    strcpy(buf, pre);
    for (int i = 0; i < n; i++)
        strcat(buf, c);
    return buf;
}

static bool is(const char *path, const char *want) {
    bool ok = part_name(out, sizeof(out), path) && !strcmp(out, want);
    if (!ok)
        fprintf(stderr, "  part_name(%.40s...) = %.60s...\n", path, out);
    return ok;
}

#define GRIN "\xf0\x9f\x98\x80"         // U+1F600: 4 bytes, 2 UTF-16 units

TEST(a_name_with_room_gets_dot_part) {
    CHECK(is("/a/b.txt", "/a/b.txt.part"));
    CHECK(is("x", "x.part"));
    char p[600], w[600];
    CHECK(is(rep(p, "/d/", "x", 250), strcat(rep(w, "/d/", "x", 250), ".part")));     // 255 units
}

TEST(a_long_ascii_name_is_cut_to_250) {
    char p[600], w[600];
    rep(w, "/d/", "x", 250);
    strcat(w, ".part");
    CHECK(is(rep(p, "/d/", "x", 251), w));
    CHECK(is(rep(p, "/d/", "x", 255), w));
}

TEST(a_cut_never_splits_a_character) {
    char p[1200], w[1200];
    // 125 of U+1F600 are 250 units: room. 126 are 252: cut to 125.
    CHECK(is(rep(p, "/", GRIN, 125), strcat(rep(w, "/", GRIN, 125), ".part")));
    CHECK(is(rep(p, "/", GRIN, 126), strcat(rep(w, "/", GRIN, 125), ".part")));
    // "a" then 125 of them: 251 units. The last pair would end at 251: it goes whole (249 kept).
    CHECK(is(rep(p, "/a", GRIN, 125), strcat(rep(w, "/a", GRIN, 124), ".part")));
    // Two-byte characters (1 unit each): 251 of U+00E9 cut to 250, whole sequences.
    CHECK(is(rep(p, "/", "\xc3\xa9", 251), strcat(rep(w, "/", "\xc3\xa9", 250), ".part")));
    // Three-byte (U+4E2D, 1 unit): 253 cut to 250.
    CHECK(is(rep(p, "/", "\xe4\xb8\xad", 253), strcat(rep(w, "/", "\xe4\xb8\xad", 250), ".part")));
}

TEST(only_the_last_component_is_cut) {
    char p[1200], w[1200];
    rep(p, "/", "d", 300);              // a directory name past 255 (FatFs refuses it anyway)
    strcat(p, "/f");
    strcpy(w, p);
    strcat(w, ".part");
    CHECK(is(p, w));
}

TEST(it_says_when_the_name_does_not_fit) {
    char small[8];
    CHECK(!part_name(small, sizeof(small), "/abc"));       // "/abc.part" is 10 bytes
    char nine[10];
    CHECK(part_name(nine, sizeof(nine), "/abc") && !strcmp(nine, "/abc.part"));
}

// "<path>.old" (#883): cut to 251 units the same way.
TEST(old_name_is_cut_like_part) {
    char p[600], w[600];
    CHECK(old_name(out, sizeof(out), "/a/b") && !strcmp(out, "/a/b.old"));
    CHECK(old_name(out, sizeof(out), rep(p, "/d/", "x", 251)) &&
          !strcmp(out, strcat(rep(w, "/d/", "x", 251), ".old")));          // 255 units: room
    CHECK(old_name(out, sizeof(out), rep(p, "/d/", "x", 254)) &&
          !strcmp(out, strcat(rep(w, "/d/", "x", 251), ".old")));
    CHECK(old_name(out, sizeof(out), rep(p, "/", GRIN, 126)) &&
          !strcmp(out, strcat(rep(w, "/", GRIN, 125), ".old")));         // 252 units: 250 kept
}

// A 255-unit name that ends in the suffix would be cut to itself: one unit more is cut, so the
// temporary is never the file (FAT folds ASCII case, so ".OLD" counts too).
TEST(a_cut_name_is_never_the_name_itself) {
    char p[600], w[600];
    strcat(rep(p, "/d/", "x", 251), ".OLD");                                 // 255 units
    CHECK(old_name(out, sizeof(out), p) && !strcmp(out, strcat(rep(w, "/d/", "x", 250), ".old")));
    strcat(rep(p, "/d/", "x", 250), ".part");
    CHECK(is(p, strcat(rep(w, "/d/", "x", 249), ".part")));
}

TEST_MAIN(
    RUN(a_name_with_room_gets_dot_part);
    RUN(a_long_ascii_name_is_cut_to_250);
    RUN(a_cut_never_splits_a_character);
    RUN(only_the_last_component_is_cut);
    RUN(it_says_when_the_name_does_not_fit);
    RUN(old_name_is_cut_like_part);
    RUN(a_cut_name_is_never_the_name_itself);
)

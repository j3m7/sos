// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/partname.h: a writer's temporary name, "<path>.part", with its last component cut on a
// character boundary so that SOS can address it (#882): the name with the suffix at most 255
// UTF-16 units and 255 bytes, the whole path at most 253 bytes (`rm <path>` fits a typed line of
// 256); none when the directory leaves no room for one character.

#include <stdio.h>
#include <string.h>

#include "files/partname.h"
#include "test.h"

_Static_assert(PARTNAME_PATH_BYTES == 253, "the cases below are for 253");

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
    CHECK(is(rep(p, "/d/", "x", 245), strcat(rep(w, "/d/", "x", 245), ".part")));     // 253 bytes
}

// The whole temporary path is at most 253 bytes: `rm <path>` can be typed for it.
TEST(a_long_ascii_name_is_cut_to_the_path_limit) {
    char p[600], w[600];
    rep(w, "/d/", "x", 245);
    strcat(w, ".part");
    CHECK(is(rep(p, "/d/", "x", 246), w));
    CHECK(is(rep(p, "/d/", "x", 252), w));
    // #882's case: a 254-character name in the root, whose temporary was 256 bytes.
    CHECK(is(rep(p, "/", "x", 254), strcat(rep(w, "/", "x", 247), ".part")));
    CHECK_EQ(strlen(out), 253);
}

TEST(a_cut_never_splits_a_character) {
    char p[1200], w[1200];
    // In "/", the name has 247 bytes before ".part": 61 of U+1F600 (244 bytes) fit, 62 don't.
    CHECK(is(rep(p, "/", GRIN, 61), strcat(rep(w, "/", GRIN, 61), ".part")));
    CHECK(is(rep(p, "/", GRIN, 62), strcat(rep(w, "/", GRIN, 61), ".part")));
    // "abc" then 62 of them: the 61st ends at byte 247; "abcd": it would end at 248, so it goes
    // whole.
    CHECK(is(rep(p, "/abc", GRIN, 62), strcat(rep(w, "/abc", GRIN, 61), ".part")));
    CHECK(is(rep(p, "/abcd", GRIN, 62), strcat(rep(w, "/abcd", GRIN, 60), ".part")));
    // Two-byte characters (U+00E9): 124 cut to 123 (246 bytes), whole sequences.
    CHECK(is(rep(p, "/", "\xc3\xa9", 124), strcat(rep(w, "/", "\xc3\xa9", 123), ".part")));
    // Three-byte (U+4E2D): #882's 252-byte name (84 of them) cut to 82 (246 bytes); the
    // temporary's name is 251 bytes, so f_readdir returns it whole (FF_LFN_BUF).
    CHECK(is(rep(p, "/", "\xe4\xb8\xad", 84), strcat(rep(w, "/", "\xe4\xb8\xad", 82), ".part")));
}

// #882: a 249-byte UTF-8 name in /d made a 257-byte temporary path; now it fits in 253.
TEST(a_subdirectory_name_is_cut_to_the_path_limit) {
    char p[1200], w[1200];
    strcat(rep(p, "/d/", "\xc3\xa9", 124), "x");                // 249 bytes of name
    strcat(rep(w, "/d/", "\xc3\xa9", 122), ".part");            // 3 + 244 + 5 = 252 bytes
    CHECK(is(p, w));
    CHECK(strlen(out) <= 253);
}

// The directory's path counts: with no room for one character of the name, there is none.
TEST(a_directory_too_long_for_a_temporary_is_refused) {
    char p[1200], w[1200];
    strcat(rep(p, "/", "d", 246), "/f");                        // 248 bytes before "f"
    CHECK(!part_name(out, sizeof(out), p));
    CHECK(old_name(out, sizeof(out), p));                       // "f.old": 253 bytes
    CHECK(!old_name(out, sizeof(out), strcat(rep(p, "/", "d", 247), "/f")));     // 249 before
    strcat(rep(p, "/", "d", 245), "/f");                        // 247 before: "f.part" fits
    CHECK(is(p, strcat(strcpy(w, p), ".part")));
    CHECK_EQ(strlen(out), 253);
    strcat(rep(p, "/", "d", 245), "/fg");                       // ...cut to "f"
    CHECK(is(p, strcat(rep(w, "/", "d", 245), "/f.part")));
}

TEST(it_says_when_the_name_does_not_fit) {
    char small[8];
    CHECK(!part_name(small, sizeof(small), "/abc"));       // "/abc.part" is 10 bytes
    char nine[10];
    CHECK(part_name(nine, sizeof(nine), "/abc") && !strcmp(nine, "/abc.part"));
}

// "<path>.old" (#883): cut the same way, with its 4-byte suffix.
TEST(old_name_is_cut_like_part) {
    char p[600], w[600];
    CHECK(old_name(out, sizeof(out), "/a/b") && !strcmp(out, "/a/b.old"));
    CHECK(old_name(out, sizeof(out), rep(p, "/d/", "x", 246)) &&
          !strcmp(out, strcat(rep(w, "/d/", "x", 246), ".old")));          // 253 bytes: room
    CHECK(old_name(out, sizeof(out), rep(p, "/d/", "x", 251)) &&
          !strcmp(out, strcat(rep(w, "/d/", "x", 246), ".old")));
    CHECK(old_name(out, sizeof(out), rep(p, "/", GRIN, 63)) &&
          !strcmp(out, strcat(rep(w, "/", GRIN, 62), ".old")));          // 248 bytes of room
}

// A name at the limit that ends in the suffix would be cut to itself: one character more is cut,
// so the temporary is never the file. A name is its bytes: ".OLD" is another name than ".old".
TEST(a_cut_name_is_never_the_name_itself) {
    char p[600], w[600];
    strcat(rep(p, "/d/", "x", 246), ".old");                                 // 253 bytes
    CHECK(old_name(out, sizeof(out), p) && !strcmp(out, strcat(rep(w, "/d/", "x", 245), ".old")));
    strcat(rep(p, "/d/", "x", 246), ".OLD");
    CHECK(old_name(out, sizeof(out), p) && !strcmp(out, strcat(rep(w, "/d/", "x", 246), ".old")));
    strcat(rep(p, "/d/", "x", 245), ".part");
    CHECK(is(p, strcat(rep(w, "/d/", "x", 244), ".part")));
}

// Every directory depth and name length, ASCII and 3-byte names: the temporary is the path's own
// prefix plus ".part", at most 253 bytes, its name at most 255 bytes and 255 units, never the
// path itself; refused exactly when the directory leaves no byte for the name.
TEST(every_temporary_is_addressable) {
    static char p[1200];
    unsigned checked = 0;
    for (int d = 0; d <= 252; d++) {
        for (int n = 1; n <= 260; n += (n < 8 ? 1 : 7)) {
            for (int wide = 0; wide < 2; wide++) {
                p[0] = '/';
                memset(p + 1, 'd', (size_t)d);
                size_t at = 1 + (size_t)d;
                if (d)
                    p[at++] = '/';
                size_t dir = at;
                for (int i = 0; i < n; i++)
                    at += (size_t)sprintf(p + at, "%s", wide ? "\xe4\xb8\xad" : "x");
                bool ok = part_name(out, sizeof(out), p);
                CHECK_EQ(ok, dir + 5 + (wide ? 3 : 1) <= 253);
                if (!ok)
                    continue;
                size_t len = strlen(out);
                CHECK(len <= 253 && len > 5 && !strcmp(out + len - 5, ".part"));
                CHECK(len - 5 >= dir && !strncmp(out, p, len - 5));
                CHECK(len - dir <= 255);
                CHECK(strcmp(out, p) != 0);
                checked++;
            }
        }
    }
    CHECK(checked > 10000);
}

TEST_MAIN(
    RUN(a_name_with_room_gets_dot_part);
    RUN(a_long_ascii_name_is_cut_to_the_path_limit);
    RUN(a_cut_never_splits_a_character);
    RUN(a_subdirectory_name_is_cut_to_the_path_limit);
    RUN(a_directory_too_long_for_a_temporary_is_refused);
    RUN(it_says_when_the_name_does_not_fit);
    RUN(old_name_is_cut_like_part);
    RUN(a_cut_name_is_never_the_name_itself);
    RUN(every_temporary_is_addressable);
)

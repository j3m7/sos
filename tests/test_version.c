// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/version_text.c: reading `git describe` against the release tags
// (cmake/version.cmake, issue #658) and the name `version` prints from it.

#include <string.h>

#include "core/version.h"
#include "test.h"

#define HASH "c5cecd6d7a43"

static bool tag_is(const char *describe, const char *want, unsigned want_since) {
    char tag[48];
    unsigned since = 99;
    bool ok = version_tag(describe, tag, sizeof tag, &since);
    return ok && strcmp(tag, want) == 0 && since == want_since;
}

static bool no_tag(const char *describe) {
    char tag[48] = "x";
    unsigned since = 99;
    return !version_tag(describe, tag, sizeof tag, &since) && tag[0] == '\0' && since == 0;
}

static bool name_is(const char *describe, const char *commit, const char *want) {
    char name[VERSION_NAME_MAX];
    version_name(name, sizeof name, describe, commit);
    return strcmp(name, want) == 0;
}

TEST(on_a_tag) {
    CHECK(tag_is("v0.3.0", "v0.3.0", 0));
    CHECK(tag_is("v0.3.0-dirty", "v0.3.0", 0));
    CHECK(tag_is("v12.0.7", "v12.0.7", 0));
}

TEST(past_a_tag) {
    CHECK(tag_is("v0.3.0-14-g" HASH, "v0.3.0", 14));
    CHECK(tag_is("v0.3.0-14-g" HASH "-dirty", "v0.3.0", 14));
    CHECK(tag_is("v0.3.0-1-g" HASH "9f", "v0.3.0", 1));     // git lengthens an ambiguous hash
    CHECK(tag_is("v1.0.0-2048-g" HASH, "v1.0.0", 2048));
}

TEST(a_candidate_tag_holds_dashes) {
    CHECK(tag_is("v0.4.0-rc.1", "v0.4.0-rc.1", 0));
    CHECK(tag_is("v0.4.0-rc.1-dirty", "v0.4.0-rc.1", 0));
    CHECK(tag_is("v0.4.0-rc.1-3-g" HASH, "v0.4.0-rc.1", 3));
    CHECK(tag_is("v0.4.0-rc.1-3-g" HASH "-dirty", "v0.4.0-rc.1", 3));
}

TEST(no_tag_yet) {
    CHECK(no_tag(HASH));
    CHECK(no_tag(HASH "-dirty"));
    CHECK(no_tag("unknown"));
    CHECK(no_tag(""));
    CHECK(no_tag(NULL));
    CHECK(no_tag("v"));
    CHECK(no_tag("version-2"));     // only v<digit> is a release tag
}

TEST(what_is_not_a_distance_stays_in_the_tag) {
    CHECK(tag_is("v0.4.0-g" HASH, "v0.4.0-g" HASH, 0));         // no count before -g
    CHECK(tag_is("v0.4.0-x-g" HASH, "v0.4.0-x-g" HASH, 0));
    CHECK(tag_is("v0.4.0-3-gzz", "v0.4.0-3-gzz", 0));           // not a hash after -g
    CHECK(tag_is("v0.4.0-3-g", "v0.4.0-3-g", 0));
    CHECK(tag_is("v0.4.0-1234567890-g" HASH, "v0.4.0-1234567890-g" HASH, 0));   // overflows
}

TEST(a_tag_too_long_for_the_buffer) {
    char tag[6];                        // "v0.3.0" needs 7
    unsigned since = 99;
    CHECK(!version_tag("v0.3.0-14-g" HASH, tag, sizeof tag, &since));
    CHECK_EQ(tag[0], '\0');
    CHECK_EQ(since, 0);
    CHECK(version_tag("v0.3-14-g" HASH, tag, sizeof tag, &since));
    CHECK(strcmp(tag, "v0.3") == 0);
    CHECK_EQ(since, 14);
}

TEST(the_name) {
    CHECK(name_is("v0.3.0", HASH, "v0.3.0 (" HASH ")"));
    CHECK(name_is("v0.3.0-14-g" HASH, HASH, "v0.3.0-14-g" HASH " (" HASH ")"));
    CHECK(name_is("v0.3.0-dirty", HASH "-dirty", "v0.3.0-dirty (" HASH "-dirty)"));
    CHECK(name_is(HASH, HASH, HASH));                   // before the first tag: as before
    CHECK(name_is(HASH "-dirty", HASH "-dirty", HASH "-dirty"));
    CHECK(name_is("unknown", "unknown", "unknown"));
    CHECK(name_is(NULL, HASH, HASH));
}

TEST(the_longest_name_fits) {
    const char *d = "v10.20.30-rc.10-99999-g" HASH "abcd-dirty";
    char name[VERSION_NAME_MAX];
    version_name(name, sizeof name, d, HASH "-dirty");
    CHECK(strlen(name) < sizeof name - 1);
    CHECK(strstr(name, "(" HASH "-dirty)") != NULL);
}

TEST_MAIN(
    RUN(on_a_tag);
    RUN(past_a_tag);
    RUN(a_candidate_tag_holds_dashes);
    RUN(no_tag_yet);
    RUN(what_is_not_a_distance_stays_in_the_tag);
    RUN(a_tag_too_long_for_the_buffer);
    RUN(the_name);
    RUN(the_longest_name_fits);
)

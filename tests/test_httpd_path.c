// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/httpd_path.c: what a request's target names.

#include <string.h>

#include "httpd/httpd_path.h"
#include "test.h"

static httpd_path_t p;
static char loc[1024];

static bool is(const char *target, const char *user, const char *path, bool dir) {
    return httpd_path_parse(target, &p) == 0 && !strcmp(p.user, user) && !strcmp(p.path, path) &&
           p.dir == dir;
}

TEST(users_and_system) {
    CHECK(is("/", "", "", true));
    CHECK(is("/index.html", "", "index.html", false));
    CHECK(is("/a/b/", "", "a/b", true));
    CHECK(is("/~alice/", "alice", "", true));
    CHECK(is("/~alice", "alice", "", false));
    CHECK(is("/~alice/vlm.json", "alice", "vlm.json", false));
    CHECK(is("/~alice/a/b/c.html", "alice", "a/b/c.html", false));
    CHECK(is("/%7Ealice/x", "alice", "x", false));
    CHECK(is("/a/~alice/x", "", "a/~alice/x", false));  // a user only in first place
    CHECK(is("/~alice/~bob", "alice", "~bob", false));
    CHECK(is("/~abcdefghijklmnop/x", "abcdefghijklmnop", "x", false));
    CHECK_EQ(httpd_path_parse("/~abcdefghijklmnopq/x", &p), 404);
    CHECK_EQ(httpd_path_parse("/~", &p), 404);
    CHECK_EQ(httpd_path_parse("/~/x", &p), 404);
}

TEST(the_query) {
    CHECK(is("/~alice/?f=vlm.json", "alice", "", true));
    CHECK(!strcmp(p.query, "f=vlm.json"));
    CHECK(is("/a?b/../c?%zz", "", "a", false));         // the query isn't looked at
    CHECK(!strcmp(p.query, "b/../c?%zz"));
    CHECK(is("/?", "", "", true));
    CHECK(!strcmp(p.query, ""));
    CHECK_EQ(httpd_path_parse("/a%?41", &p), 400);      // no escape across the '?'
    CHECK_EQ(httpd_path_parse("/a%4?1", &p), 400);
}

TEST(never_served) {
    static const char *const names[] = {
        "/..", "/../x", "/a/..", "/a/../b", "/./a", "/a/.", "/a/./", "/.hidden", "/a/.git/x",
        "/~alice/..", "/~alice/../bob/x", "/~alice/.ssh/keys", "/~../x", "/~.x/y",
        "/%2e%2e/x", "/%2E./x", "/.%2e/x", "/~alice/%2e%2e/x", "/~%2e%2e/x", "/%7E../x",
        "//", "//evil.example/", "/a//b", "/~alice//", "/~alice//x", "/a//",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        int st = httpd_path_parse(names[i], &p);
        if (st != 404)
            fprintf(stderr, "%s: %d\n", names[i], st);
        CHECK_EQ(st, 404);
    }
    CHECK(is("/a..b/c.", "", "a..b/c.", false));        // dots elsewhere are a name's
}

TEST(escapes) {
    CHECK(is("/a%20b", "", "a b", false));
    CHECK(is("/caf%C3%A9.html", "", "caf\xc3\xa9.html", false));
    CHECK(is("/%252e%252e/x", "", "%2e%2e/x", false));  // decoded once
    CHECK(is("/a%3Fb%23c", "", "a?b#c", false));
    CHECK(is("/a\\b", "", "a\\b", false));
    static const char *const bad[] = {
        "", "a", "*", "http://sos/x", "/%", "/%4", "/%zz", "/%4g", "/a%00b", "/a%2Fb", "/a%2fb",
        "/a%0Ab", "/a%0d%0aX:y", "/a%7F", "/a#b", "/../%zz",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        int st = httpd_path_parse(bad[i], &p);
        if (st != 400)
            fprintf(stderr, "%s: %d\n", bad[i], st);
        CHECK_EQ(st, 400);
    }
}

TEST(long_paths) {
    char t[HTTPD_PATH_MAX + 32];
    memset(t, 'x', sizeof(t));
    memcpy(t, "/~alice/", 8);
    t[8 + HTTPD_PATH_MAX] = '\0';
    CHECK_EQ(httpd_path_parse(t, &p), 0);
    CHECK_EQ(strlen(p.path), HTTPD_PATH_MAX);
    t[8 + HTTPD_PATH_MAX] = 'x';
    t[8 + HTTPD_PATH_MAX + 1] = '\0';
    CHECK_EQ(httpd_path_parse(t, &p), 414);
    t[8 + HTTPD_PATH_MAX] = '/';                        // the last '/' takes no room
    CHECK_EQ(httpd_path_parse(t, &p), 0);
    CHECK(p.dir);
    t[8 + HTTPD_PATH_MAX + 1] = 'y';                    // a full path, then another name
    t[8 + HTTPD_PATH_MAX + 2] = '\0';
    CHECK_EQ(httpd_path_parse(t, &p), 414);
    t[8 + HTTPD_PATH_MAX + 1] = '\0';
    t[8 + HTTPD_PATH_MAX - 1] = '/';                    // and a '/' with nothing after it
    t[8 + HTTPD_PATH_MAX] = 'x';
    CHECK_EQ(httpd_path_parse(t, &p), 414);
}

static bool goes_to(const char *target, const char *want) {
    return httpd_path_parse(target, &p) == 0 &&
           httpd_path_location(&p, loc, sizeof(loc)) == strlen(want) && !strcmp(loc, want);
}

TEST(redirects) {
    CHECK(goes_to("/~alice", "/~alice/"));
    CHECK(goes_to("/~alice?f=vlm.json", "/~alice/?f=vlm.json"));
    CHECK(goes_to("/~alice/a%20b/caf%c3%a9", "/~alice/a%20b/caf%C3%A9/"));
    CHECK(goes_to("/plots", "/plots/"));
    CHECK(goes_to("/a%3Fb%25", "/a%3Fb%25/"));
    CHECK(goes_to("/", "/"));
    // A query that http_req.c wouldn't let through never reaches a header.
    CHECK_EQ(httpd_path_parse("/a?x\r\nSet-Cookie: y", &p), 0);
    CHECK_EQ(httpd_path_location(&p, loc, sizeof(loc)), 0);
    CHECK_EQ(httpd_path_parse("/a?caf\xc3\xa9", &p), 0);
    CHECK_EQ(httpd_path_location(&p, loc, sizeof(loc)), 0);
    // What doesn't fit is refused whole.
    CHECK_EQ(httpd_path_parse("/~alice?q", &p), 0);
    char small[11];                                     // "/~alice/?q" and its NUL
    CHECK_EQ(httpd_path_location(&p, small, sizeof(small)), 10);
    CHECK_EQ(httpd_path_location(&p, small, sizeof(small) - 1), 0);
    CHECK_EQ(httpd_path_location(&p, small, 0), 0);
}

TEST_MAIN(
    RUN(users_and_system);
    RUN(the_query);
    RUN(never_served);
    RUN(escapes);
    RUN(long_paths);
    RUN(redirects);
)

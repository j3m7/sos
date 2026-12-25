// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/httpd_page.c: the page that lists a directory (docs/design/httpd.md §6.1).

#include "test.h"

#include "httpd/httpd_page.h"

static char out[8192];

static const char *row(const char *name) {
    size_t n = httpd_page_row(name, false, 5, "now", out, sizeof(out));
    CHECK_EQ(n, strlen(out));
    return out;
}

#define ROW(link, shown)                                                                          \
    "<tr><td><a href=\"./" link "\">" shown "</a></td><td>5</td><td>now</td></tr>\n"

TEST(rows) {
    CHECK(!strcmp(row("a.txt"), ROW("a.txt", "a.txt")));
    CHECK(httpd_page_row("plots", true, 4096, "now", out, sizeof(out)) > 0);
    CHECK(!strcmp(out, "<tr><td><a href=\"./plots/\">plots/</a></td><td></td><td>now</td></tr>\n"));
    CHECK(httpd_page_row("big", false, UINT64_MAX, "<now>", out, sizeof(out)) > 0);
    CHECK(strstr(out, "<td>18446744073709551615</td><td>&lt;now&gt;</td>") != NULL);
}

TEST(other_peoples_text) {
    CHECK(!strcmp(row("<b>&\"'"), ROW("%3Cb%3E%26%22%27", "&lt;b&gt;&amp;&quot;&#39;")));
    CHECK(!strcmp(row("javascript:x"), ROW("javascript%3Ax", "javascript:x")));
    CHECK(!strcmp(row("a b?c#d%e~"), ROW("a%20b%3Fc%23d%25e%7E", "a b?c#d%e~")));
    CHECK(!strcmp(row("caf\xC3\xA9"), ROW("caf%C3%A9", "caf\xC3\xA9")));
    CHECK(!strcmp(row("\xF0\x9F\x98\x80"), ROW("%F0%9F%98%80", "\xF0\x9F\x98\x80")));
}

TEST(not_utf8) {
#define BAD "\xEF\xBF\xBD"
    static const struct {
        const char *name, *shown;
    } t[] = {
        {"\xFF", BAD}, {"\x80", BAD}, {"\xC3", BAD}, {"\xC3<", BAD "&lt;"},
        {"\xC0\xBC", BAD BAD},                          // '<', overlong
        {"\xE0\x80\xBC", BAD BAD BAD}, {"\xED\xA0\x80", BAD BAD BAD},
        {"\xF4\x90\x80\x80", BAD BAD BAD BAD}, {"\xF0\x9F\x98", BAD BAD BAD},
        {"\xE2\x82", BAD BAD}, {"\xF4\x8F\xBF\xBF", "\xF4\x8F\xBF\xBF"},
        {"\xED\x9F\xBF", "\xED\x9F\xBF"}, {"\xE0\xA0\x80", "\xE0\xA0\x80"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(*t); i++) {
        char want[64];
        snprintf(want, sizeof(want), "\">%s</a>", t[i].shown);
        CHECK(strstr(row(t[i].name), want) != NULL);
    }
}

TEST(start_and_end) {
    httpd_path_t p;
    CHECK_EQ(httpd_path_parse("/~alice/a%3Cb/", &p), 0);
    CHECK(httpd_page_start(&p, out, sizeof(out)) == strlen(out));
    CHECK(strstr(out, "<title>/~alice/a&lt;b/</title>") && strstr(out, "<h1>/~alice/a&lt;b/</h1>"));
    CHECK(strstr(out, "<a href=\"../\">") && !strstr(out, "<script"));
    static const char *const tops[] = {"/", "/~alice/"};
    for (int i = 0; i < 2; i++) {                       // nothing above it is served
        CHECK_EQ(httpd_path_parse(tops[i], &p), 0);
        CHECK(httpd_page_start(&p, out, sizeof(out)) > 0);
        CHECK(!strstr(out, "../"));
    }
    CHECK(httpd_page_end(2, 0, out, sizeof(out)) == strlen(out));
    CHECK(!strstr(out, "<script") && !strstr(out, "There is more"));
    CHECK(httpd_page_end(0, 0, out, sizeof(out)) > 0);
    CHECK(strstr(out, "Nothing is published here.") && !strstr(out, "<script"));
    CHECK(httpd_page_end(9, 1000, out, sizeof(out)) > 0);
    CHECK(strstr(out, "only the first 1000 names") != NULL);
}

// The longest of each keep to what httpd_page.h says, and nothing is written past a shorter buffer.
TEST(lengths) {
    char name[HTTPD_PAGE_NAME_MAX + 1], when[HTTPD_PAGE_WHEN_MAX];
    memset(name, '"', sizeof(name));
    name[HTTPD_PAGE_NAME_MAX] = '\0';
    memset(when, '"', sizeof(when));
    when[sizeof(when) - 1] = '\0';
    size_t n = httpd_page_row(name, false, UINT64_MAX, when, out, HTTPD_PAGE_ROW_MAX);
    CHECK(n > HTTPD_PAGE_NAME_MAX * 9u);
    httpd_path_t p = {.dir = true, .query = ""};
    memset(p.user, '"', CONFIG_USER_NAME_MAX);
    memset(p.path, '"', HTTPD_PATH_MAX);
    size_t s = httpd_page_start(&p, out, HTTPD_PAGE_START_MAX);
    CHECK(s > HTTPD_PATH_MAX * 12u);
    size_t e = httpd_page_end(1000, 1000, out, HTTPD_PAGE_END_MAX);
    CHECK(e > 0);
    for (size_t size = 0; size <= n + 1; size++) {
        memset(out, 'Z', sizeof(out));
        CHECK_EQ(httpd_page_row(name, false, UINT64_MAX, when, out, size), size > n ? n : 0);
        CHECK(out[size] == 'Z');
    }
    for (size_t size = 0; size <= s + 1; size++) {
        memset(out, 'Z', sizeof(out));
        CHECK_EQ(httpd_page_start(&p, out, size), size > s ? s : 0);
        CHECK(out[size] == 'Z');
    }
    for (size_t size = 0; size <= e + 1; size++) {
        memset(out, 'Z', sizeof(out));
        CHECK_EQ(httpd_page_end(1000, 1000, out, size), size > e ? e : 0);
        CHECK(out[size] == 'Z');
    }
}

TEST_MAIN(
    RUN(rows);
    RUN(other_peoples_text);
    RUN(not_utf8);
    RUN(start_and_end);
    RUN(lengths);
)

// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/httpd_conf.c and httpd_rules.c: the web server's rules file
// (docs/design/httpd.md §8), its text and whose it must be.

#include "test.h"

#include "core/heaptag.h"
#include "httpd/httpd_rules.h"
#include "httpd_card.h"

#define CONF "/var/conf/httpd.conf"

static httpd_conf_t c;
static unsigned line;

static const char *parse(const char *text) {
    return httpd_conf_parse(text, strlen(text), &c, &line);
}
static const char *type(const char *path) { return httpd_conf_type(&c, path, strlen(path)); }
static const char *headers(const char *path) {
    static char out[HTTPD_CONF_HEAD_MAX];
    size_t n = httpd_conf_headers(&c, path, strlen(path), out, sizeof(out));
    CHECK_EQ(n, strlen(out));
    return out;
}

TEST(the_design_notes_file) {
    CHECK(!parse("# /var/conf/httpd.conf\n"
                 "type    .csv   text/csv\n"
                 "header  *.html Cache-Control: max-age=60\n"
                 "userdir www\n"
                 "connections 3\n"
                 "host sos.lan\n"
                 "gzip    on\n"));
    CHECK(!strcmp(type("/a/b.csv"), "text/csv"));
    CHECK(!strcmp(headers("/a/b.html"), "Cache-Control: max-age=60\r\n"));
    CHECK(!strcmp(headers("/a.html/b"), ""));
    CHECK(!strcmp(c.userdir, "www"));
    CHECK_EQ(c.connections, 3);
    CHECK(c.gzip);
    CHECK_EQ(c.hosts, 1);
    CHECK(!strcmp(c.text + c.host[0], "sos.lan"));
}

TEST(defaults) {
    static const char *const none[] = {"", "\n", "# only a comment", "  \t \r\n\n#x\n   # y\n"};
    for (size_t i = 0; i < sizeof(none) / sizeof(*none); i++) {
        CHECK(!parse(none[i]));
        CHECK(!memcmp(&c, &httpd_conf_defaults, sizeof(c)));
    }
    CHECK_EQ(c.connections, 4);
    CHECK(!c.gzip && !strcmp(c.userdir, "public_html"));
    CHECK(!c.listings);                                 // off unless a line says so
    CHECK(!parse("gzip on\n") && !c.listings);
    CHECK(!parse("listings off\n") && !c.listings);
    CHECK(!parse("listings on\n") && c.listings && !c.gzip);
    CHECK(parse("listings on\nlistings on\n") != NULL && line == 2);
    CHECK(!type("/a.html") && !strcmp(headers("/a.html"), ""));
}

TEST(lines_as_people_write_them) {
    CHECK(!parse("\t gzip \t on \t\r\nconnections 2\r\ntype .LOG text/plain; charset=utf-8  "));
    CHECK(c.gzip && c.connections == 2);
    CHECK(!strcmp(type("/x/A.log"), "text/plain; charset=utf-8"));
    CHECK(!type("/x/log") && !type("/x.log/y") && !type("/x/a.log2") && !type("/x/a.lo"));
    CHECK(!parse("host sos.lan.\n") && !strcmp(c.text + c.host[0], "sos.lan"));
    CHECK(!parse("header *.html\tX-A:b"));
    CHECK(!strcmp(headers("q.html"), "X-A: b\r\n"));
}

TEST(header_patterns) {
    CHECK(!parse("header * X-All: 1\nheader a*b*c X-Abc: 1\nheader *.js Cache-Control: no-store\n"
                 "header plotly*.js cache-control: max-age=9\nheader exact X-E: 1\n"));
    CHECK(!strcmp(headers("/d/abc"), "X-All: 1\r\nX-Abc: 1\r\n"));
    CHECK(!strcmp(headers("/d/aXbYbZc"), "X-All: 1\r\nX-Abc: 1\r\n"));
    CHECK(!strcmp(headers("/d/abcd"), "X-All: 1\r\n"));
    CHECK(!strcmp(headers("/d/exact"), "X-All: 1\r\nX-E: 1\r\n"));
    CHECK(!strcmp(headers("/d/exact2"), "X-All: 1\r\n"));
    // Of two with one name, in any case, the file's last counts, and only where it fits.
    CHECK(!strcmp(headers("/plotly.min.js"), "X-All: 1\r\ncache-control: max-age=9\r\n"));
    CHECK(!strcmp(headers("/a.js"), "X-All: 1\r\nCache-Control: no-store\r\n"));
    CHECK(httpd_conf_has_header(&c, "/a.js", 5, "cache-control"));
    CHECK(!httpd_conf_has_header(&c, "/a.html", 7, "cache-control"));
}

// Each is refused, at line 2, with something to say.
TEST(refused) {
    static const char *const bad[] = {
        "listings", "listings yes", "GZIP on", "gzip", "gzip yes", "gzip on off", "connections 1", "connections 5",
        "connections 04", "connections", "connections 3x", "userdir", "userdir .ssh", "userdir ..",
        "userdir a/b", "userdir /etc", "userdir a b", "userdir 123456789012345678901234567890123",
        "host", "host *", "host .lan", "host .", "host a:80", "host a/b", "host a b",
        "type", "type .csv", "type csv text/csv", "type .", "type . text/csv", "type .tar.gz a/b",
        "type .csv text", "type .csv /csv", "type .csv text/", "type .csv text/csv\x01",
        "type .csv text/\xc3\xa9", "type .c/v text/csv",
        "header", "header *", "header *.html X", "header *.html X-Y Z: 1", "header *.html : v",
        "header *.html X:", "header *.html X: ", "header a/b X: 1", "header * X: a\rb",
        "header * X: a\tb", "header * X: \xc3\xa9", "header * Content-Length: 1",
        "header * connection: keep-alive", "header * Transfer-Encoding: chunked",
        "header * LOCATION: /", "header * Content-Type: a/b", "header * content-encoding: br",
        "header * X-Content-Type-Options: x", "gzip on\x7f",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        char text[200];
        snprintf(text, sizeof(text), "connections 2\n%s\ngzip off\n", bad[i]);
        const char *why = parse(text);
        if (!why || line != 2)
            fprintf(stderr, "%s: %s, line %u\n", bad[i], why ? why : "taken", line);
        CHECK(why != NULL && line == 2);
    }
    CHECK(parse("gzip on\n\ngzip on\n") != NULL && line == 3);
    CHECK(parse("userdir a\nuserdir b\n") != NULL && line == 2);
    CHECK(parse("type .a b/c\ntype .A b/d\n") != NULL && line == 2);
    CHECK(httpd_conf_parse("gzip on\0", 8, &c, &line) != NULL && line == 1);
}

// As many of each as fit, one more, and all their text together.
TEST(limits) {
    static const struct { const char *before, *after; unsigned most; } many[] = {
        {"type .a", " a/b\n", HTTPD_CONF_TYPES}, {"header * X-", ": 1\n", HTTPD_CONF_HEADERS},
        {"host h", "\n", HTTPD_CONF_HOSTS},
    };
    char text[5000];
    for (size_t i = 0; i < 3; i++) {
        size_t n = 0;
        for (unsigned k = 0; k <= many[i].most; k++) {
            n += (size_t)snprintf(text + n, sizeof(text) - n, "%s%u%s", many[i].before, k,
                                  many[i].after);
            CHECK_EQ(parse(text) == NULL, k < many[i].most);
        }
        CHECK_EQ(line, many[i].most + 1);
    }
    char v[HTTPD_CONF_TEXT_MAX + 1];
    memset(v, 'v', sizeof(v));
    // "*", "X" and the value, each with its NUL, fill the text to the last byte, and one more.
    for (int over = 0; over <= 1; over++) {
        snprintf(text, sizeof(text), "header * X: %.*s\n", HTTPD_CONF_TEXT_MAX - 5 + over, v);
        CHECK_EQ(parse(text) == NULL, !over);
    }
    snprintf(text, sizeof(text), "header * X: %.*s\n", HTTPD_CONF_TEXT_MAX - 5, v);
    CHECK(!parse(text));
    CHECK_EQ(strlen(headers("a")), HTTPD_CONF_TEXT_MAX - 5 + 5);
    memset(text, '#', sizeof(text));
    CHECK(!httpd_conf_parse(text, HTTPD_CONF_FILE_MAX, &c, &line));
    CHECK(httpd_conf_parse(text, HTTPD_CONF_FILE_MAX + 1, &c, &line) != NULL);
}

static char why[HTTPD_RULES_WHY_MAX];
static httpd_rules_t read_file(void) {
    httpd_conf_t *got;
    why[0] = '\0';
    httpd_rules_t r = httpd_rules_read(&got, why);
    CHECK_EQ(got != NULL, r == HTTPD_RULES_READ);
    CHECK_EQ(why[0] != '\0', r == HTTPD_RULES_BAD || r == HTTPD_RULES_LATER);
    CHECK_EQ(fs_mem_open_files(), 0);
    if (got)
        c = *got;
    heap_release(HEAP_HTTP, got);
    CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
    return r;
}

TEST(whose_file_it_is) {
    card_new();
    CHECK_EQ(read_file(), HTTPD_RULES_NONE);            // no /var/conf
    card_dir("/var/conf", 0, 0755);
    CHECK_EQ(read_file(), HTTPD_RULES_NONE);
    card_file(CONF, "gzip on\n", 0, 0600);
    CHECK_EQ(read_file(), HTTPD_RULES_READ);
    CHECK(c.gzip);
    static const struct { uint16_t uid; unsigned mode; } bad[] = {{ALICE_UID, 0644}, {0, 0664},
                                                                  {0, 0646}};
    for (size_t i = 0; i < 3; i++) {
        card_own(CONF, bad[i].uid, bad[i].mode);
        CHECK_EQ(read_file(), HTTPD_RULES_BAD);
        CHECK(strstr(why, CONF ": ") == why);
    }
    card_own(CONF, 0, 0644);
    CHECK_EQ(fs_mem_put(CONF, "gzip on\nconnections 9\n", 22), FS_OK);
    CHECK_EQ(read_file(), HTTPD_RULES_BAD);
    CHECK(!strcmp(why, CONF " line 2: connections is 2 to 4"));
    static char big[HTTPD_CONF_FILE_MAX + 1];
    memset(big, '#', sizeof(big));
    CHECK_EQ(fs_mem_put(CONF, big, sizeof(big)), FS_OK);
    CHECK_EQ(read_file(), HTTPD_RULES_BAD);
    CHECK_EQ(fs_mem_put(CONF, big, sizeof(big) - 1), FS_OK);
    CHECK_EQ(read_file(), HTTPD_RULES_READ);
    static const fs_mem_op_t ops[] = {FS_MEM_STAT, FS_MEM_OPEN, FS_MEM_READ};
    for (size_t i = 0; i < 3; i++) {                    // not the file's fault
        fs_mem_fail(ops[i], 1, FS_IO);
        CHECK_EQ(read_file(), HTTPD_RULES_LATER);
        fs_mem_fail(ops[i], 0, FS_OK);
    }
    CHECK_EQ(fs_remove(&FS_SYSTEM, CONF), FS_OK);
    card_dir(CONF, 0, 0755);
    CHECK_EQ(read_file(), HTTPD_RULES_BAD);
    fs_unmount();
    CHECK_EQ(read_file(), HTTPD_RULES_NO_CARD);
}

TEST_MAIN(
    RUN(the_design_notes_file);
    RUN(defaults);
    RUN(lines_as_people_write_them);
    RUN(header_patterns);
    RUN(refused);
    RUN(limits);
    RUN(whose_file_it_is);
)
